#include <cwist/core/seq/seq.h>
#include <cwist/core/mem/alloc.h>

#include <string.h>

/**
 * @file seq.c
 * @brief Implementation of the CWIST sequenced-message protocol.
 */

struct cwist_seq_assembler {
    bool have_state;        ///< True after the first valid chunk was fed.
    uint16_t total;         ///< Expected number of chunks.
    uint16_t chunk_size;    ///< Payload size of a full chunk.
    size_t total_len;       ///< Reassembled length, known once final chunk arrives.
    size_t max_data_len;    ///< Optional network-facing allocation limit.
    uint8_t *data;          ///< Contiguous reassembly buffer (materialized on completion).
    uint8_t **chunks;       ///< Per-chunk payload storage while incomplete.
    bool *received;         ///< received[i] == true if chunk (i+1) arrived.
    uint16_t *payload_lens; ///< Accepted payload length for duplicate checks.
    uint16_t received_count;///< Number of distinct chunks received.
    bool contaminated;      ///< Conflicting duplicate observed; good bytes retained.
};

static void seq_assembler_free_buffers(cwist_seq_assembler_t *a) {
    if (a->chunks) {
        for (uint16_t i = 0; i < a->total; i++) cwist_free(a->chunks[i]);
        cwist_free(a->chunks);
    }
    cwist_free(a->data);
    cwist_free(a->received);
    cwist_free(a->payload_lens);
}

/* -------------------------------------------------------------------------- */
/* Header helpers                                                             */
/* -------------------------------------------------------------------------- */

/**
 * @brief Read a big-endian 16-bit value from a byte buffer.
 * @param p Pointer to at least 2 readable bytes.
 * @return The decoded value in host byte order.
 */
static uint16_t seq_read_u16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

/**
 * @brief Write a 16-bit value to a byte buffer in big-endian order.
 * @param p Pointer to at least 2 writable bytes.
 * @param v Value to encode.
 */
static void seq_write_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)((v >> 8) & 0xff);
    p[1] = (uint8_t)(v & 0xff);
}

/**
 * @brief Parse and validate a sequenced chunk header.
 *
 * Reads the fixed-size chunk header from @p data and fills @p out. The payload
 * pointer in @p out references memory inside @p data and is not copied. The
 * chunk is rejected if the sequence pair (seq/total) is missing, out of range,
 * or inconsistent, or if the payload length fields disagree with the buffer
 * length.
 *
 * @param data Buffer containing at least CWIST_SEQ_HEADER_SIZE bytes.
 * @param len  Length of @p data in bytes.
 * @param out  Receives the parsed chunk fields on success.
 * @retval true  The chunk is valid and @p out is populated.
 * @retval false Invalid arguments or a malformed chunk; @p out is untouched.
 */
bool cwist_seq_chunk_parse(const uint8_t *data, size_t len, cwist_seq_chunk_t *out) {
    if (!data || !out || len < CWIST_SEQ_HEADER_SIZE) return false;

    out->seq = seq_read_u16(data + 0);
    out->total = seq_read_u16(data + 2);
    out->payload_len = seq_read_u16(data + 4);
    out->chunk_size = seq_read_u16(data + 6);
    out->payload = data + CWIST_SEQ_HEADER_SIZE;

    /* Reject missing or malformed sequence pairs. */
    if (out->seq == 0 || out->total == 0 || out->total > CWIST_SEQ_MAX_CHUNKS ||
        out->seq > out->total)
        return false;
    if (out->payload_len == 0 || out->chunk_size == 0) return false;
    if (out->payload_len > out->chunk_size) return false;
    if (out->seq != out->total && out->payload_len != out->chunk_size) return false;
    if (len - CWIST_SEQ_HEADER_SIZE < out->payload_len) return false;

    return true;
}

/**
 * @brief Serialize a chunk header into an 8-byte buffer.
 *
 * Encodes @p seq, @p total, @p payload_len, and @p chunk_size as big-endian
 * 16-bit fields. Performs no validation; callers must supply a consistent
 * sequence pair (see cwist_seq_chunk_parse()).
 *
 * @param out        Buffer of CWIST_SEQ_HEADER_SIZE bytes to write.
 * @param seq        Chunk sequence number (1-based).
 * @param total      Total number of chunks in the message.
 * @param payload_len Payload bytes in this chunk.
 * @param chunk_size Full payload size of every non-final chunk.
 */
void cwist_seq_chunk_build_header(uint8_t out[CWIST_SEQ_HEADER_SIZE], uint16_t seq, uint16_t total,
                                  uint16_t payload_len, uint16_t chunk_size) {
    seq_write_u16(out + 0, seq);
    seq_write_u16(out + 2, total);
    seq_write_u16(out + 4, payload_len);
    seq_write_u16(out + 6, chunk_size);
}

/* -------------------------------------------------------------------------- */
/* Message splitter                                                           */
/* -------------------------------------------------------------------------- */

/**
 * @brief Split a message buffer into sequenced chunks.
 *
 * Allocates each chunk with cwist_alloc() and writes it into @p out; the
 * result is released with cwist_seq_message_free(). Every chunk except the
 * last carries exactly @p chunk_payload_size payload bytes. @p out is zeroed
 * before use and again on failure.
 *
 * @param data              Message bytes to split.
 * @param len               Length of @p data in bytes.
 * @param chunk_payload_size Payload bytes per chunk; must be non-zero.
 * @param out               Receives the chunk array on success.
 * @retval true  @p out holds @p out->count chunks.
 * @retval false Invalid arguments, or the message would exceed the chunk or
 *         reassembled-size limits, or allocation failed; @p out is zeroed.
 */
bool cwist_seq_split(const uint8_t *data, size_t len, uint16_t chunk_payload_size,
                     cwist_seq_message_t *out) {
    if (!data || len == 0 || chunk_payload_size == 0 || !out) return false;
    memset(out, 0, sizeof(*out));

    if (len > CWIST_SEQ_MAX_REASSEMBLED_SIZE) return false;
    uint32_t total32 = (uint32_t)((len + chunk_payload_size - 1) / chunk_payload_size);
    if (total32 == 0 || total32 > UINT16_MAX || total32 > CWIST_SEQ_MAX_CHUNKS)
        return false;
    uint16_t total = (uint16_t)total32;

    out->chunks = (uint8_t **)cwist_alloc_array(total, sizeof(uint8_t *));
    out->chunk_lens = (size_t *)cwist_alloc_array(total, sizeof(size_t));
    if (!out->chunks || !out->chunk_lens) {
        cwist_free(out->chunks);
        cwist_free(out->chunk_lens);
        memset(out, 0, sizeof(*out));
        return false;
    }

    for (uint16_t i = 0; i < total; i++) {
        size_t offset = (size_t)i * chunk_payload_size;
        size_t plen = len - offset;
        if (plen > chunk_payload_size) plen = chunk_payload_size;
        size_t chunk_len = CWIST_SEQ_HEADER_SIZE + plen;

        uint8_t *chunk = (uint8_t *)cwist_alloc(chunk_len);
        if (!chunk) {
            for (uint16_t j = 0; j < i; j++) cwist_free(out->chunks[j]);
            cwist_free(out->chunks);
            cwist_free(out->chunk_lens);
            memset(out, 0, sizeof(*out));
            return false;
        }

        cwist_seq_chunk_build_header(chunk, i + 1, total, (uint16_t)plen, chunk_payload_size);
        memcpy(chunk + CWIST_SEQ_HEADER_SIZE, data + offset, plen);
        out->chunks[i] = chunk;
        out->chunk_lens[i] = chunk_len;
    }

    out->count = total;
    return true;
}

/**
 * @brief Free all memory owned by a cwist_seq_message_t.
 *
 * Releases each chunk buffer plus the chunk and length arrays, then zeroes
 * the struct so it is safe to reuse. Does nothing if @p msg is NULL.
 *
 * @param msg Message to free; may be NULL.
 */
void cwist_seq_message_free(cwist_seq_message_t *msg) {
    if (!msg) return;
    if (msg->chunks) {
        for (size_t i = 0; i < msg->count; i++) cwist_free(msg->chunks[i]);
        cwist_free(msg->chunks);
    }
    cwist_free(msg->chunk_lens);
    memset(msg, 0, sizeof(*msg));
}

/* -------------------------------------------------------------------------- */
/* Assembler                                                                  */
/* -------------------------------------------------------------------------- */

/**
 * @brief Create an assembler with no reassembled-size limit.
 * @return New assembler, or NULL on allocation failure.
 */
cwist_seq_assembler_t *cwist_seq_assembler_create(void) {
    return cwist_seq_assembler_create_limited(0);
}

/**
 * @brief Create an assembler with a reassembled-size limit.
 *
 * Allocates an empty assembler state; buffers are allocated lazily on the
 * first cwist_seq_assembler_feed() call. Destroy with
 * cwist_seq_assembler_destroy().
 *
 * @param max_data_len Maximum accepted reassembled size in bytes, or 0 to use
 *                     the CWIST_SEQ_MAX_REASSEMBLED_SIZE default.
 * @return New assembler, or NULL on allocation failure.
 */
cwist_seq_assembler_t *cwist_seq_assembler_create_limited(size_t max_data_len) {
    cwist_seq_assembler_t *a = (cwist_seq_assembler_t *)cwist_alloc(sizeof(*a));
    if (!a) return NULL;
    memset(a, 0, sizeof(*a));
    a->max_data_len = max_data_len;
    return a;
}

/**
 * @brief Destroy an assembler and free all its buffers.
 * @param a Assembler to destroy; may be NULL.
 */
void cwist_seq_assembler_destroy(cwist_seq_assembler_t *a) {
    if (!a) return;
    seq_assembler_free_buffers(a);
    cwist_free(a);
}

/**
 * @brief Discard all received state, keeping the size limit.
 *
 * Frees the reassembly buffers but retains the max_data_len configured at
 * creation so the assembler can be reused for a new message. Does nothing if
 * @p a is NULL.
 *
 * @param a Assembler to reset; may be NULL.
 */
void cwist_seq_assembler_reset(cwist_seq_assembler_t *a) {
    if (!a) return;
    size_t max_data_len = a->max_data_len;
    seq_assembler_free_buffers(a);
    memset(a, 0, sizeof(*a));
    a->max_data_len = max_data_len;
}

/**
 * @brief Feed one sequenced chunk into the assembler.
 *
 * The first valid chunk establishes the message's total and chunk_size;
 * subsequent chunks must match them or are rejected. Identical duplicates are
 * accepted idempotently; a conflicting duplicate is flagged as contamination
 * (retaining the original bytes) and never overwrites good data. The total
 * message length is determined only when the final chunk (seq == total)
 * arrives, so reordered delivery is tolerated. On allocation failure all
 * state is cleared and false is returned.
 *
 * @param a     Assembler to feed.
 * @param chunk Parsed chunk to accept; payload bytes are copied into the
 *              reassembly buffer.
 * @retval true  The chunk was accepted (new data or an identical duplicate).
 * @retval false Invalid or inconsistent chunk, conflicting duplicate
 *         (contamination), size-limit exceeded, or allocation failure.
 */
bool cwist_seq_assembler_feed(cwist_seq_assembler_t *a, const cwist_seq_chunk_t *chunk) {
    if (!a || !chunk) return false;

    /* Validate sequence pair. */
    if (chunk->seq == 0 || chunk->total == 0 || chunk->total > CWIST_SEQ_MAX_CHUNKS ||
        chunk->seq > chunk->total)
        return false;
    if (chunk->payload_len == 0 || chunk->chunk_size == 0) return false;
    if (chunk->payload_len > chunk->chunk_size) return false;
    if (chunk->seq != chunk->total && chunk->payload_len != chunk->chunk_size) return false;
    if (!chunk->payload) return false;

    size_t ceiling = a->max_data_len ? a->max_data_len : CWIST_SEQ_MAX_REASSEMBLED_SIZE;
    size_t index = (size_t)chunk->seq - 1;
    size_t offset = index * (size_t)chunk->chunk_size;

    if (!a->have_state) {
        /* Reject uncompletable layouts and out-of-range first chunks before
         * allocating any tracking buffers: chunks 1..total-1 are full
         * chunk_size bytes and the final chunk has at least 1 byte, so the
         * minimum possible reassembled length is (total - 1) * chunk_size + 1. */
        size_t full_prefix = (size_t)(chunk->total - 1);
        if (full_prefix > (ceiling - 1) / (size_t)chunk->chunk_size) return false;
        if (offset > ceiling || chunk->payload_len > ceiling - offset) return false;

        /* Allocate only per-chunk tracking tables and store each chunk payload
         * individually so a single chunk never triggers a ceiling-sized
         * allocation (#2177). */
        uint8_t **chunks = (uint8_t **)cwist_alloc_array(chunk->total, sizeof(uint8_t *));
        bool *received = (bool *)cwist_alloc_array(chunk->total, sizeof(bool));
        uint16_t *payload_lens = (uint16_t *)cwist_alloc_array(chunk->total, sizeof(uint16_t));
        if (!chunks || !received || !payload_lens) {
            cwist_free(chunks);
            cwist_free(received);
            cwist_free(payload_lens);
            return false;
        }
        memset(chunks, 0, (size_t)chunk->total * sizeof(*chunks));
        a->total = chunk->total;
        a->chunk_size = chunk->chunk_size;
        a->chunks = chunks;
        a->received = received;
        a->payload_lens = payload_lens;
        a->have_state = true;
    } else {
        if (chunk->total != a->total || chunk->chunk_size != a->chunk_size) return false;
        if (offset > ceiling || chunk->payload_len > ceiling - offset) return false;
    }
    if (a->received[index]) {
        /* Safe duplicates are idempotent.  A different duplicate is data
         * corruption, not a retry, and must never overwrite good bytes. */
        const uint8_t *existing = NULL;
        if (a->chunks) {
            existing = a->chunks[index];
        } else if (a->data && offset <= a->total_len && chunk->payload_len <= a->total_len - offset) {
            existing = a->data + offset;
        }
        bool identical = existing && a->payload_lens[index] == chunk->payload_len &&
                         memcmp(existing, chunk->payload, chunk->payload_len) == 0;
        if (!identical) a->contaminated = true;
        return identical;
    }

    if (!a->chunks) return false;
    uint8_t *copy = (uint8_t *)cwist_alloc(chunk->payload_len);
    if (!copy) return false;
    memcpy(copy, chunk->payload, chunk->payload_len);

    a->chunks[index] = copy;
    a->received[index] = true;
    a->payload_lens[index] = chunk->payload_len;
    if (chunk->seq == chunk->total) {
        a->total_len = offset + chunk->payload_len;
    }
    a->received_count++;
    return true;
}

/**
 * @brief Check whether all chunks of the message have been received intact.
 *
 * Completion requires every chunk to be present, no conflicting duplicates
 * (contamination), and the final chunk to have arrived so the total length is
 * known.
 *
 * @param a Assembler to query; may be NULL.
 * @retval true  The message is fully reassembled and clean.
 * @retval false Not complete, or @p a is NULL.
 */
bool cwist_seq_assembler_is_complete(const cwist_seq_assembler_t *a) {
    return a && a->have_state && !a->contaminated && a->received_count == a->total &&
           a->received[a->total - 1] && a->total_len > 0;
}

/**
 * @brief List the sequence numbers of missing chunks.
 *
 * Returns the count of missing chunks and, when @p out has capacity, writes
 * their 1-based sequence numbers in ascending order. Returns 0 if the
 * assembler has no state or the message is already complete; in those cases
 * nothing is written to @p out.
 *
 * @param a       Assembler to query; may be NULL.
 * @param out     Optional array to receive missing sequence numbers.
 * @param out_cap Number of elements @p out can hold; ignored when @p out is
 *                NULL.
 * @return Total number of missing chunks (may exceed @p out_cap).
 */
size_t cwist_seq_assembler_recovery_targets(const cwist_seq_assembler_t *a, uint16_t *out,
                                            size_t out_cap) {
    if (!a || !a->have_state || cwist_seq_assembler_is_complete(a)) return 0;

    size_t missing = 0;
    for (uint16_t i = 0; i < a->total; ++i) {
        if (!a->received[i]) {
            if (out && missing < out_cap) out[missing] = (uint16_t)(i + 1);
            missing++;
        }
    }
    return missing;
}

/**
 * @brief Access the fully reassembled message.
 *
 * Succeeds only when cwist_seq_assembler_is_complete() is true. The returned
 * pointer refers to the assembler's internal buffer, which remains valid
 * until the assembler is reset, destroyed, or fed another chunk; ownership
 * stays with the assembler.
 *
 * @param a       Assembler to query.
 * @param out_data Receives a pointer to the reassembled bytes.
 * @param out_len  Receives the reassembled length in bytes.
 * @retval true  The message is complete; outputs are populated.
 * @retval false The message is incomplete or an output pointer is NULL.
 */
bool cwist_seq_assembler_get_data(cwist_seq_assembler_t *a, const uint8_t **out_data,
                                  size_t *out_len) {
    if (!cwist_seq_assembler_is_complete(a) || !out_data || !out_len) return false;
    if (!a->data) {
        if (!a->chunks) return false;
        uint8_t *buf = (uint8_t *)cwist_alloc(a->total_len);
        if (!buf) return false;
        for (uint16_t i = 0; i < a->total; i++) {
            size_t off = (size_t)i * (size_t)a->chunk_size;
            if (!a->chunks[i] || off > a->total_len || a->payload_lens[i] > a->total_len - off) {
                cwist_free(buf);
                return false;
            }
            memcpy(buf + off, a->chunks[i], a->payload_lens[i]);
        }
        for (uint16_t i = 0; i < a->total; i++) cwist_free(a->chunks[i]);
        cwist_free(a->chunks);
        a->chunks = NULL;
        a->data = buf;
    }
    *out_data = a->data;
    *out_len = a->total_len;
    return true;
}
