/**
 * @file test_bdr_cache.c
 * @brief Unit tests for the Big Dumb Reply cache accessors: put_fixed, get,
 *        get_pinned, unpin, set_limits (issue #391), and the memory bounds
 *        for unique paths (#1549). The cache is standalone; no server is
 *        needed.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/big_dumb_reply.h>
#include <cwist/core/siphash/siphash.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void test_hash_key_is_not_static(void) {
    static const uint8_t published_key[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                              0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
    cwist_bdr_t *bdr = cwist_bdr_create();
    assert(bdr != NULL);
    const char body[] = "response";
    cwist_bdr_put_fixed(bdr, "GET", "/chosen-collision", body, sizeof(body));
    uint64_t old_hash =
        siphash24("/chosen-collision", strlen("/chosen-collision"), published_key) ^ 'G';
    bool found = false;
    for (size_t i = 0; i < bdr->bucket_count; i++) {
        bdr_entry_t *entry = atomic_load(&bdr->buckets[i]);
        if (entry) {
            found = true;
            assert(entry->request_hash != old_hash);
        }
    }
    assert(found);
    cwist_bdr_destroy(bdr);
}

static void test_put_fixed_and_get(void) {
    printf("test_bdr_put_fixed + cwist_bdr_get...\n");

    cwist_bdr_t *bdr = cwist_bdr_create();
    assert(bdr != NULL);

    const char body[] = "HTTP/1.1 200 OK\r\n\r\nhello";
    cwist_bdr_put_fixed(bdr, "GET", "/ping", body, sizeof(body));

    size_t len = 0;
    const void *blob = cwist_bdr_get(bdr, "GET", "/ping", &len);
    assert(blob != NULL);
    assert(len == sizeof(body));
    assert(memcmp(blob, body, len) == 0);

    /* Miss on unregistered path must return NULL. */
    blob = cwist_bdr_get(bdr, "GET", "/missing", &len);
    assert(blob == NULL);

    cwist_bdr_destroy(bdr);
    printf("  OK\n");
}

static void test_get_method_key(void) {
    printf("test_bdr_get method-keyed...\n");

    cwist_bdr_t *bdr = cwist_bdr_create();
    assert(bdr != NULL);

    const char get_body[] = "GET response";
    cwist_bdr_put_fixed(bdr, "GET", "/resource", get_body, sizeof(get_body));

    size_t len = 0;
    /* Same path, different method -- must not match the GET entry. */
    const void *blob = cwist_bdr_get(bdr, "POST", "/resource", &len);
    assert(blob == NULL);

    blob = cwist_bdr_get(bdr, "GET", "/resource", &len);
    assert(blob != NULL);

    cwist_bdr_destroy(bdr);
    printf("  OK\n");
}

static void test_get_pinned_and_unpin(void) {
    printf("test_bdr_get_pinned + cwist_bdr_unpin...\n");

    cwist_bdr_t *bdr = cwist_bdr_create();
    assert(bdr != NULL);

    const char body[] = "pinned response";
    cwist_bdr_put_fixed(bdr, "GET", "/pinned", body, sizeof(body));

    size_t len = 0;
    bdr_blob_t *pin = NULL;
    const void *blob = cwist_bdr_get_pinned(bdr, "GET", "/pinned", &len, &pin);
    assert(blob != NULL);
    assert(len == sizeof(body));
    assert(memcmp(blob, body, len) == 0);
    assert(pin != NULL);

    cwist_bdr_unpin(pin);
    cwist_bdr_unpin(NULL);

    /* Pinned lookup of a missing entry yields neither blob nor pin. */
    bdr_blob_t *pin2 = NULL;
    blob = cwist_bdr_get_pinned(bdr, "GET", "/absent", &len, &pin2);
    assert(blob == NULL);
    assert(pin2 == NULL);

    cwist_bdr_destroy(bdr);
    printf("  OK\n");
}

static void test_set_limits(void) {
    printf("test_bdr_set_limits...\n");

    cwist_bdr_t *bdr = cwist_bdr_create();
    assert(bdr != NULL);

    /* An entry larger than max_bytes is refused or immediately evicted;
     * either is acceptable, so only assert the cache survives. */
    cwist_bdr_set_limits(bdr, 4, 0, 0);

    const char big[] = "this response is definitely larger than four bytes";
    cwist_bdr_put_fixed(bdr, "GET", "/big", big, sizeof(big));

    size_t len = 0;
    const void *blob = cwist_bdr_get(bdr, "GET", "/big", &len);
    (void)blob;
    (void)len;

    cwist_bdr_set_limits(bdr, 0, 0, 0);

    cwist_bdr_destroy(bdr);
    printf("  OK\n");
}

static bool refresh_noop(void *arg, void **data, size_t *len, void (**free_fn)(void *)) {
    (void)arg;
    (void)data;
    (void)len;
    (void)free_fn;
    return false;
}

static void test_oversized_blob_is_rejected(void) {
    cwist_bdr_t *bdr = cwist_bdr_create();
    assert(bdr != NULL);
    const char body = 'x';
    cwist_bdr_put_fixed(bdr, "GET", "/overflow", &body, SIZE_MAX);
    cwist_bdr_put(bdr, "GET", "/overflow", &body, SIZE_MAX);
    cwist_bdr_put_revalidatable(bdr, "GET", "/overflow", &body, SIZE_MAX, refresh_noop, NULL);
    size_t len = 0;
    assert(cwist_bdr_get(bdr, "GET", "/overflow", &len) == NULL);
    cwist_bdr_destroy(bdr);
}

static void test_hash_collision_still_checks_full_key(void) {
    cwist_bdr_t *bdr = cwist_bdr_create();
    assert(bdr != NULL);
    const char expected[] = "expected response";
    const char wrong[] = "wrong response";
    cwist_bdr_put_fixed(bdr, "GET", "/expected", expected, sizeof(expected));
    bdr_entry_t *expected_entry = NULL;
    for (size_t i = 0; i < bdr->bucket_count; i++) {
        expected_entry = atomic_load(&bdr->buckets[i]);
        if (expected_entry) break;
    }
    assert(expected_entry != NULL);
    cwist_bdr_put_fixed(bdr, "GET", "/wrong", wrong, sizeof(wrong));
    bdr_entry_t *wrong_entry = NULL;
    for (size_t i = 0; i < bdr->bucket_count; i++) {
        bdr_entry_t *entry = atomic_load(&bdr->buckets[i]);
        if (entry && entry != expected_entry) {
            wrong_entry = entry;
            break;
        }
    }
    assert(wrong_entry != NULL);
    for (size_t i = 0; i < bdr->bucket_count; i++) atomic_store(&bdr->buckets[i], NULL);
    wrong_entry->request_hash = expected_entry->request_hash;
    atomic_store(&wrong_entry->next, expected_entry);
    atomic_store(&bdr->buckets[expected_entry->request_hash % bdr->bucket_count], wrong_entry);

    size_t len = 0;
    const void *blob = cwist_bdr_get(bdr, "GET", "/expected", &len);
    assert(blob != NULL && len == sizeof(expected));
    assert(memcmp(blob, expected, len) == 0);
    assert(cwist_bdr_get(bdr, "GET", "/wrong", &len) == NULL);
    cwist_bdr_destroy(bdr);
}

/* Live entries linked in the table. */
static size_t count_entries(cwist_bdr_t *bdr) {
    size_t n = 0;
    for (size_t i = 0; i < bdr->bucket_count; i++) {
        for (bdr_entry_t *e = atomic_load(&bdr->buckets[i]); e; e = atomic_load(&e->next)) n++;
    }
    return n;
}

static void unique_path(char *buf, size_t pad, unsigned i) {
    buf[0] = '/';
    memset(buf + 1, 'p', pad);
    snprintf(buf + 1 + pad, 32, "/%u", i);
}

/* #1549: every path seen once used to keep an entry (header + key) until
 * destroy, whatever the byte budget. */
static void test_unique_paths_stay_within_budget(void) {
    printf("test_bdr unique paths stay within the byte budget...\n");
    cwist_bdr_t *bdr = cwist_bdr_create();
    assert(bdr != NULL);
    const size_t budget = 64 * 1024;
    cwist_bdr_set_limits(bdr, budget, 0, 0);
    static const char body[] = "HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\nx";
    char path[1100];
    for (unsigned i = 0; i < 20000; i++) {
        unique_path(path, 1000, i);
        cwist_bdr_put(bdr, "GET", path, body, sizeof(body) - 1);
    }
    size_t bytes = atomic_load(&bdr->current_bytes);
    size_t live = count_entries(bdr);
    printf("  current_bytes=%zu live=%zu\n", bytes, live);
    /* Between janitor ticks (every 64 learns) the cache may overshoot by
     * the entries learned since the last one. */
    assert(bytes <= budget + 64 * 1200);
    assert(live <= (budget + 64 * 1200) / 1000);
    assert(bdr->retired_entries == NULL);
    cwist_bdr_destroy(bdr);
    printf("  OK\n");
}

/* #1549: blob-less candidates are capped even when the byte budget is large. */
static void test_candidates_are_capped(void) {
    printf("test_bdr candidate entries are capped...\n");
    cwist_bdr_t *bdr = cwist_bdr_create();
    assert(bdr != NULL);
    static const char body[] = "x";
    char path[64];
    for (unsigned i = 0; i < 40000; i++) {
        unique_path(path, 4, i);
        cwist_bdr_put(bdr, "GET", path, body, 1);
    }
    size_t live = count_entries(bdr);
    printf("  live=%zu\n", live);
    assert(live <= 4096 + 64);
    cwist_bdr_destroy(bdr);
    printf("  OK\n");
}

/* A stable entry that keeps serving hits survives a flood of unique paths,
 * and one that is evicted is learned again normally. */
static void test_hot_entry_survives_flood(void) {
    printf("test_bdr hot entry survives a unique-path flood...\n");
    cwist_bdr_t *bdr = cwist_bdr_create();
    assert(bdr != NULL);
    cwist_bdr_set_limits(bdr, 16 * 1024, 0, 0);
    static const char hot[] = "hot reply";
    static const char cold[] = "cold reply";
    cwist_bdr_put_fixed(bdr, "GET", "/hot", hot, sizeof(hot));
    cwist_bdr_put_fixed(bdr, "GET", "/cold", cold, sizeof(cold));
    char path[300];
    size_t len = 0;
    for (unsigned i = 0; i < 20000; i++) {
        unique_path(path, 200, i);
        cwist_bdr_put(bdr, "GET", path, "y", 1);
        const void *b = cwist_bdr_get(bdr, "GET", "/hot", &len);
        assert(b != NULL && len == sizeof(hot) && memcmp(b, hot, len) == 0);
    }
    assert(cwist_bdr_get(bdr, "GET", "/cold", &len) == NULL);
    cwist_bdr_put_fixed(bdr, "GET", "/cold", cold, sizeof(cold));
    const void *b = cwist_bdr_get(bdr, "GET", "/cold", &len);
    assert(b != NULL && len == sizeof(cold) && memcmp(b, cold, len) == 0);
    cwist_bdr_destroy(bdr);
    printf("  OK\n");
}

/* A per-connection cursor that remembers an entry which was evicted and
 * freed meanwhile must not dereference it (ASan catches a use-after-free). */
static void test_cursor_survives_eviction(void) {
    printf("test_bdr cursor after its entry is evicted...\n");
    cwist_bdr_t *bdr = cwist_bdr_create();
    assert(bdr != NULL);
    cwist_bdr_set_limits(bdr, 8 * 1024, 0, 0);
    static const char body[] = "cursor reply";
    cwist_bdr_put_fixed(bdr, "GET", "/c", body, sizeof(body));
    cwist_bdr_cursor_t cursor;
    memset(&cursor, 0, sizeof(cursor));
    bdr_blob_t *pin = NULL;
    size_t len = 0;
    const void *b = cwist_bdr_get_pinned_cursor(bdr, "GET", "/c", 2, &len, &pin, &cursor);
    assert(b != NULL && len == sizeof(body));
    cwist_bdr_unpin(pin);
    assert(cursor.entry != NULL);

    /* Evict /c and let many janitor ticks reclaim it. */
    char path[300];
    for (unsigned i = 0; i < 5000; i++) {
        unique_path(path, 200, i);
        cwist_bdr_put(bdr, "GET", path, "y", 1);
    }
    pin = NULL;
    b = cwist_bdr_get_pinned_cursor(bdr, "GET", "/c", 2, &len, &pin, &cursor);
    assert(b == NULL);
    cwist_bdr_put_fixed(bdr, "GET", "/c", body, sizeof(body));
    pin = NULL;
    b = cwist_bdr_get_pinned_cursor(bdr, "GET", "/c", 2, &len, &pin, &cursor);
    assert(b != NULL && len == sizeof(body) && memcmp(b, body, len) == 0);
    cwist_bdr_unpin(pin);
    cwist_bdr_destroy(bdr);
    printf("  OK\n");
}

int main(void) {
    test_oversized_blob_is_rejected();
    test_hash_key_is_not_static();
    test_put_fixed_and_get();
    test_get_method_key();
    test_get_pinned_and_unpin();
    test_set_limits();
    test_hash_collision_still_checks_full_key();
    test_unique_paths_stay_within_budget();
    test_candidates_are_capped();
    test_hot_entry_survives_flood();
    test_cursor_survives_eviction();
    printf("All test_bdr_cache tests passed.\n");
    return 0;
}
