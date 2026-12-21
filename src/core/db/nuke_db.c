#define _POSIX_C_SOURCE 200809L
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#if defined(__APPLE__)
/* Keep kqueue/kevent visible: strict _POSIX_C_SOURCE hides them on macOS. */
#define _DARWIN_C_SOURCE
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
#include <signal.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/time.h>
#include <errno.h>
#include <fcntl.h>

#if defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__APPLE__)
#include <sys/event.h>
#endif

/**
 * @file nuke_db.c
 * @brief In-memory SQLite mirroring layer that can fall back to disk under memory pressure.
 */

#ifndef NSIG
#if defined(_NSIG)
#define NSIG _NSIG
#elif defined(SIGRTMAX)
#define NSIG (SIGRTMAX + 1)
#else
#define NSIG 32
#endif
#endif

static cwist_nuke_db_t g_nuke = {0};
static pthread_t g_sync_thread = 0;
static bool g_sync_thread_valid = false;
static pthread_mutex_t g_sync_thread_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic bool g_running = false; /* read by the sync thread, written by init/close */
static _Atomic bool g_is_disk_mode = false; /* mirrors g_nuke.is_disk_mode for lock-free reads */
static pthread_mutex_t g_nuke_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_lifecycle_lock = PTHREAD_MUTEX_INITIALIZER;
static sigset_t g_sigset;
static sigset_t g_saved_sigmask;
static bool g_sigmask_saved = false;
static pthread_t g_init_thread = 0;
static pthread_once_t g_atexit_once = PTHREAD_ONCE_INIT;

static void nuke_register_atexit(void) {
    atexit(cwist_nuke_close);
}

#if defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__APPLE__)
// @brief bsd compatible sigtimedwait
static inline int bsd_sigtimedwait(const sigset_t *set, siginfo_t *info,
                                   const struct timespec *timeout) {
    int kq = kqueue();
    if (kq < 0) {
        return -1;
    }

    struct kevent changes[NSIG];
    int nchanges = 0;

    for (int sig = 1; sig < NSIG; sig++) {
        if (sigismember(set, sig)) {
            EV_SET(&changes[nchanges], sig, EVFILT_SIGNAL, EV_ADD | EV_ENABLE | EV_ONESHOT, 0, 0,
                   NULL);
            nchanges++;
        }
    }

    if (nchanges == 0) {
        close(kq);
        errno = EINVAL;
        return -1;
    }

    struct kevent event;
    int ret = kevent(kq, changes, nchanges, &event, 1, timeout);

    int saved_errno = errno;
    close(kq);

    if (ret < 0) {
        errno = saved_errno;
        return -1;
    }

    if (ret == 0) {
        errno = EAGAIN;
        return -1;
    }

    int sig = (int)event.ident;

    if (info != NULL) {
        memset(info, 0, sizeof(siginfo_t));
        info->si_signo = sig;
    }

    return sig;
}
#endif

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
        sqlite3_close(g_nuke.mem_db);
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
    if (g_running && !atomic_load_explicit(&g_is_disk_mode, memory_order_acquire)) {
        pthread_mutex_lock(&g_sync_thread_lock);
        if (g_sync_thread_valid) {
            // Send signal to wake up sync thread
            pthread_kill(g_sync_thread, SIGUSR2);
        }
        pthread_mutex_unlock(&g_sync_thread_lock);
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
        sqlite3_close(g_nuke.mem_db);
        g_nuke.mem_db = NULL;
    }

    // Close Disk DB
    if (g_nuke.disk_db) {
        sqlite3_close(g_nuke.disk_db);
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
    if (!atomic_exchange(&g_running, false)) {
        pthread_mutex_unlock(&g_lifecycle_lock);
        return;
    }

    // Wake up the sync thread if it's sleeping/waiting
    pthread_mutex_lock(&g_sync_thread_lock);
    bool has_thread = g_sync_thread_valid;
    pthread_t tid = g_sync_thread;
    if (has_thread) {
        pthread_kill(tid, SIGUSR1);
        g_sync_thread_valid = false;
    }
    pthread_mutex_unlock(&g_sync_thread_lock);

    if (has_thread) {
        pthread_join(tid, NULL);
        g_sync_thread = 0;
    }

    pthread_mutex_lock(&g_nuke_lock);
    if (g_nuke.disk_db) {
        sqlite3_wal_checkpoint_v2(g_nuke.disk_db, NULL, SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL);
    }
    pthread_mutex_unlock(&g_nuke_lock);
    nuke_cleanup_internal();

    if (g_sigmask_saved) {
        if (pthread_equal(pthread_self(), g_init_thread)) {
            pthread_sigmask(SIG_SETMASK, &g_saved_sigmask, NULL);
        }
        g_sigmask_saved = false;
    }
    pthread_mutex_unlock(&g_lifecycle_lock);
}

/**
 * @brief Background sync thread that handles periodic checkpoints and signal-driven flushes.
 * @param arg Unused thread argument.
 * @return Always NULL for pthread compatibility.
 */
static void *sync_thread_func(void *arg) {
    CWIST_UNUSED(arg);
    struct timespec timeout;
    int signum;

    while (g_running) {
        timeout.tv_sec = g_nuke.sync_interval_ms / 1000;
        timeout.tv_nsec = (g_nuke.sync_interval_ms % 1000) * 1000000;

        // Wait for signals (INT, TERM, USR1, USR2) or Timeout
#if defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__APPLE__)
#define sigtimedwait bsd_sigtimedwait
#endif

        signum = sigtimedwait(&g_sigset, NULL, &timeout);

        if (signum > 0) {
            if (signum == SIGUSR1) {
                // Requested to stop via cwist_nuke_close
                break;
            }

            if (signum == SIGUSR2) {
                // Immediate sync requested via commit hook
                cwist_nuke_sync();
                continue;
            }

            // Handle termination signals (SIGINT, SIGTERM).
            // Sync state without closing live handles while other threads may still use them.
            printf("\n[NukeDB] Intercepted Signal %d. Saving data...\n", signum);

            cwist_nuke_sync();
            g_running = false;

            // Unblock the signal first
            sigset_t s;
            sigemptyset(&s);
            sigaddset(&s, signum);
            pthread_sigmask(SIG_UNBLOCK, &s, NULL);

            // Restore default handler and re-raise
            signal(signum, SIG_DFL);
            raise(signum);
            return NULL;
        } else { // Timeout (EAGAIN) or Interruption
            if (errno == EAGAIN && g_running && g_nuke.auto_sync) {
                if (cwist_is_ram_critical(CWIST_MIB(128))) {
                    nuke_switch_to_disk();
                } else {
                    cwist_nuke_sync();
                }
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

    pthread_mutex_lock(&g_lifecycle_lock);
    if (atomic_load(&g_running)) {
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
        sqlite3_close(g_nuke.mem_db);
        g_nuke.mem_db = NULL;
    }
    pthread_mutex_unlock(&g_nuke_lock);

    // Register commit hook for immediate sync. Only needed while in-memory mode is active.
    if (g_nuke.mem_db && !atomic_load_explicit(&g_is_disk_mode, memory_order_acquire)) {
        sqlite3_commit_hook(g_nuke.disk_db, nuke_commit_hook, NULL);
    }

    atomic_store(&g_running, true);

    // 4. Setup Signal Interception
    sigemptyset(&g_sigset);
    sigaddset(&g_sigset, SIGINT);
    sigaddset(&g_sigset, SIGTERM);
    sigaddset(&g_sigset, SIGUSR1);
    sigaddset(&g_sigset, SIGUSR2);

    sigset_t saved;
    sigemptyset(&saved);
    if (pthread_sigmask(SIG_BLOCK, &g_sigset, &saved) == 0) {
        g_saved_sigmask = saved;
        g_init_thread = pthread_self();
        g_sigmask_saved = true;
    } else {
        g_sigmask_saved = false;
    }

    // 5. Start Sync/Signal Thread
    pthread_mutex_lock(&g_sync_thread_lock);
    int create_rc = pthread_create(&g_sync_thread, NULL, sync_thread_func, NULL);
    if (create_rc == 0) {
        g_sync_thread_valid = true;
    }
    pthread_mutex_unlock(&g_sync_thread_lock);
    if (create_rc != 0) {
        atomic_store(&g_running, false);
        if (g_sigmask_saved) {
            pthread_sigmask(SIG_SETMASK, &g_saved_sigmask, NULL);
            g_sigmask_saved = false;
        }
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
    return g_nuke.disk_db;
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
        sqlite3_close(scratch);
        sqlite3_free(data);
        return -1;
    }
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
    if (rc != SQLITE_OK) {
        sqlite3_close(scratch);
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
    sqlite3_close(scratch);
    return result;
}
