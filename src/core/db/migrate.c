#include <cwist/core/db/migrate.h>
#include <cwist/core/mem/alloc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * @file migrate.c
 * @brief Schema migration helpers for applying and rolling back ordered SQL revisions.
 */

/**
 * @brief Create the migration history table when the target database lacks it.
 * @param db SQLite connection to prepare for migration tracking.
 * @return CWIST_MIGRATE_OK on success, or a migration SQL error code on failure.
 */
static int migrate_ensure_table(sqlite3 *db) {
    const char *sql = "CREATE TABLE IF NOT EXISTS _cwist_migrations ("
                      "  version   INTEGER PRIMARY KEY,"
                      "  name      TEXT    NOT NULL,"
                      "  applied_at TEXT   NOT NULL DEFAULT (datetime('now','utc'))"
                      ");";
    char *errmsg = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[migrate] ensure table: %s\n", errmsg ? errmsg : "?");
        sqlite3_free(errmsg);
        return CWIST_MIGRATE_ERR_SQL;
    }
    return CWIST_MIGRATE_OK;
}

/**
 * @brief Check whether a version is recorded in the migration history.
 * @param db SQLite connection to inspect.
 * @param version Migration version to look up.
 * @param found Receives 1 when the version was applied, 0 otherwise.
 * @return CWIST_MIGRATE_OK, or CWIST_MIGRATE_ERR_SQL when the lookup fails.
 */
static int migrate_is_applied(sqlite3 *db, int version, int *found) {
    sqlite3_stmt *chk = NULL;
    *found = 0;
    int rc = sqlite3_prepare_v2(db, "SELECT 1 FROM _cwist_migrations WHERE version = ?;", -1, &chk,
                                NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int(chk, 1, version);
    if (rc == SQLITE_OK) {
        rc = sqlite3_step(chk);
        if (rc == SQLITE_ROW) {
            *found = 1;
            rc = SQLITE_OK;
        } else if (rc == SQLITE_DONE) {
            rc = SQLITE_OK;
        }
    }
    sqlite3_finalize(chk);
    return rc == SQLITE_OK ? CWIST_MIGRATE_OK : CWIST_MIGRATE_ERR_SQL;
}

/**
 * @brief Execute a migration and its history update inside one immediate transaction.
 * @param db SQLite connection to mutate.
 * @param sql SQL text for the up/down migration step.
 * @param version Migration version being applied.
 * @param name Migration name recorded for up migrations.
 * @param up Non-zero inserts history; zero deletes it.
 * @param direction Human-readable direction label used in logs.
 * @return CWIST_MIGRATE_OK on success, or a migration SQL error code on failure.
 */
static int migrate_exec_sql(sqlite3 *db, const char *sql, int version, const char *name, int up,
                            const char *direction) {
    char *errmsg = NULL;
    int rc = sqlite3_exec(db, "BEGIN IMMEDIATE;", NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[migrate] BEGIN IMMEDIATE failed (v%d %s): %s\n", version, direction,
                errmsg ? errmsg : "?");
        sqlite3_free(errmsg);
        return CWIST_MIGRATE_ERR_SQL;
    }

    int found = 0;
    if (migrate_is_applied(db, version, &found) != CWIST_MIGRATE_OK) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return CWIST_MIGRATE_ERR_SQL;
    }
    if ((up && found) || (!up && !found)) {
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return CWIST_MIGRATE_OK;
    }

    rc = sqlite3_exec(db, sql, NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[migrate] SQL failed (v%d %s): %s\n", version, direction,
                errmsg ? errmsg : "?");
        sqlite3_free(errmsg);
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return CWIST_MIGRATE_ERR_SQL;
    }

    const char *history_sql = up ? "INSERT INTO _cwist_migrations (version, name) VALUES (?, ?);"
                                 : "DELETE FROM _cwist_migrations WHERE version = ?;";
    sqlite3_stmt *history = NULL;
    rc = sqlite3_prepare_v2(db, history_sql, -1, &history, NULL);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int(history, 1, version);
    if (rc == SQLITE_OK && up)
        rc = sqlite3_bind_text(history, 2, name ? name : "", -1, SQLITE_STATIC);
    if (rc == SQLITE_OK && sqlite3_step(history) != SQLITE_DONE) rc = sqlite3_errcode(db);
    sqlite3_finalize(history);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[migrate] history update failed (v%d %s): %s\n", version, direction,
                sqlite3_errmsg(db));
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return CWIST_MIGRATE_ERR_SQL;
    }

    rc = sqlite3_exec(db, "COMMIT;", NULL, NULL, &errmsg);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[migrate] COMMIT failed (v%d %s): %s\n", version, direction,
                errmsg ? errmsg : "?");
        sqlite3_free(errmsg);
        sqlite3_exec(db, "ROLLBACK;", NULL, NULL, NULL);
        return CWIST_MIGRATE_ERR_SQL;
    }
    return CWIST_MIGRATE_OK;
}

/**
 * @brief qsort comparator that orders migrations by ascending version.
 * @param a Left migration pointer.
 * @param b Right migration pointer.
 * @return Negative, zero, or positive depending on version ordering.
 */
static int migration_cmp_asc(const void *a, const void *b) {
    const cwist_migration_t *ma = (const cwist_migration_t *)a;
    const cwist_migration_t *mb = (const cwist_migration_t *)b;
    return (ma->version > mb->version) - (ma->version < mb->version);
}

/**
 * @brief Query the highest applied migration version recorded in the database.
 * @param db SQLite connection to inspect.
 * @return Highest applied version, or -1 when the query fails.
 */
int cwist_migrate_version(sqlite3 *db) {
    if (!db) return -1;
    if (migrate_ensure_table(db) != CWIST_MIGRATE_OK) return -1;

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT COALESCE(MAX(version), 0) FROM _cwist_migrations;", -1,
                                &stmt, NULL);
    if (rc != SQLITE_OK) return -1;

    int version = -1;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        version = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return version;
}

/**
 * @brief Apply all pending up migrations after sorting them by version.
 * @param db SQLite connection to migrate.
 * @param migrations Caller-supplied migration array.
 * @param count Number of entries in @p migrations.
 * @return CWIST_MIGRATE_OK on success, or a specific migration error code.
 */
int cwist_migrate_up(sqlite3 *db, const cwist_migration_t *migrations, int count) {
    if (!db || !migrations || count <= 0) return CWIST_MIGRATE_ERR_ARGS;
    for (int i = 0; i < count; i++) {
        if (migrations[i].version <= 0) return CWIST_MIGRATE_ERR_ARGS;
        for (int j = i + 1; j < count; j++)
            if (migrations[i].version == migrations[j].version) return CWIST_MIGRATE_ERR_ARGS;
    }

    if (migrate_ensure_table(db) != CWIST_MIGRATE_OK) return CWIST_MIGRATE_ERR_SQL;

    int current = cwist_migrate_version(db);
    if (current < 0) return CWIST_MIGRATE_ERR_SQL;

    /* Work on a sorted copy so callers need not pre-sort. */
    cwist_migration_t *sorted =
        (cwist_migration_t *)cwist_alloc_array((size_t)count, sizeof(cwist_migration_t));
    if (!sorted) return CWIST_MIGRATE_ERR_GENERIC;
    memcpy(sorted, migrations, sizeof(cwist_migration_t) * (size_t)count);
    qsort(sorted, (size_t)count, sizeof(cwist_migration_t), migration_cmp_asc);

    for (int i = 0; i < count; i++) {
        if (!sorted[i].up_sql) continue;
        /* Compare against the recorded set, not only MAX(version): a
         * migration numbered below the newest applied one (merged from
         * another branch, or a hotfix) is still pending (#961). */
        if (sorted[i].version <= current) {
            int found = 0;
            if (migrate_is_applied(db, sorted[i].version, &found) != CWIST_MIGRATE_OK) {
                cwist_free(sorted);
                return CWIST_MIGRATE_ERR_SQL;
            }
            if (found) continue;
            fprintf(stderr, "[migrate] applying v%d out of order (newest applied is v%d)\n",
                    sorted[i].version, current);
        }

        int rc = migrate_exec_sql(db, sorted[i].up_sql, sorted[i].version, sorted[i].name, 1, "up");
        if (rc != CWIST_MIGRATE_OK) {
            cwist_free(sorted);
            return rc;
        }
    }

    cwist_free(sorted);
    return CWIST_MIGRATE_OK;
}

/**
 * @brief Roll back applied migrations in reverse version order.
 * @param db SQLite connection to migrate.
 * @param migrations Caller-supplied migration array.
 * @param count Number of entries in @p migrations.
 * @param steps Maximum number of applied versions to roll back, or all when <= 0.
 * @return CWIST_MIGRATE_OK on success, or a specific migration error code.
 */
int cwist_migrate_down(sqlite3 *db, const cwist_migration_t *migrations, int count, int steps) {
    if (!db || !migrations || count <= 0) return CWIST_MIGRATE_ERR_ARGS;
    for (int i = 0; i < count; i++) {
        if (migrations[i].version <= 0) return CWIST_MIGRATE_ERR_ARGS;
        for (int j = i + 1; j < count; j++)
            if (migrations[i].version == migrations[j].version) return CWIST_MIGRATE_ERR_ARGS;
    }

    if (migrate_ensure_table(db) != CWIST_MIGRATE_OK) return CWIST_MIGRATE_ERR_SQL;

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(db, "SELECT version FROM _cwist_migrations ORDER BY version DESC;",
                                -1, &stmt, NULL);
    if (rc != SQLITE_OK) return CWIST_MIGRATE_ERR_SQL;

    int *applied = NULL;
    size_t applied_count = 0;
    size_t applied_cap = 0;
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        if (applied_count == applied_cap) {
            size_t new_cap = applied_cap ? applied_cap * 2 : 16;
            if (new_cap > SIZE_MAX / sizeof(*applied)) {
                sqlite3_finalize(stmt);
                cwist_free(applied);
                return CWIST_MIGRATE_ERR_GENERIC;
            }
            int *next = (int *)cwist_realloc(applied, new_cap * sizeof(*applied));
            if (!next) {
                sqlite3_finalize(stmt);
                cwist_free(applied);
                return CWIST_MIGRATE_ERR_GENERIC;
            }
            applied = next;
            applied_cap = new_cap;
        }
        applied[applied_count++] = sqlite3_column_int(stmt, 0);
    }
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) {
        cwist_free(applied);
        return CWIST_MIGRATE_ERR_SQL;
    }
    if (applied_count == 0) {
        cwist_free(applied);
        return CWIST_MIGRATE_OK; /* nothing to roll back */
    }

    size_t limit = (steps <= 0 || (size_t)steps > applied_count) ? applied_count : (size_t)steps;

    for (size_t i = 0; i < limit; i++) {
        int target_version = applied[i];
        const cwist_migration_t *target = NULL;
        for (int j = 0; j < count; j++) {
            if (migrations[j].version == target_version) {
                target = &migrations[j];
                break;
            }
        }
        if (!target) {
            fprintf(stderr, "[migrate] cannot roll back v%d: missing from migrations list\n",
                    target_version);
            cwist_free(applied);
            return CWIST_MIGRATE_ERR_GENERIC;
        }
        if (!target->down_sql) {
            cwist_free(applied);
            return CWIST_MIGRATE_ERR_GENERIC;
        }

        rc = migrate_exec_sql(db, target->down_sql, target->version, NULL, 0, "down");
        if (rc != CWIST_MIGRATE_OK) {
            cwist_free(applied);
            return rc;
        }
    }

    cwist_free(applied);
    return CWIST_MIGRATE_OK;
}
