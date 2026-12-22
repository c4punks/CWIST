/**
 * @file test_seq.c
 * @brief Unit tests for the CWIST sequenced-message protocol.
 */

#include <cwist/core/seq/seq.h>
#include <cwist/core/mem/alloc.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>

static void test_split_and_reassemble(void) {
    printf("Testing seq split/reassemble...\n");
    const char *msg = "1234567890";
    cwist_seq_message_t split;
    assert(cwist_seq_split((const uint8_t *)msg, strlen(msg), 3, &split));
    assert(split.count == 4);

    cwist_seq_assembler_t *a = cwist_seq_assembler_create();
    assert(a != NULL);

    /* Feed out of order. */
    cwist_seq_chunk_t chunk;
    assert(cwist_seq_chunk_parse(split.chunks[2], split.chunk_lens[2], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));
    assert(!cwist_seq_assembler_is_complete(a));

    assert(cwist_seq_chunk_parse(split.chunks[0], split.chunk_lens[0], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));
    assert(!cwist_seq_assembler_is_complete(a));

    assert(cwist_seq_chunk_parse(split.chunks[3], split.chunk_lens[3], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));
    assert(!cwist_seq_assembler_is_complete(a));

    assert(cwist_seq_chunk_parse(split.chunks[1], split.chunk_lens[1], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));
    assert(cwist_seq_assembler_is_complete(a));

    const uint8_t *out = NULL;
    size_t out_len = 0;
    assert(cwist_seq_assembler_get_data(a, &out, &out_len));
    assert(out_len == strlen(msg));
    assert(memcmp(out, msg, out_len) == 0);

    cwist_seq_assembler_destroy(a);
    cwist_seq_message_free(&split);

    /* Test raw chunk header construction and parsing */
    uint8_t raw[CWIST_SEQ_HEADER_SIZE + 100] = {0};
    cwist_seq_chunk_build_header(raw, 1, 5, 100, 100);
    cwist_seq_chunk_t raw_chunk;
    assert(cwist_seq_chunk_parse(raw, sizeof(raw), &raw_chunk));
    assert(raw_chunk.seq == 1);
    assert(raw_chunk.total == 5);
    assert(raw_chunk.payload_len == 100);
    assert(raw_chunk.chunk_size == 100);
    assert(raw_chunk.payload == raw + CWIST_SEQ_HEADER_SIZE);
    /* The header alone is rejected: it promises 100 payload bytes. */
    assert(!cwist_seq_chunk_parse(raw, CWIST_SEQ_HEADER_SIZE, &raw_chunk));

    printf("  Passed split/reassemble.\n");
}

static void test_duplicate_discard(void) {
    printf("Testing duplicate chunk discard...\n");
    const char *msg = "hello world";
    cwist_seq_message_t split;
    assert(cwist_seq_split((const uint8_t *)msg, strlen(msg), 4, &split));

    cwist_seq_assembler_t *a = cwist_seq_assembler_create();
    cwist_seq_chunk_t chunk;
    assert(cwist_seq_chunk_parse(split.chunks[0], split.chunk_lens[0], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));
    /* Feed the same chunk again: should be ignored. */
    assert(cwist_seq_assembler_feed(a, &chunk));

    assert(cwist_seq_chunk_parse(split.chunks[1], split.chunk_lens[1], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));
    assert(cwist_seq_chunk_parse(split.chunks[2], split.chunk_lens[2], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));
    assert(cwist_seq_assembler_is_complete(a));

    const uint8_t *out = NULL;
    size_t out_len = 0;
    assert(cwist_seq_assembler_get_data(a, &out, &out_len));
    assert(out_len == strlen(msg));
    assert(memcmp(out, msg, out_len) == 0);

    cwist_seq_assembler_destroy(a);
    cwist_seq_message_free(&split);
    printf("  Passed duplicate discard.\n");
}

static void test_invalid_chunk(void) {
    printf("Testing invalid sequence pair discard...\n");
    uint8_t bad[CWIST_SEQ_HEADER_SIZE] = {0};
    cwist_seq_chunk_t chunk;
    assert(!cwist_seq_chunk_parse(bad, sizeof(bad), &chunk));

    uint8_t dup_seq[CWIST_SEQ_HEADER_SIZE] = {0, 1, 0, 3, 0, 1, 0, 1};
    /* seq=1 total=3 payload_len=1 chunk_size=1: valid header, but payload missing. */
    assert(!cwist_seq_chunk_parse(dup_seq, sizeof(dup_seq), &chunk));

    uint8_t oversize[CWIST_SEQ_HEADER_SIZE] = {0, 1, 0, 1, 0, 5, 0, 3};
    /* payload_len > chunk_size: invalid. */
    assert(!cwist_seq_chunk_parse(oversize, sizeof(oversize), &chunk));
    printf("  Passed invalid chunk discard.\n");
}

static void test_single_chunk(void) {
    printf("Testing single-chunk message...\n");
    const char *msg = "tiny";
    cwist_seq_message_t split;
    assert(cwist_seq_split((const uint8_t *)msg, strlen(msg), 1024, &split));
    assert(split.count == 1);

    cwist_seq_chunk_t chunk;
    assert(cwist_seq_chunk_parse(split.chunks[0], split.chunk_lens[0], &chunk));
    assert(chunk.seq == 1 && chunk.total == 1);
    assert(chunk.payload_len == strlen(msg));

    cwist_seq_assembler_t *a = cwist_seq_assembler_create();
    assert(cwist_seq_assembler_feed(a, &chunk));
    assert(cwist_seq_assembler_is_complete(a));

    const uint8_t *out = NULL;
    size_t out_len = 0;
    assert(cwist_seq_assembler_get_data(a, &out, &out_len));
    assert(out_len == strlen(msg));
    assert(memcmp(out, msg, out_len) == 0);

    cwist_seq_assembler_destroy(a);
    cwist_seq_message_free(&split);
    printf("  Passed single chunk.\n");
}

static void test_final_chunk_first_recovery_targets(void) {
    printf("Testing final-chunk-first recovery...\n");
    const char *msg = "1234567890";
    cwist_seq_message_t split;
    assert(cwist_seq_split((const uint8_t *)msg, strlen(msg), 3, &split));

    cwist_seq_assembler_t *a = cwist_seq_assembler_create();
    cwist_seq_chunk_t chunk;
    /* This used to allocate only one byte of body space and reject seq 1-3. */
    assert(cwist_seq_chunk_parse(split.chunks[3], split.chunk_lens[3], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));

    uint16_t retry[3] = {0};
    assert(cwist_seq_assembler_recovery_targets(a, retry, 3) == 3);
    assert(retry[0] == 1 && retry[1] == 2 && retry[2] == 3);

    for (size_t i = 0; i < 3; ++i) {
        assert(cwist_seq_chunk_parse(split.chunks[i], split.chunk_lens[i], &chunk));
        assert(cwist_seq_assembler_feed(a, &chunk));
    }
    const uint8_t *out = NULL;
    size_t out_len = 0;
    assert(cwist_seq_assembler_get_data(a, &out, &out_len));
    assert(out_len == strlen(msg) && memcmp(out, msg, out_len) == 0);

    cwist_seq_assembler_destroy(a);
    cwist_seq_message_free(&split);
    printf("  Passed final-chunk-first recovery.\n");
}

static void test_conflicting_duplicate_rejected(void) {
    printf("Testing conflicting duplicate rejection...\n");
    const char *msg = "abcdef";
    cwist_seq_message_t split;
    assert(cwist_seq_split((const uint8_t *)msg, strlen(msg), 3, &split));
    cwist_seq_assembler_t *a = cwist_seq_assembler_create();
    cwist_seq_chunk_t chunk;
    assert(cwist_seq_chunk_parse(split.chunks[0], split.chunk_lens[0], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));
    uint8_t altered[11];
    memcpy(altered, split.chunks[0], sizeof(altered));
    altered[CWIST_SEQ_HEADER_SIZE] ^= 1;
    assert(cwist_seq_chunk_parse(altered, sizeof(altered), &chunk));
    assert(!cwist_seq_assembler_feed(a, &chunk));
    cwist_seq_assembler_destroy(a);
    cwist_seq_message_free(&split);
    printf("  Passed conflicting duplicate rejection.\n");
}

static void test_reset_preserves_limit(void) {
    printf("Testing reset preserves max_data_len limit...\n");
    cwist_seq_assembler_t *a = cwist_seq_assembler_create_limited(10);
    assert(a != NULL);

    const char *msg1 = "test";
    cwist_seq_message_t split1;
    assert(cwist_seq_split((const uint8_t *)msg1, strlen(msg1), 4, &split1));
    cwist_seq_chunk_t chunk;
    assert(cwist_seq_chunk_parse(split1.chunks[0], split1.chunk_lens[0], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));
    assert(cwist_seq_assembler_is_complete(a));
    cwist_seq_message_free(&split1);

    cwist_seq_assembler_reset(a);

    /* Uncompletable layout (2 chunks of 10 bytes => min 11 bytes > limit 10)
     * is rejected immediately on the first chunk without poisoning state. */
    const char *msg2 = "01234567890123456789";
    cwist_seq_message_t split2;
    assert(cwist_seq_split((const uint8_t *)msg2, strlen(msg2), 10, &split2));
    assert(cwist_seq_chunk_parse(split2.chunks[0], split2.chunk_lens[0], &chunk));
    assert(!cwist_seq_assembler_feed(a, &chunk));

    /* Completable layout (2 chunks of 8 bytes => min 9 <= 10) accepts chunk 1
     * but rejects chunk 2 when its length pushes total past 10. */
    const char *msg3 = "0123456789ab";
    cwist_seq_message_t split3;
    assert(cwist_seq_split((const uint8_t *)msg3, strlen(msg3), 8, &split3));
    assert(cwist_seq_chunk_parse(split3.chunks[0], split3.chunk_lens[0], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));
    assert(cwist_seq_chunk_parse(split3.chunks[1], split3.chunk_lens[1], &chunk));
    assert(!cwist_seq_assembler_feed(a, &chunk));

    cwist_seq_assembler_destroy(a);
    cwist_seq_message_free(&split2);
    cwist_seq_message_free(&split3);
    printf("  Passed reset preserves limit.\n");
}

static void test_short_final_chunk_fits_actual_limit(void) {
    printf("Testing short final chunk against the actual message limit...\n");
    uint8_t data[101] = {0};
    cwist_seq_message_t split;
    assert(cwist_seq_split(data, sizeof(data), 100, &split));
    cwist_seq_assembler_t *a = cwist_seq_assembler_create_limited(150);
    assert(a != NULL);

    cwist_seq_chunk_t chunk;
    assert(cwist_seq_chunk_parse(split.chunks[1], split.chunk_lens[1], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));
    assert(cwist_seq_chunk_parse(split.chunks[0], split.chunk_lens[0], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));

    const uint8_t *assembled = NULL;
    size_t assembled_len = 0;
    assert(cwist_seq_assembler_get_data(a, &assembled, &assembled_len));
    assert(assembled_len == sizeof(data) && memcmp(assembled, data, sizeof(data)) == 0);
    cwist_seq_assembler_destroy(a);
    cwist_seq_message_free(&split);
    printf("  Passed short final chunk limit.\n");
}

static void test_over_limit_first_chunk_allows_recovery(void) {
    cwist_seq_assembler_t *a = cwist_seq_assembler_create_limited(4);
    assert(a != NULL);
    const uint8_t data[] = {'x', 'y'};
    cwist_seq_chunk_t bad = {.seq = 2, .total = 2, .payload_len = 2, .chunk_size = 4, .payload = data};
    assert(!cwist_seq_assembler_feed(a, &bad));

    cwist_seq_message_t split;
    assert(cwist_seq_split(data, sizeof(data), 2, &split));
    cwist_seq_chunk_t chunk;
    assert(cwist_seq_chunk_parse(split.chunks[0], split.chunk_lens[0], &chunk));
    assert(cwist_seq_assembler_feed(a, &chunk));
    const uint8_t *assembled = NULL;
    size_t assembled_len = 0;
    assert(cwist_seq_assembler_get_data(a, &assembled, &assembled_len));
    assert(assembled_len == sizeof(data) && memcmp(assembled, data, sizeof(data)) == 0);
    cwist_seq_assembler_destroy(a);
    cwist_seq_message_free(&split);
}

static void test_amplification_and_layout_validation(void) {
    printf("Testing amplification DoS and layout validation...\n");
    const uint8_t one = 'A';

    /* 9-byte packet claiming 8192 chunks of 65535 bytes must be rejected
     * before allocating any reassembly buffer. */
    cwist_seq_assembler_t *a = cwist_seq_assembler_create();
    assert(a != NULL);
    cwist_seq_chunk_t huge = {
        .seq = 8192, .total = 8192, .payload_len = 1, .chunk_size = 65535, .payload = &one};
    assert(!cwist_seq_assembler_feed(a, &huge));
    assert(!cwist_seq_assembler_is_complete(a));
    assert(cwist_seq_assembler_recovery_targets(a, NULL, 0) == 0);
    /* Still clean and usable for a valid message without reset. */
    cwist_seq_chunk_t ok_small = {
        .seq = 1, .total = 1, .payload_len = 1, .chunk_size = 1, .payload = &one};
    assert(cwist_seq_assembler_feed(a, &ok_small));
    assert(cwist_seq_assembler_is_complete(a));
    cwist_seq_assembler_destroy(a);

    /* Bounded assembler rejects uncompletable layout (min 8,387,585 > 1024)
     * without allocating or poisoning state. */
    cwist_seq_assembler_t *limited = cwist_seq_assembler_create_limited(1024);
    assert(limited != NULL);
    uint8_t block[1024];
    memset(block, 'B', sizeof(block));
    cwist_seq_chunk_t poison = {
        .seq = 1, .total = 8192, .payload_len = 1024, .chunk_size = 1024, .payload = block};
    assert(!cwist_seq_assembler_feed(limited, &poison));
    assert(cwist_seq_assembler_recovery_targets(limited, NULL, 0) == 0);

    /* Subsequent valid message succeeds on the same assembler. */
    cwist_seq_chunk_t valid = {
        .seq = 1, .total = 1, .payload_len = 512, .chunk_size = 512, .payload = block};
    assert(cwist_seq_assembler_feed(limited, &valid));
    assert(cwist_seq_assembler_is_complete(limited));
    cwist_seq_assembler_destroy(limited);
    printf("  Passed amplification and layout validation.\n");
}

int main(void) {
    test_amplification_and_layout_validation();
    test_over_limit_first_chunk_allows_recovery();
    test_split_and_reassemble();
    test_duplicate_discard();
    test_invalid_chunk();
    test_single_chunk();
    test_final_chunk_first_recovery_targets();
    test_conflicting_duplicate_rejected();
    test_reset_preserves_limit();
    test_short_final_chunk_fits_actual_limit();
    printf("All seq tests passed!\n");
    return 0;
}
