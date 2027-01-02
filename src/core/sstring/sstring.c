#include <cwist/core/sstring/sstring.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/sys/err/cwist_err.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <ctype.h>

/**
 * @file sstring.c
 * @brief Mutable string helpers used throughout CWIST for request/response and utility text
 * handling.
 */

/** @brief Forward declaration for the method-table size callback. */
size_t cwist_sstring_get_size(cwist_sstring *str);
/** @brief Forward declaration for the method-table compare callback. */
int cwist_sstring_compare_sstring(cwist_sstring *left, const cwist_sstring *right);
/** @brief Forward declaration for the method-table copy callback. */
cwist_error_t cwist_sstring_copy_sstring(cwist_sstring *origin, const cwist_sstring *from);
/** @brief Forward declaration for the method-table append callback. */
cwist_error_t cwist_sstring_append_sstring(cwist_sstring *str, const cwist_sstring *from);
/** @brief Forward declaration for the escaped-append method-table callback. */
cwist_error_t cwist_sstring_append_sstring_escaped(cwist_sstring *str, const cwist_sstring *from);

/**
 * @brief Ensure @p str owns a writable buffer with room for @p needed bytes (+NUL).
 *
 * Owned buffers are grown in place via cwist_realloc with geometric headroom
 * (doubling), so repeated appends amortize to O(total bytes) instead of the
 * O(n^2) of exact-fit reallocation; the reserved capacity is cached in
 * str->capacity. Region views (cwist_sstring_adopt_region) realloc the
 * allocation base and keep data at its offset into it. When str->capacity
 * is 0 (unknown, e.g. buffers assigned outside this module) growth falls
 * back to exact-fit reallocation.
 * Borrowed buffers (static storage or arena chunks, see cwist_sstring_borrow)
 * are detached: a fresh heap buffer is allocated and the first @p preserve_len
 * bytes are carried over, leaving the borrowed source untouched.
 *
 * @param str String object to prepare.
 * @param needed Required payload capacity in bytes (excluding the NUL).
 * @param preserve_len Leading bytes of the old contents to keep when detaching.
 * @return The (possibly new) buffer, or NULL on allocation failure with the
 *         string left unchanged. On success the new capacity is recorded in
 *         str->capacity; callers must clear borrows_buffer.
 */
static char *cwist_sstring_reserve(cwist_sstring *str, size_t needed, size_t preserve_len) {
    if (!str->borrows_buffer && str->data && str->capacity >= needed) return str->data;

    size_t new_cap = str->capacity ? str->capacity : 16;
    while (new_cap < needed) {
        if (new_cap > (SIZE_MAX - 1) / 2) {
            new_cap = needed;
            break;
        }
        new_cap *= 2;
    }

    if (new_cap == SIZE_MAX) return NULL;
    char *result;
    if (str->borrows_buffer) {
        result = (char *)cwist_alloc(new_cap + 1);
        if (result) {
            if (str->data && preserve_len > 0) memcpy(result, str->data, preserve_len);
            str->base = result;
            str->capacity = new_cap;
        }
        return result;
    }

    char *orig = str->base ? str->base : str->data;
    const size_t lead = (str->base && str->data) ? (size_t)(str->data - str->base) : 0;
    if (lead > SIZE_MAX - new_cap - 1) return NULL;
    char *grown = (char *)cwist_realloc(orig, lead + new_cap + 1);
    if (!grown) return NULL;
    str->base = grown;
    str->capacity = new_cap;
    return grown + lead;
}

static bool sstring_aliases(const cwist_sstring *str, const char *p);
static size_t sstring_content_len(const cwist_sstring *str);

/**
 * @brief Replace the string contents with an arbitrary byte range.
 * @param str Target string object.
 * @param data Source bytes to copy.
 * @param len Number of source bytes to copy.
 * @return ERR_SSTRING_OKAY on success, or an error payload describing the failure.
 */
cwist_error_t cwist_sstring_assign_len(cwist_sstring *str, const char *data, size_t len) {
    if (!str) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }
    if (len == SIZE_MAX) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_RESIZE_TOO_LARGE;
        return err;
    }
    if (str->is_fixed && len > str->size) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_CONSTANT;
        return err;
    }
    if (data && len > 0 && sstring_aliases(str, data)) {
        char *copy = (char *)cwist_alloc(len + 1);
        if (!copy) {
            cwist_error_t err = make_error(CWIST_ERR_JSON);
            err.error.err_json = cJSON_CreateObject();
            cJSON_AddStringToObject(err.error.err_json, "err",
                                    "cannot assign string: memory is full");
            return err;
        }
        memcpy(copy, data, len);
        copy[len] = '\0';
        cwist_error_t err = cwist_sstring_assign_len(str, copy, len);
        cwist_free(copy);
        return err;
    }

    if (str->is_fixed) {
        if (len > 0 && !str->data) {
            cwist_error_t err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_NULL_STRING;
            return err;
        }
        if (data && len > 0) memcpy(str->data, data, len);
        if (str->data) str->data[len] = '\0';
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_OKAY;
        return err;
    }

    char *new_data = cwist_sstring_reserve(str, len, 0);
    if (!new_data) {
        cwist_error_t err = make_error(CWIST_ERR_JSON);
        err.error.err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(err.error.err_json, "err", "cannot assign string: memory is full");
        return err;
    }
    str->data = new_data;
    str->borrows_buffer = false;
    str->size = len;
    if (data && len > 0) memcpy(str->data, data, len);
    if (str->data) str->data[len] = '\0';

    cwist_error_t err = make_error(CWIST_ERR_INT8);
    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

/**
 * @brief Point the string at external storage without copying.
 * @param str Target string object; any owned buffer it holds is released.
 * @param data Borrowed bytes; must outlive the string (literal, arena chunk, ...).
 * @param len Length of the borrowed bytes.
 * @return ERR_SSTRING_OKAY on success, or ERR_SSTRING_NULL_STRING for NULL input.
 * @note The first mutating call detaches the contents into owned heap
 *       storage, so the borrowed source is never written through.
 */
cwist_error_t cwist_sstring_borrow(cwist_sstring *str, const char *data, size_t len) {
    cwist_error_t err = make_error(CWIST_ERR_INT8);
    if (!str) {
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }

    if (str->data && !str->borrows_buffer) {
        cwist_free(str->base ? str->base : str->data);
    }
    str->base = NULL;
    str->data = (char *)(data ? data : "");
    str->size = data ? len : 0;
    str->capacity = 0; ///< borrowed capacity is unknown until detach
    str->borrows_buffer = true;
    str->is_fixed = false;

    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

/**
 * @brief Adopt a heap buffer as the string contents without copying.
 * @param str Target string object; any owned buffer it holds is released.
 * @param buf cwist_alloc'd buffer with room for a NUL at buf[len]; ownership
 *        transfers to the string (freed on destroy/reassign). NULL clears.
 * @param len Payload length in bytes.
 * @return ERR_SSTRING_OKAY on success, or ERR_SSTRING_NULL_STRING for NULL input.
 */
cwist_error_t cwist_sstring_adopt_len(cwist_sstring *str, char *buf, size_t len) {
    cwist_error_t err = make_error(CWIST_ERR_INT8);
    if (!str) {
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }

    if (str->data && !str->borrows_buffer) {
        cwist_free(str->base ? str->base : str->data);
    }
    str->base = buf;
    str->data = buf;
    str->size = buf ? len : 0;
    str->capacity = 0; ///< adopted buffer size is unknown beyond len + NUL
    str->borrows_buffer = false;
    str->is_fixed = false;
    if (buf) buf[len] = '\0';

    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

/**
 * @brief Adopt a heap buffer as a region view without copying.
 * @param str Target string object; any owned buffer it holds is released.
 * @param base cwist_alloc'd allocation base; ownership transfers to the
 *        string (freed on destroy/reassign). NULL clears.
 * @param offset Payload start relative to @p base.
 * @param len Payload length in bytes; base[offset + len] must be the NUL slot.
 * @return ERR_SSTRING_OKAY on success, or ERR_SSTRING_NULL_STRING for NULL input.
 * @note Growth reallocs @p base and preserves the offset, so data keeps
 *       viewing the same region.
 */
cwist_error_t cwist_sstring_adopt_region(cwist_sstring *str, char *base, size_t offset,
                                         size_t len) {
    cwist_error_t err = make_error(CWIST_ERR_INT8);
    if (!str) {
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }

    if (str->data && !str->borrows_buffer) {
        cwist_free(str->base ? str->base : str->data);
    }
    str->base = base;
    str->data = base ? base + offset : NULL;
    str->size = base ? len : 0;
    str->capacity = 0; ///< adopted region size is unknown beyond len + NUL
    str->borrows_buffer = false;
    str->is_fixed = false;
    if (base) base[offset + len] = '\0';

    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

/**
 * @brief Append an arbitrary byte range to the end of the string.
 * @param str Target string object.
 * @param data Source bytes to append.
 * @param len Number of source bytes to append.
 * @return ERR_SSTRING_OKAY on success, or an error payload describing the failure.
 */
cwist_error_t cwist_sstring_append_len(cwist_sstring *str, const char *data, size_t len) {
    if (!str) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }
    if (!data || len == 0) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_OKAY;
        return err;
    }
    size_t current_len = str->is_fixed ? sstring_content_len(str) : str->size;
    if (current_len == SIZE_MAX || len > SIZE_MAX - current_len - 1) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_RESIZE_TOO_LARGE;
        return err;
    }
    if (str->is_fixed && (current_len > str->size || len > str->size - current_len)) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_CONSTANT;
        return err;
    }
    if (sstring_aliases(str, data)) {
        char *copy = cwist_alloc(len + 1);
        if (!copy) {
            cwist_error_t err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_RESIZE_TOO_LARGE;
            return err;
        }
        memcpy(copy, data, len);
        copy[len] = '\0';
        cwist_error_t err = cwist_sstring_append_len(str, copy, len);
        cwist_free(copy);
        return err;
    }

    size_t new_size = current_len + len;

    if (str->is_fixed) {
        if (!str->data) {
            cwist_error_t err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_NULL_STRING;
            return err;
        }
        memcpy(str->data + current_len, data, len);
        str->data[new_size] = '\0';
    } else {
        char *new_data = cwist_sstring_reserve(str, new_size, current_len);
        if (!new_data) {
            cwist_error_t err = make_error(CWIST_ERR_JSON);
            err.error.err_json = cJSON_CreateObject();
            cJSON_AddStringToObject(err.error.err_json, "err", "Cannot append: memory full");
            return err;
        }
        str->data = new_data;
        str->borrows_buffer = false;
        memcpy(str->data + current_len, data, len);
        str->size = new_size;
        str->data[new_size] = '\0';
    }

    cwist_error_t err = make_error(CWIST_ERR_INT8);
    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

/**
 * @brief Initialize a mutable string with the default append/copy behavior.
 * @param str String object to initialize in caller-owned storage.
 * @return ERR_SSTRING_OKAY on success, or ERR_SSTRING_NULL_STRING for NULL input.
 */
cwist_error_t cwist_sstring_init(cwist_sstring *str) {
    cwist_error_t err = make_error(CWIST_ERR_INT8);
    if (!str) {
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }

    str->data = NULL;
    str->size = 0;
    str->capacity = 0;
    str->base = NULL;
    str->is_fixed = false;
    str->owns_storage = false;
    str->borrows_buffer = false;
    str->get_size = cwist_sstring_get_size;
    str->compare = cwist_sstring_compare_sstring;
    str->copy = cwist_sstring_copy_sstring;
    str->append = cwist_sstring_append_sstring;

    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

/**
 * @brief Initialize a mutable string whose append helper performs HTML escaping.
 * @param str String object to initialize in caller-owned storage.
 * @return ERR_SSTRING_OKAY on success, or ERR_SSTRING_NULL_STRING for NULL input.
 */
cwist_error_t cwist_sstring_init_escaped(cwist_sstring *str) {
    cwist_error_t err = make_error(CWIST_ERR_INT8);
    if (!str) {
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }

    str->data = NULL;
    str->size = 0;
    str->capacity = 0;
    str->base = NULL;
    str->is_fixed = false;
    str->owns_storage = false;
    str->borrows_buffer = false;
    str->get_size = cwist_sstring_get_size;
    str->compare = cwist_sstring_compare_sstring;
    str->copy = cwist_sstring_copy_sstring;
    str->append = cwist_sstring_append_sstring_escaped;

    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

/**
 * @brief Return the cached string size in bytes.
 * @param str String object to inspect.
 * @return Stored size, or 0 when the string is NULL.
 */
size_t cwist_sstring_get_size(cwist_sstring *str) {
    return str ? str->size : 0;
}

static inline const char *sstring_as_text(const cwist_sstring *s) {
    return (s && s->data) ? s->data : "";
}

/**
 * @brief Length of the string's payload.
 * @details A growable string's length is str->size, which counts embedded NUL
 *          bytes written by assign_len()/append_len() (#963). A fixed string
 *          uses size as its capacity, so its length is the C string length.
 */
static size_t sstring_content_len(const cwist_sstring *str) {
    if (!str || !str->data) return 0;
    return str->is_fixed ? strlen(str->data) : str->size;
}

static size_t sstring_cstr_len(const cwist_sstring *str) {
    size_t len = sstring_content_len(str);
    size_t used = 0;
    while (used < len && str->data[used]) used++;
    return used;
}

static int sstring_compare_bounded(const char *left, size_t left_len, const char *right,
                                   size_t right_len) {
    size_t i = 0;
    for (;;) {
        bool left_end = i >= left_len || left[i] == '\0';
        bool right_end = i >= right_len || right[i] == '\0';
        if (left_end || right_end) {
            if (left_end && right_end) return 0;
            return left_end ? -1 : 1;
        }
        unsigned char l = (unsigned char)left[i];
        unsigned char r = (unsigned char)right[i];
        if (l != r) return (int)l - (int)r;
        i++;
    }
}

/**
 * @brief Compare two CWIST string objects using strcmp semantics.
 * @param left Left-hand string.
 * @param right Right-hand string.
 * @return Negative, zero, or positive depending on lexical ordering.
 */
int cwist_sstring_compare_sstring(cwist_sstring *left, const cwist_sstring *right) {
    return sstring_compare_bounded(sstring_as_text(left), sstring_content_len(left),
                                   sstring_as_text(right), sstring_content_len(right));
}

/**
 * @brief Trim leading ASCII whitespace from the string in place.
 * @param str String object to mutate.
 * @return ERR_SSTRING_OKAY on success, or ERR_SSTRING_NULL_STRING for invalid input.
 */
cwist_error_t cwist_sstring_ltrim(cwist_sstring *str) {
    cwist_error_t err = make_error(CWIST_ERR_INT8);
    err.error.err_i8 = ERR_SSTRING_NULL_STRING;
    if (!str || !str->data) return err;

    size_t len = sstring_content_len(str);
    size_t start = 0;
    while (start < len && isspace((unsigned char)str->data[start])) {
        start++;
    }

    if (start > 0) {
        if (str->borrows_buffer) {
            char *new_data = cwist_sstring_reserve(str, len - start, 0);
            if (!new_data) {
                err.error.err_i8 = ERR_SSTRING_NULL_STRING;
                return err;
            }
            memcpy(new_data, str->data + start, len - start);
            new_data[len - start] = '\0';
            str->data = new_data;
            str->borrows_buffer = false;
        } else {
            memmove(str->data, str->data + start, len - start + 1);
        }
        if (!str->is_fixed) str->size = len - start;
    }

    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

/**
 * @brief Trim trailing ASCII whitespace from the string in place.
 * @param str String object to mutate.
 * @return ERR_SSTRING_OKAY on success, or an error describing invalid input.
 */
cwist_error_t cwist_sstring_rtrim(cwist_sstring *str) {
    cwist_error_t err = make_error(CWIST_ERR_INT8);
    err.error.err_i8 = ERR_SSTRING_NULL_STRING;
    if (!str || !str->data) return err;

    size_t len = sstring_content_len(str);

    if (len == 0) {
        err.error.err_i8 = ERR_SSTRING_OKAY;
        return err;
    }

    size_t end = len - 1;
    while (end < len && isspace((unsigned char)str->data[end])) {
        end--;
    }

    if (str->borrows_buffer) {
        char *new_data = cwist_sstring_reserve(str, end + 1, end + 1);
        if (!new_data) {
            err.error.err_i8 = ERR_SSTRING_NULL_STRING;
            return err;
        }
        str->data = new_data;
        str->borrows_buffer = false;
    }

    str->data[end + 1] = '\0';
    if (!str->is_fixed) str->size = end + 1;

    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

/**
 * @brief Trim both leading and trailing ASCII whitespace from the string.
 * @param str String object to mutate.
 * @return ERR_SSTRING_OKAY on success, or the first trim error encountered.
 */
cwist_error_t cwist_sstring_trim(cwist_sstring *str) {
    cwist_error_t err = cwist_sstring_rtrim(str);
    if (err.error.err_i8 != ERR_SSTRING_OKAY) return err;
    return cwist_sstring_ltrim(str);
}

/**
 * @brief Resize the string buffer, optionally allowing truncation.
 * @param str String object to resize.
 * @param new_size Requested new size in bytes.
 * @param blow_data When true, allow shrinking below the current content length.
 * @return ERR_SSTRING_OKAY on success, or an error describing the resize failure.
 */
cwist_error_t cwist_sstring_change_size(cwist_sstring *str, size_t new_size, bool blow_data) {
    cwist_error_t err = make_error(CWIST_ERR_INT8);

    if (!str) {
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }

    if (str->is_fixed) {
        err.error.err_i8 = ERR_SSTRING_CONSTANT;
        return err;
    }

    size_t current_len = sstring_content_len(str);

    if (new_size < current_len && !blow_data) {
        err = make_error(CWIST_ERR_JSON);
        err.error.err_json = cJSON_CreateObject();
        cJSON_AddStringToObject(
            err.error.err_json, "err",
            "New size is smaller than current data length and blow_data is false.");
        return err;
    }

    size_t keep = current_len < new_size ? current_len : new_size;
    bool was_borrowed = str->borrows_buffer;
    char *new_data = cwist_sstring_reserve(str, new_size, keep);
    if (!new_data) {
        err.error.err_i8 = ERR_SSTRING_RESIZE_TOO_LARGE;
        return err;
    }

    str->data = new_data;
    str->borrows_buffer = false;

    if (new_size < current_len) {
        str->size = new_size;
        str->data[new_size] = '\0';
    } else {
        if (current_len == 0 || was_borrowed) {
             /* Detached buffers carry no NUL past the preserved payload. */
            str->data[current_len] = '\0';
        }
        // str->size remains current_len (existing data preserved)
    }

    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

/**
 * @brief Report whether @p p points into @p str's own buffer.
 *
 * Assign and append take a plain C string that may alias the destination
 * (cwist_sstring_append_sstring(s, s), or a pointer into s->data). Growing
 * the buffer would then free the source before it is copied, and even
 * without growth strcpy/strcat on overlapping memory is undefined. Callers
 * work from a private copy when this returns true.
 */
static bool sstring_aliases(const cwist_sstring *str, const char *p) {
    if (!p || !str->data) return false;
    uintptr_t lo = (uintptr_t)(str->base ? str->base : str->data);
    uintptr_t hi = (uintptr_t)str->data + str->size + 1;
    uintptr_t at = (uintptr_t)p;
    return at >= lo && at < hi;
}

/** @brief Run @p op on a private copy of @p data (see sstring_aliases()). */
static cwist_error_t sstring_with_copy(cwist_sstring *str, const char *data,
                                       cwist_error_t (*op)(cwist_sstring *, const char *)) {
    char *copy = cwist_strdup(data);
    if (!copy) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_RESIZE_TOO_LARGE;
        return err;
    }
    cwist_error_t err = op(str, copy);
    cwist_free(copy);
    return err;
}

/**
 * @brief Replace the string contents with a NUL-terminated C string.
 * @param str Target string object.
 * @param data Source string, or NULL to clear the value.
 * @return ERR_SSTRING_OKAY on success, or an error payload describing the failure.
 */
cwist_error_t cwist_sstring_assign(cwist_sstring *str, const char *data) {
    if (!str) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }
    if (sstring_aliases(str, data)) return sstring_with_copy(str, data, cwist_sstring_assign);

    size_t data_len = data ? strlen(data) : 0;

    if (str->is_fixed) {
        if (data_len > str->size) {
            cwist_error_t err = make_error(CWIST_ERR_JSON);
            err.error.err_json = cJSON_CreateObject();
            if (err.error.err_json) {
                cJSON_AddStringToObject(err.error.err_json, "err",
                                        "string's assigned size is smaller than given data");
                return err;
            }
            err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_CONSTANT;
            return err;
        }
        if (data_len > 0 && !str->data) {
            cwist_error_t err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_NULL_STRING;
            return err;
        }
        if (str->data) strcpy(str->data, data ? data : "");
    } else {
        char *new_data = cwist_sstring_reserve(str, data_len, 0);
        if (!new_data) {
            cwist_error_t err = make_error(CWIST_ERR_JSON);
            err.error.err_json = cJSON_CreateObject();
            if (err.error.err_json) {
                cJSON_AddStringToObject(err.error.err_json, "err",
                                        "cannot assign string: memory is full");
                return err;
            }
            err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_RESIZE_TOO_LARGE;
            return err;
        }
        str->data = new_data;
        str->borrows_buffer = false;
        str->size = data_len;
        if (data)
            strcpy(str->data, data);
        else
            str->data[0] = '\0';
    }

    cwist_error_t err = make_error(CWIST_ERR_INT8);
    err.error.err_i8 = ERR_SSTRING_OKAY;

    return err;
}

/**
 * @brief Append a NUL-terminated C string to the target string.
 * @param str Target string object.
 * @param data Source string to append.
 * @return ERR_SSTRING_OKAY on success, or an error payload describing the failure.
 */
cwist_error_t cwist_sstring_append(cwist_sstring *str, const char *data) {
    if (!str) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }
    if (sstring_aliases(str, data)) return sstring_with_copy(str, data, cwist_sstring_append);
    if (!data) {
        // Appending nothing is success
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_OKAY;
        return err;
    }

    size_t current_len = sstring_content_len(str);
    size_t append_len = strlen(data);
    if (current_len == SIZE_MAX || append_len > SIZE_MAX - current_len - 1) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_RESIZE_TOO_LARGE;
        return err;
    }
    size_t new_size = current_len + append_len;

    if (str->is_fixed) {
        if (new_size > str->size) {
            cwist_error_t err = make_error(CWIST_ERR_JSON);
            err.error.err_json = cJSON_CreateObject();
            if (err.error.err_json) {
                cJSON_AddStringToObject(err.error.err_json, "err",
                                        "Cannot append: would exceed fixed size");
                return err;
            }
            err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_CONSTANT;
            return err;
        }
        if (append_len > 0 && !str->data) {
            cwist_error_t err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_NULL_STRING;
            return err;
        }
    } else {
        char *new_data = cwist_sstring_reserve(str, new_size, current_len);
        if (!new_data) {
            cwist_error_t err = make_error(CWIST_ERR_JSON);
            err.error.err_json = cJSON_CreateObject();
            if (err.error.err_json)
                cJSON_AddStringToObject(err.error.err_json, "err", "Cannot append: memory full");
            return err;
        }
        str->data = new_data;
        str->borrows_buffer = false;
        str->size = new_size;
    }

    /* Copy at the payload end (not strcat) so embedded NUL bytes survive. */
    if (str->data) {
        memcpy(str->data + current_len, data, append_len);
        str->data[new_size] = '\0';
    }

    cwist_error_t err = make_error(CWIST_ERR_INT8);
    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

/**
 * @brief Append a string while escaping a small HTML-sensitive character set.
 * @param str Target string object.
 * @param data Source string to append in escaped form.
 * @return ERR_SSTRING_OKAY on success, or an error payload describing the failure.
 */
static cwist_error_t sstring_append_escaped_len(cwist_sstring *str, const char *data,
                                                size_t input_len) {
    if (!str) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }
    if (!data || input_len == 0) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_OKAY;
        return err;
    }
    if (sstring_aliases(str, data)) {
        char *copy = cwist_alloc(input_len + 1);
        if (!copy) {
            cwist_error_t err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_RESIZE_TOO_LARGE;
            return err;
        }
        memcpy(copy, data, input_len);
        copy[input_len] = '\0';
        cwist_error_t err = sstring_append_escaped_len(str, copy, input_len);
        cwist_free(copy);
        return err;
    }

    size_t current_len = sstring_content_len(str);
    if (current_len == SIZE_MAX || input_len > (SIZE_MAX - current_len - 1) / 6) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_RESIZE_TOO_LARGE;
        return err;
    }
    size_t new_size = current_len + (input_len * 6) + 1;

    if (str->is_fixed) {
        if (!str->data) {
            cwist_error_t err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_NULL_STRING;
            return err;
        }
        if (new_size > str->size) {
            cwist_error_t err = make_error(CWIST_ERR_JSON);
            err.error.err_json = cJSON_CreateObject();
            if (err.error.err_json) {
                cJSON_AddStringToObject(err.error.err_json, "err",
                                        "Cannot append: would exceed fixed size");
                return err;
            }
            err = make_error(CWIST_ERR_INT8);
            err.error.err_i8 = ERR_SSTRING_CONSTANT;
            return err;
        }
    } else {
        char *new_data = cwist_sstring_reserve(str, new_size, current_len);
        if (!new_data) {
            cwist_error_t err = make_error(CWIST_ERR_JSON);
            err.error.err_json = cJSON_CreateObject();
            if (err.error.err_json) {
                cJSON_AddStringToObject(err.error.err_json, "err", "Cannot append: memory full");
            }
            return err;
        }
        str->data = new_data;
        str->borrows_buffer = false;
        str->size = new_size;
    }

    char *ptr = str->data + current_len;
    for (size_t i = 0; i < input_len; i++) {
        switch (data[i]) {
            case '<':
                memcpy(ptr, "&lt;", 4);
                ptr += 4;
                break;
            case '>':
                memcpy(ptr, "&gt;", 4);
                ptr += 4;
                break;
            case '&':
                memcpy(ptr, "&amp;", 5);
                ptr += 5;
                break;
            case '"':
                memcpy(ptr, "&quot;", 6);
                ptr += 6;
                break;
            case '\'':
                memcpy(ptr, "&#39;", 5);
                ptr += 5;
                break;
            default: *ptr++ = data[i]; break;
        }
    }

    *ptr = '\0';
    if (!str->is_fixed) str->size = (size_t)(ptr - str->data);

    cwist_error_t err = make_error(CWIST_ERR_INT8);
    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

cwist_error_t cwist_sstring_append_escaped(cwist_sstring *str, const char *data) {
    return sstring_append_escaped_len(str, data, data ? strlen(data) : 0);
}

/**
 * @brief Append the contents of one CWIST string onto another.
 * @param str Destination string.
 * @param from Source CWIST string.
 * @return ERR_SSTRING_OKAY on success, or an error describing invalid input.
 */
cwist_error_t cwist_sstring_append_sstring(cwist_sstring *str, const cwist_sstring *from) {
    if (!str) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }
    if (!from) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_OKAY;
        return err;
    }
    return cwist_sstring_append_len(str, from->data, sstring_content_len(from));
}

/**
 * @brief Append one CWIST string to another while escaping HTML-sensitive characters.
 * @param str Destination string.
 * @param from Source CWIST string.
 * @return ERR_SSTRING_OKAY on success, or an error describing invalid input.
 */
cwist_error_t cwist_sstring_append_sstring_escaped(cwist_sstring *str, const cwist_sstring *from) {
    if (!str) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }
    if (!from) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_OKAY;
        return err;
    }
    return sstring_append_escaped_len(str, from->data, sstring_content_len(from));
}

/**
 * @brief Copy a suffix of the string into a caller-provided buffer.
 * @param str Source string object.
 * @param substr Destination C buffer.
 * @param location Starting offset inside the source string.
 * @return ERR_SSTRING_OKAY on success, or an error describing invalid bounds/input.
 */
cwist_error_t cwist_sstring_seek(cwist_sstring *str, char *substr, int location) {
    cwist_error_t err = make_error(CWIST_ERR_INT8);
    if (!str || !str->data || !substr) {
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }

    size_t len = sstring_cstr_len(str);
    if (location < 0 || (size_t)location >= len) {
        err.error.err_i8 = ERR_SSTRING_OUTOFBOUND;
        return err;
    }

    size_t suffix_len = len - (size_t)location;
    memcpy(substr, str->data + location, suffix_len);
    substr[suffix_len] = '\0';

    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

/**
 * @brief Copy the entire string into a caller-provided destination buffer.
 * @param origin Source string object.
 * @param destination Destination C buffer.
 * @return ERR_SSTRING_OKAY on success, or an error describing invalid input.
 */
cwist_error_t cwist_sstring_copy(cwist_sstring *origin, char *destination) {

    cwist_error_t err = make_error(CWIST_ERR_INT8);
    if (!origin || !origin->data || !destination) {
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }

    size_t len = sstring_cstr_len(origin);
    memcpy(destination, origin->data, len);
    destination[len] = '\0';

    err.error.err_i8 = ERR_SSTRING_OKAY;
    return err;
}

/**
 * @brief Copy one CWIST string into another.
 * @param origin Destination string object.
 * @param from Source string object, or NULL to clear the destination.
 * @return ERR_SSTRING_OKAY on success, or an error describing invalid input.
 */
cwist_error_t cwist_sstring_copy_sstring(cwist_sstring *origin, const cwist_sstring *from) {
    if (!origin) {
        cwist_error_t err = make_error(CWIST_ERR_INT8);
        err.error.err_i8 = ERR_SSTRING_NULL_STRING;
        return err;
    }
    if (!from) {
        return cwist_sstring_assign(origin, NULL);
    }
    return cwist_sstring_assign_len(origin, from->data, sstring_content_len(from));
}

/**
 * @brief Allocate and initialize a new heap-owned CWIST string object.
 * @return Newly allocated string object, or NULL on allocation failure.
 */
cwist_sstring *cwist_sstring_create(void) {
    cwist_sstring *str = (cwist_sstring *)cwist_alloc(sizeof(cwist_sstring));
    if (!str) return NULL;

    memset(str, 0, sizeof(cwist_sstring));
    str->is_fixed = false;
    str->owns_storage = true;
    str->size = 0;
    str->data = NULL; // Initially empty
    str->get_size = cwist_sstring_get_size;
    str->compare = cwist_sstring_compare_sstring;
    str->copy = cwist_sstring_copy_sstring;
    str->append = cwist_sstring_append_sstring;

    return str;
}

/**
 * @brief Destroy a heap-owned CWIST string and its backing buffer.
 * @param str String object to destroy.
 */
void cwist_sstring_destroy(cwist_sstring *str) {
    if (!str) return;

    if (str->data) {
        if (!str->borrows_buffer) {
            cwist_free(str->base ? str->base : str->data);
        }
        str->data = NULL;
    }
    str->base = NULL;
    str->size = 0;
    str->capacity = 0;

    if (str->owns_storage) {
        cwist_free(str);
    } else {
        str->get_size = NULL;
        str->compare = NULL;
        str->copy = NULL;
        str->append = NULL;
    }
}

/**
 * @brief Compare a CWIST string against a raw C string using strcmp semantics.
 * @param str Left-hand CWIST string.
 * @param compare_to Right-hand raw C string.
 * @return Negative, zero, or positive depending on lexical ordering.
 */
int cwist_sstring_compare(cwist_sstring *str, const char *compare_to) {
    const char *right = compare_to ? compare_to : "";
    return sstring_compare_bounded(sstring_as_text(str), sstring_content_len(str), right,
                                   strlen(right));
}

/**
 * @brief Create a heap-owned substring spanning the requested range.
 * @param str Source string object.
 * @param start Zero-based starting index.
 * @param length Requested substring length; clamped to the end of the string.
 * @return Newly allocated substring (empty when @p start equals the length),
 *         or NULL when an argument is negative, @p start is past the end, or
 *         OOM occurs.
 */
cwist_sstring *cwist_sstring_substr(cwist_sstring *str, int start, int length) {
    if (!str || !str->data || start < 0 || length < 0) return NULL;

    size_t current_len = sstring_content_len(str);
    /* start == length gives an empty string, so an empty tail is not
     * mistaken for an error (#1678). */
    if ((size_t)start > current_len) return NULL;

    size_t out_len = (size_t)length;
    if (out_len > current_len - (size_t)start) out_len = current_len - (size_t)start;

    cwist_sstring *sub = cwist_sstring_create();
    if (!sub) return NULL;
    cwist_error_t err = cwist_sstring_assign_len(sub, str->data + start, out_len);
    if (!cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        cwist_sstring_destroy(sub);
        return NULL;
    }
    cwist_error_dispose(&err);
    return sub;
}
