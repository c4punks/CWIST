#define _POSIX_C_SOURCE 200809L
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include <stdatomic.h>
#include <stdint.h>
#include <cwist/core/db/nuke_db.h>
#include <cwist/core/macros.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/sys/sys_info.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <errno.h>

/**
 * @file nuke_db.c
 * @brief In-memory SQLite mirroring layer that can fall back to disk under memory pressure.
 */

static cwist_nuke_db_t g_nuke = {0};
static pthread_t g_sync_thread = 0;
static bool g_sync_thread_valid = false;
static pthread_mutex_t g_lifecycle_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_nuke_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_sync_wait_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_sync_wait_cond;
static bool g_sync_wait_cond_ready = false;
static bool g_sync_requested = false;
static bool g_sync_stop = false;
static bool g_sync_thread_started = false;
static bool g_auto_sync = false;
static int g_sync_interval_ms = 0;
static _Atomic bool g_running = false; /* read by hooks/sync thread, written by init/close */
static _Atomic bool g_is_disk_mode = false; /* mirrors g_nuke.is_disk_mode for lock-free reads */
static _Atomic pid_t g_owner_pid = 0;
static pthread_once_t g_atexit_once = PTHREAD_ONCE_INIT;
static pthread_once_t g_atfork_once = PTHREAD_ONCE_INIT;

/* Retained in forked children solely so LeakSanitizer does not report inherited
 * parent allocations as leaked when a child exits without closing parent handles.
 * volatile + used prevent dead-store elimination under -O2/-Ofast and LTO. */
#if defined(__GNUC__) || defined(__clang__)
#define CWIST_NUKE_LSAN_ROOT __attribute__((used))
#else
#define CWIST_NUKE_LSAN_ROOT
#endif
static CWIST_NUKE_LSAN_ROOT sqlite3 *volatile g_fork_detached_disk_db = NULL;
static CWIST_NUKE_LSAN_ROOT sqlite3 *volatile g_fork_detached_mem_db = NULL;
static CWIST_NUKE_LSAN_ROOT char *volatile g_fork_detached_disk_path = NULL;

static void nuke_register_atexit(void) {
    atexit(cwist_nuke_close);
}

static void nuke_atfork_prepare(void) {
    /* Acquire locks in canonical order: lifecycle -> nuke -> sync_wait. */
    pthread_mutex_lock(&g_lifecycle_lock);
    pthread_mutex_lock(&g_nuke_lock);
    pthread_mutex_lock(&g_sync_wait_lock);
}

static void nuke_atfork_parent(void) {
    pthread_mutex_unlock(&g_sync_wait_lock);
    pthread_mutex_unlock(&g_nuke_lock);
    pthread_mutex_unlock(&g_lifecycle_lock);
}

static void nuke_atfork_child(void) {
    /* Forked children do not inherit the parent's background sync thread and must
     * never touch or close parent SQLite handles (closing inherited fds releases
     * POSIX fcntl locks and corrupts WAL/SHM state). Detach all state cleanly. */
    g_sync_thread = 0;
    g_sync_thread_valid = false;
    g_sync_stop = false;
    g_sync_requested = false;
    g_sync_thread_started = false;
    g_sync_wait_cond_ready = false;
    g_auto_sync = false;
    g_sync_interval_ms = 0;
    atomic_store_explicit(&g_running, false, memory_order_release);
    atomic_store_explicit(&g_is_disk_mode, false, memory_order_release);
    atomic_store_explicit(&g_owner_pid, 0, memory_order_release);

    g_fork_detached_disk_db = g_nuke.disk_db;
    g_fork_detached_mem_db = g_nuke.mem_db;
    g_fork_detached_disk_path = g_nuke.disk_path;
    g_nuke.mem_db = NULL;
    g_nuke.disk_db = NULL;
    g_nuke.disk_path = NULL;
    g_nuke.auto_sync = false;
    g_nuke.sync_interval_ms = 0;
    g_nuke.is_disk_mode = false;
    g_nuke.load_successful = false;

    pthread_mutex_unlock(&g_sync_wait_lock);
    pthread_mutex_unlock(&g_nuke_lock);
    pthread_mutex_unlock(&g_lifecycle_lock);
}

static void nuke_register_atfork(void) {
    (void)pthread_atfork(nuke_atfork_prepare, nuke_atfork_parent, nuke_atfork_child);
}

static clockid_t nuke_cond_clock(void) {
#if defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || defined(__APPLE__)
    return CLOCK_REALTIME;
#else
    return CLOCK_MONOTONIC;
#endif
}

static bool nuke_cond_init(pthread_cond_t *cond) {
#if defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || defined(__APPLE__)
    return pthread_cond_init(cond, NULL) == 0;
#else
    pthread_condattr_t attr;
    if (pthread_condattr_init(&attr) != 0) return false;
    bool ok = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
              pthread_cond_init(cond, &attr) == 0;
    pthread_condattr_destroy(&attr);
    return ok;
#endif
}

static void nuke_deadline_after_ms(struct timespec *deadline, int timeout_ms) {
    clock_gettime(nuke_cond_clock(), deadline);
    deadline->tv_sec += timeout_ms / 1000;
    deadline->tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline->tv_nsec >= 1000000000L) {
        ++deadline->tv_sec;
        deadline->tv_nsec -= 1000000000L;
    }
}

/**
 * @brief Estimate the RAM budget needed to mirror a disk database into memory.
 * @param disk_path Path to the on-disk SQLite database.
 * @return Estimated required bytes including overhead.
 */
static uint64_t nuke_estimate_required_ram(const char *disk_path) {
    struct stat st;
    uint64_t db_size = 0;
    if (disk_path && stat(disk_path, &st) == 0 && st.st_size > 0) {
        db_size = (uint64_t)st.st_size;
    }
    // Need room for the DB plus SQLite cache/overhead. Double the DB and add base buffer.
    uint64_t required;
    if (db_size > (UINT64_MAX - CWIST_MIB(32)) / 2) {
        required = UINT64_MAX;
    } else {
        required = (db_size * 2) + CWIST_MIB(32);
    }
    if (required < CWIST_MIB(64)) {
        required = CWIST_MIB(64);
    }
    return required;
}

/**
 * @brief Detect whether the disk database already contains any tables.
 * @param db Open SQLite handle for the disk database.
 * @return true when sqlite_master reports at least one table.
 */
static bool nuke_disk_has_tables(sqlite3 *db) {
    if (!db) return true;
    sqlite3_stmt *stmt = NULL;
    bool has_tables = true;
    if (sqlite3_prepare_v2(db, "SELECT count(*) FROM sqlite_master WHERE type='table';", -1, &stmt,
                           NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            has_tables = sqlite3_column_int(stmt, 0) > 0;
        }
    }
    if (stmt) sqlite3_finalize(stmt);
    return has_tables;
}

static void nuke_harden_db(sqlite3 *db) {
    if (!db) return;
    (void)sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, NULL);
    (void)sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, NULL);
}

/**
 * @brief Run SQLite's integrity check pragma against a database handle.
 * @param db Open SQLite handle to verify.
 * @return true when the pragma reports "ok".
 */
static bool nuke_integrity_ok(sqlite3 *db) {
    if (!db) return false;
    sqlite3_stmt *stmt = NULL;
    bool healthy = false;
    if (sqlite3_prepare_v2(db, "PRAGMA integrity_check;", -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char *state = sqlite3_column_text(stmt, 0);
            healthy = (state && strcmp((const char *)state, "ok") == 0);
        }
    }
    if (stmt) sqlite3_finalize(stmt);
    return healthy;
}

// Helper: Backup source_db to dest_db
/**
 * @brief Copy the complete contents of one SQLite database into another.
 * @param dest Destination SQLite connection.
 * @param source Source SQLite connection.
 * @return 0 on success, or -1 when the backup API fails.
 */
static int nuke_backup(sqlite3 *dest, sqlite3 *source) {
    if (!dest || !source) return -1;
    sqlite3_mutex *first = sqlite3_db_mutex(dest);
    sqlite3_mutex *second = sqlite3_db_mutex(source);
    if ((uintptr_t)first > (uintptr_t)second) {
        sqlite3_mutex *swap = first;
        first = second;
        second = swap;
    }
    sqlite3_mutex_enter(first);
    sqlite3_mutex_enter(second);

    sqlite3_backup *backup = sqlite3_backup_init(dest, "main", source, "main");
    if (!backup) {
        fprintf(stderr, "[NukeDB] sqlite3_backup_init failed: %s\n", sqlite3_errmsg(dest));
        sqlite3_mutex_leave(second);
        sqlite3_mutex_leave(first);
        return -1;
    }

    int rc = sqlite3_backup_step(backup, -1); // Copy all pages
    if (rc != SQLITE_DONE) {
        fprintf(stderr, "[NukeDB] Backup step failed: %d (%s)\n", rc, sqlite3_errmsg(dest));
    }

    sqlite3_backup_finish(backup);
    sqlite3_mutex_leave(second);
    sqlite3_mutex_leave(first);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

/**
 * @brief Switch the live NUKE database into disk mode after a low-memory event.
 */
static int nuke_switch_to_disk(void) {
    if (atomic_load_explicit(&g_is_disk_mode, memory_order_acquire)) return 0;

    printf("[NukeDB] CRITICAL: Low RAM detected (%zu bytes). Releasing the memory mirror.\n",
           (size_t)cwist_get_available_ram());

    pthread_mutex_lock(&g_nuke_lock);
    if (g_nuke.is_disk_mode) {
        pthread_mutex_unlock(&g_nuke_lock);
        return 0;
    }
    g_nuke.is_disk_mode = true;
    atomic_store_explicit(&g_is_disk_mode, true, memory_order_release);
    if (g_nuke.mem_db) {
        sqlite3_close_v2(g_nuke.mem_db);
        g_nuke.mem_db = NULL;
    }
    pthread_mutex_unlock(&g_nuke_lock);
    return 0;
}

int cwist_nuke_force_disk_mode(void) {
    return nuke_switch_to_disk();
}

// Internal commit hook to trigger immediate sync
/**
 * @brief SQLite commit hook that wakes the sync thread for immediate persistence.
 * @param arg Unused hook context.
 * @return 0 so SQLite proceeds with the commit.
 */
static int nuke_commit_hook(void *arg) {
    CWIST_UNUSED(arg);
    if (atomic_load_explicit(&g_running, memory_order_acquire) &&
        atomic_load_explicit(&g_owner_pid, memory_order_acquire) == getpid() &&
        !atomic_load_explicit(&g_is_disk_mode, memory_order_acquire)) {
        pthread_mutex_lock(&g_sync_wait_lock);
        if (g_sync_thread_valid && !g_sync_stop && g_sync_wait_cond_ready) {
            g_sync_requested = true;
            pthread_cond_signal(&g_sync_wait_cond);
        }
        pthread_mutex_unlock(&g_sync_wait_lock);
    }
    return 0;
}

/**
 * @brief Refresh the in-memory mirror from disk or checkpoint WAL mode.
 * @return 0 on success, or -1 when syncing is impossible or fails.
 */
int cwist_nuke_sync(void) {
    pthread_mutex_lock(&g_nuke_lock);

    if (g_nuke.is_disk_mode) {
        if (g_nuke.disk_db) {
            sqlite3_wal_checkpoint_v2(g_nuke.disk_db, "main", SQLITE_CHECKPOINT_PASSIVE, NULL,
                                      NULL);
            pthread_mutex_unlock(&g_nuke_lock);
            return 0;
        }
        pthread_mutex_unlock(&g_nuke_lock);
        return -1;
    }

    // Safety: If initial load failed, don't overwrite disk with empty memory DB
    if (!g_nuke.load_successful) {
        pthread_mutex_unlock(&g_nuke_lock);
        return -1;
    }

    if (!g_nuke.mem_db || !g_nuke.disk_db) {
        pthread_mutex_unlock(&g_nuke_lock);
        return -1;
    }

    int rc = nuke_backup(g_nuke.mem_db, g_nuke.disk_db);
    pthread_mutex_unlock(&g_nuke_lock);
    return rc;
}

// Internal idempotent cleanup
/**
 * @brief Reset global NUKE state and close any open SQLite handles.
 */
static void nuke_cleanup_internal(void) {
    pthread_mutex_lock(&g_nuke_lock);

    // Close Memory DB
    if (g_nuke.mem_db) {
        sqlite3_close_v2(g_nuke.mem_db);
        g_nuke.mem_db = NULL;
    }

    // Close Disk DB
    if (g_nuke.disk_db) {
        sqlite3_commit_hook(g_nuke.disk_db, NULL, NULL);
        sqlite3_close_v2(g_nuke.disk_db);
        g_nuke.disk_db = NULL;
    }

    if (g_nuke.disk_path) {
        cwist_free(g_nuke.disk_path);
        g_nuke.disk_path = NULL;
    }

    g_nuke.auto_sync = false;
    g_nuke.sync_interval_ms = 0;
    g_nuke.is_disk_mode = false;
    atomic_store_explicit(&g_is_disk_mode, false, memory_order_release);
    g_nuke.load_successful = false;

    pthread_mutex_unlock(&g_nuke_lock);
}

/**
 * @brief Stop the sync thread, flush state, and tear down the global NUKE context.
 */
void cwist_nuke_close(void) {
    pthread_mutex_lock(&g_lifecycle_lock);
    if (!atomic_exchange_explicit(&g_running, false, memory_order_acq_rel)) {
        pthread_mutex_unlock(&g_lifecycle_lock);
        return;
    }

    // Wake up the sync thread if it's sleeping/waiting
    pthread_mutex_lock(&g_sync_wait_lock);
    bool has_thread = g_sync_thread_valid;
    pthread_t tid = g_sync_thread;
    g_sync_stop = true;
    g_sync_thread_valid = false;
    if (g_sync_wait_cond_ready) {
        pthread_cond_broadcast(&g_sync_wait_cond);
    }
    pthread_mutex_unlock(&g_sync_wait_lock);

    if (has_thread) {
        pthread_join(tid, NULL);
        g_sync_thread = 0;
    }

    pthread_mutex_lock(&g_nuke_lock);
    if (g_nuke.disk_db) {
        sqlite3_commit_hook(g_nuke.disk_db, NULL, NULL);
        sqlite3_wal_checkpoint_v2(g_nuke.disk_db, NULL, SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL);
    }
    pthread_mutex_unlock(&g_nuke_lock);
    nuke_cleanup_internal();
    atomic_store_explicit(&g_owner_pid, 0, memory_order_release);
    pthread_mutex_unlock(&g_lifecycle_lock);
}

/**
 * @brief Background sync thread that handles periodic checkpoints and commit-driven flushes.
 * @param arg Unused thread argument.
 * @return Always NULL for pthread compatibility.
 */
static void *sync_thread_func(void *arg) {
    CWIST_UNUSED(arg);

    pthread_mutex_lock(&g_sync_wait_lock);
    g_sync_thread_started = true;
    pthread_cond_broadcast(&g_sync_wait_cond);
    pthread_mutex_unlock(&g_sync_wait_lock);

    for (;;) {
        bool do_sync = false;
        bool timed_out = false;

        pthread_mutex_lock(&g_sync_wait_lock);
        while (!g_sync_stop && !g_sync_requested) {
            if (g_auto_sync && g_sync_interval_ms > 0) {
                struct timespec deadline;
                nuke_deadline_after_ms(&deadline, g_sync_interval_ms);
                int wrc = pthread_cond_timedwait(&g_sync_wait_cond, &g_sync_wait_lock, &deadline);
                if (wrc == ETIMEDOUT) {
                    timed_out = true;
                    break;
                }
            } else {
                pthread_cond_wait(&g_sync_wait_cond, &g_sync_wait_lock);
            }
        }
        if (g_sync_stop) {
            pthread_mutex_unlock(&g_sync_wait_lock);
            break;
        }
        if (g_sync_requested) {
            g_sync_requested = false;
            do_sync = true;
        }
        pthread_mutex_unlock(&g_sync_wait_lock);

        if (do_sync) {
            cwist_nuke_sync();
        } else if (timed_out && atomic_load_explicit(&g_running, memory_order_acquire)) {
            if (cwist_is_ram_critical(CWIST_MIB(128))) {
                nuke_switch_to_disk();
            } else {
                cwist_nuke_sync();
            }
        }
    }
    return NULL;
}

/**
 * @brief Initialize the global NUKE database mirror around one disk database.
 * @param disk_path Path to the on-disk SQLite database.
 * @param sync_interval_ms Background sync interval in milliseconds.
 * @return NUKE status code describing success, low-memory fallback, or failure.
 */
int cwist_nuke_init(const char *disk_path, int sync_interval_ms) {
    if (!disk_path) return CWIST_NUKE_ERR_GENERIC;

    pthread_once(&g_atfork_once, nuke_register_atfork);

    pthread_mutex_lock(&g_lifecycle_lock);
    if (atomic_load_explicit(&g_running, memory_order_acquire)) {
        pthread_mutex_unlock(&g_lifecycle_lock);
        return CWIST_NUKE_ERR_GENERIC; // Already running
    }

    uint64_t required_ram = nuke_estimate_required_ram(disk_path);
    uint64_t available_ram = cwist_get_available_ram();
    if (available_ram > 0 && available_ram < required_ram) {
        fprintf(stderr,
                "[NukeDB] Insufficient RAM for in-memory mode (have %zu bytes, need ~%zu bytes).\n",
                (size_t)available_ram, (size_t)required_ram);
        pthread_mutex_unlock(&g_lifecycle_lock);
        return CWIST_NUKE_ERR_LOW_MEMORY;
    }

    g_nuke.disk_path = cwist_strdup(disk_path);
    if (!g_nuke.disk_path) {
        pthread_mutex_unlock(&g_lifecycle_lock);
        return CWIST_NUKE_ERR_GENERIC;
    }
    g_nuke.sync_interval_ms = sync_interval_ms > 0 ? sync_interval_ms : 1000;
    g_nuke.auto_sync = (sync_interval_ms > 0);
    g_nuke.is_disk_mode = false;
    atomic_store_explicit(&g_is_disk_mode, false, memory_order_release);
    g_nuke.load_successful = false;

    // 1. Open Disk DB
    int rc = sqlite3_open(disk_path, &g_nuke.disk_db);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[NukeDB] Failed to open disk DB: %s\n", sqlite3_errmsg(g_nuke.disk_db));
        nuke_cleanup_internal();
        pthread_mutex_unlock(&g_lifecycle_lock);
        return CWIST_NUKE_ERR_GENERIC;
    }
    nuke_harden_db(g_nuke.disk_db);

    if (!nuke_integrity_ok(g_nuke.disk_db)) {
        fprintf(stderr, "[NukeDB] Integrity check failed for '%s'. Aborting in-memory mode.\n",
                disk_path);
        nuke_cleanup_internal();
        pthread_mutex_unlock(&g_lifecycle_lock);
        return CWIST_NUKE_ERR_GENERIC;
    }

    sqlite3_exec(g_nuke.disk_db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
    sqlite3_exec(g_nuke.disk_db, "PRAGMA synchronous=NORMAL;", NULL, NULL, NULL);

    // 2. Open Memory DB
    rc = sqlite3_open(":memory:", &g_nuke.mem_db);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[NukeDB] Failed to open memory DB: %s\n", sqlite3_errmsg(g_nuke.mem_db));
        nuke_cleanup_internal();
        pthread_mutex_unlock(&g_lifecycle_lock);
        return CWIST_NUKE_ERR_GENERIC;
    }
    nuke_harden_db(g_nuke.mem_db);

    // 3. Load Disk -> Memory
    pthread_mutex_lock(&g_nuke_lock);

    // Use sqlite3_backup as it is safer than raw deserialize for WAL/mode transitions
    int backup_rc = nuke_backup(g_nuke.mem_db, g_nuke.disk_db);
    if (backup_rc == 0) {
        g_nuke.load_successful = true;
    } else if (!nuke_disk_has_tables(g_nuke.disk_db)) {
        g_nuke.load_successful = true;
    } else {
        fprintf(stderr,
                "[NukeDB] Initial disk->memory load failed. Falling back to disk-only mode.\n");
        g_nuke.is_disk_mode = true;
        atomic_store_explicit(&g_is_disk_mode, true, memory_order_release);
        sqlite3_close_v2(g_nuke.mem_db);
        g_nuke.mem_db = NULL;
    }
    pthread_mutex_unlock(&g_nuke_lock);

    // 4. Prepare portable condvar wakeup (never hijack process-wide SIGINT/SIGTERM)
    pthread_mutex_lock(&g_sync_wait_lock);
    if (!g_sync_wait_cond_ready) {
        if (!nuke_cond_init(&g_sync_wait_cond)) {
            pthread_mutex_unlock(&g_sync_wait_lock);
            nuke_cleanup_internal();
            pthread_mutex_unlock(&g_lifecycle_lock);
            return CWIST_NUKE_ERR_GENERIC;
        }
        g_sync_wait_cond_ready = true;
    }
    g_sync_stop = false;
    g_sync_requested = false;
    g_auto_sync = g_nuke.auto_sync;
    g_sync_interval_ms = g_nuke.sync_interval_ms;
    pthread_mutex_unlock(&g_sync_wait_lock);

    // Register commit hook for immediate sync. Only needed while in-memory mode is active.
    if (g_nuke.mem_db && !atomic_load_explicit(&g_is_disk_mode, memory_order_acquire)) {
        sqlite3_commit_hook(g_nuke.disk_db, nuke_commit_hook, NULL);
    }

    atomic_store_explicit(&g_owner_pid, getpid(), memory_order_release);
    atomic_store_explicit(&g_running, true, memory_order_release);

    // 5. Start Sync Thread and wait until it has finished runtime startup so an
    // immediate fork() by the caller cannot inherit an in-flight thread-creation lock.
    pthread_mutex_lock(&g_sync_wait_lock);
    g_sync_thread_started = false;
    int create_rc = pthread_create(&g_sync_thread, NULL, sync_thread_func, NULL);
    if (create_rc == 0) {
        g_sync_thread_valid = true;
        while (!g_sync_thread_started) {
            pthread_cond_wait(&g_sync_wait_cond, &g_sync_wait_lock);
        }
    }
    pthread_mutex_unlock(&g_sync_wait_lock);
    if (create_rc != 0) {
        atomic_store_explicit(&g_running, false, memory_order_release);
        atomic_store_explicit(&g_owner_pid, 0, memory_order_release);
        nuke_cleanup_internal();
        pthread_mutex_unlock(&g_lifecycle_lock);
        return CWIST_NUKE_ERR_GENERIC;
    }

    // 6. Register atexit for ultimate safety
    pthread_once(&g_atexit_once, nuke_register_atexit);

    pthread_mutex_unlock(&g_lifecycle_lock);
    return CWIST_NUKE_OK;
}

/**
 * @brief Return the stable disk-backed SQLite handle for application operations.
 * @return The disk handle in normal and low-memory modes. May be NULL before init or after close.
 */
sqlite3 *cwist_nuke_get_db(void) {
    pthread_mutex_lock(&g_nuke_lock);
    sqlite3 *db = g_nuke.disk_db;
    pthread_mutex_unlock(&g_nuke_lock);
    return db;
}

/**
 * @brief Placeholder signal handler (no-op).
 * @param signum Signal number; unused.
 */
void cwist_nuke_signal_handler(int signum) {
    CWIST_UNUSED(signum);
}

/**
 * @brief Serialize the current NUKE database contents into a buffer.
 * @param out_size Receives the serialized byte count.
 * @return Heap buffer produced by sqlite3_serialize (caller frees with sqlite3_free),
 *         or NULL when out_size is NULL or no database is open. Thread-safe via g_nuke_lock.
 */
unsigned char *cwist_nuke_serialize(sqlite3_int64 *out_size) {
    if (!out_size) return NULL;
    *out_size = 0;

    pthread_mutex_lock(&g_nuke_lock);
    /* Writes go to the disk handle (cwist_nuke_get_db()); the memory mirror
     * is only as new as the last sync. Serialize the handle that has every
     * committed write. */
    sqlite3 *src = g_nuke.disk_db ? g_nuke.disk_db : g_nuke.mem_db;
    if (!src) {
        pthread_mutex_unlock(&g_nuke_lock);
        return NULL;
    }

    unsigned char *buf = sqlite3_serialize(src, "main", out_size, 0);
    pthread_mutex_unlock(&g_nuke_lock);
    return buf;
}

/**
 * @brief Replace the NUKE database contents with a serialized image.
 *
 * The image is loaded into a scratch in-memory connection and copied into
 * the database file (and then the in-memory mirror) with the backup API.
 * Deserializing straight into the file connection, as before, replaced its
 * "main" database with a memory image, so nothing reached the file again
 * (#990).
 *
 * @param data Serialized database buffer; ownership transfers to SQLite, which
 *             frees it (SQLITE_DESERIALIZE_FREEONCLOSE), on success and failure.
 * @param data_len Length of @p data in bytes.
 * @return 0 on success, or -1 on invalid arguments or failure.
 */
int cwist_nuke_deserialize(unsigned char *data, sqlite3_int64 data_len) {
    if (!data || data_len <= 0) {
        if (data) sqlite3_free(data);
        return -1;
    }

    sqlite3 *scratch = NULL;
    if (sqlite3_open(":memory:", &scratch) != SQLITE_OK) {
        sqlite3_close_v2(scratch);
        sqlite3_free(data);
        return -1;
    }
    /* Harden the scratch handle before exposing it to an untrusted image. */
    nuke_harden_db(scratch);
    /* An image serialized from a WAL-mode database (what cwist_nuke_serialize()
     * returns) has file format versions 2 in header bytes 18 and 19. An
     * in-memory database cannot use WAL, so reading such an image fails with
     * SQLITE_CANTOPEN. The image holds only checkpointed pages; mark it as a
     * rollback-journal image. */
    if (data_len >= 20 && data[18] == 2 && data[19] == 2) {
        data[18] = 1;
        data[19] = 1;
    }
    int rc = sqlite3_deserialize(scratch, "main", data, data_len, data_len,
                                 SQLITE_DESERIALIZE_FREEONCLOSE | SQLITE_DESERIALIZE_RESIZEABLE);
    if (rc != SQLITE_OK || !nuke_integrity_ok(scratch)) {
        sqlite3_close_v2(scratch);
        return -1;
    }

    pthread_mutex_lock(&g_nuke_lock);
    int result = -1;
    if (g_nuke.disk_db && nuke_backup(g_nuke.disk_db, scratch) == 0) {
        result = 0;
        if (g_nuke.mem_db && !g_nuke.is_disk_mode && nuke_backup(g_nuke.mem_db, g_nuke.disk_db) != 0)
            result = -1;
    }
    pthread_mutex_unlock(&g_nuke_lock);
    sqlite3_close_v2(scratch);
    return result;
}
