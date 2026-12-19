#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "db.h"
#include <cwist/core/db/sql.h>
#include <cwist/core/mem/alloc.h>
#include <cjson/cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

cwist_db *db_conn = NULL;
static pthread_mutex_t db_mutex = PTHREAD_MUTEX_INITIALIZER;

static int generate_token(char *out, size_t out_size) {
    if (!out || out_size < OTHELLO_TOKEN_LEN) return -1;
    unsigned char raw[OTHELLO_TOKEN_BYTES];
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f) return -1;
    size_t n = fread(raw, 1, sizeof(raw), f);
    fclose(f);
    if (n != sizeof(raw)) return -1;
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(raw); i++) {
        out[i * 2] = hex[(raw[i] >> 4) & 0x0f];
        out[i * 2 + 1] = hex[raw[i] & 0x0f];
    }
    out[sizeof(raw) * 2] = '\0';
    return 0;
}

static bool ct_streq(const char *a, const char *b) {
    if (!a || !b) return false;
    size_t la = strlen(a);
    size_t lb = strlen(b);
    size_t max_len = la > lb ? la : lb;
    unsigned char diff = (unsigned char)(la != lb);
    for (size_t i = 0; i < max_len; i++) {
        unsigned char ca = i < la ? (unsigned char)a[i] : 0;
        unsigned char cb = i < lb ? (unsigned char)b[i] : 0;
        diff |= (unsigned char)(ca ^ cb);
    }
    return diff == 0;
}

static const char *sanitize_mode(const char *mode) {
    if (mode && strcmp(mode, "reversi") == 0) return "reversi";
    return "othello";
}

static const char *sanitize_status(const char *status) {
    if (status && strcmp(status, "active") == 0) return "active";
    if (status && strcmp(status, "finished") == 0) return "finished";
    return "waiting";
}

void init_db(cwist_db *db) {
    pthread_mutex_lock(&db_mutex);
    const char *schema =
        "CREATE TABLE IF NOT EXISTS games (room_id INTEGER PRIMARY KEY, board TEXT, turn INTEGER, status TEXT, players INTEGER, mode TEXT, p1_token TEXT, p2_token TEXT, last_activity DATETIME DEFAULT CURRENT_TIMESTAMP);";
    cwist_db_exec(db, schema);

    // Primitive migrations
    cwist_db_exec(db, "ALTER TABLE games ADD COLUMN mode TEXT;");
    cwist_db_exec(db, "ALTER TABLE games ADD COLUMN p1_token TEXT;");
    cwist_db_exec(db, "ALTER TABLE games ADD COLUMN p2_token TEXT;");
    cwist_db_exec(db,
                  "ALTER TABLE games ADD COLUMN last_activity DATETIME DEFAULT CURRENT_TIMESTAMP;");
    pthread_mutex_unlock(&db_mutex);
}

static void update_activity(cwist_db *db, int room_id) {
    char sql[128];
    snprintf(sql, sizeof(sql),
             "UPDATE games SET last_activity = CURRENT_TIMESTAMP WHERE room_id = %d;", room_id);
    cwist_db_exec(db, sql);
}

void cleanup_stale_rooms(cwist_db *db) {
    pthread_mutex_lock(&db_mutex);
    cwist_db_exec(db, "DELETE FROM games WHERE last_activity < datetime('now', '-5 minutes');");
    pthread_mutex_unlock(&db_mutex);
}

static void serialize_board(int board[SIZE][SIZE], char *out, size_t out_size) {
    if (!out || out_size == 0) return;
    size_t pos = 0;
    out[0] = '\0';
    for (int r = 0; r < SIZE; r++) {
        for (int c = 0; c < SIZE; c++) {
            int written = snprintf(out + pos, out_size - pos, "%s%d", pos == 0 ? "" : ",",
                                   board[r][c]);
            if (written < 0 || (size_t)written >= out_size - pos) {
                return;
            }
            pos += (size_t)written;
        }
    }
}

static void deserialize_board(const char *in, int board[SIZE][SIZE]) {
    if (!in) return;
    char *dup = cwist_strdup(in);
    if (!dup) return;
    char *saveptr = NULL;
    char *token = strtok_r(dup, ",", &saveptr);
    int r = 0, c = 0;
    while (token && r < SIZE) {
        board[r][c] = atoi(token);
        c++;
        if (c >= SIZE) {
            c = 0;
            r++;
        }
        token = strtok_r(NULL, ",", &saveptr);
    }
    cwist_free(dup);
}

void get_game_state(cwist_db *db, int room_id, int board[SIZE][SIZE], int *turn, char *status,
                    size_t status_size, int *players, char *mode, size_t mode_size,
                    const char *requested_mode) {
    memset(board, 0, sizeof(int) * SIZE * SIZE);
    *turn = BLACK;
    if (status && status_size > 0) snprintf(status, status_size, "%s", "waiting");
    *players = 0;
    if (mode && mode_size > 0) snprintf(mode, mode_size, "%s", sanitize_mode(requested_mode));

    char sql[256];
    snprintf(sql, sizeof(sql),
             "SELECT board, turn, status, players, mode FROM games WHERE room_id = %d;", room_id);

    pthread_mutex_lock(&db_mutex);
    cJSON *res = NULL;
    cwist_db_query(db, sql, &res);

    if (!res || cJSON_GetArraySize(res) == 0) {
        const char *safe_mode = sanitize_mode(requested_mode);
        if (mode && mode_size > 0) snprintf(mode, mode_size, "%s", safe_mode);
        if (strcmp(safe_mode, "othello") == 0) {
            board[3][3] = WHITE;
            board[3][4] = BLACK;
            board[4][3] = BLACK;
            board[4][4] = WHITE;
        }
        *turn = BLACK;
        if (status && status_size > 0) snprintf(status, status_size, "%s", "waiting");
        *players = 0;

        char board_str[1024];
        serialize_board(board, board_str, sizeof(board_str));
        char insert[2048];
        snprintf(
            insert, sizeof(insert),
            "INSERT INTO games (room_id, board, turn, status, players, mode, p1_token, p2_token, last_activity) VALUES (%d, '%s', %d, 'waiting', %d, '%s', '', '', CURRENT_TIMESTAMP);",
            room_id, board_str, *turn, *players, safe_mode);
        cwist_db_exec(db, insert);
    } else {
        cJSON *row = cJSON_GetArrayItem(res, 0);
        cJSON *b = cJSON_GetObjectItem(row, "board");
        if (b && cJSON_IsString(b) && b->valuestring) deserialize_board(b->valuestring, board);

        cJSON *t = cJSON_GetObjectItem(row, "turn");
        if (t) {
            if (cJSON_IsString(t) && t->valuestring)
                *turn = atoi(t->valuestring);
            else if (cJSON_IsNumber(t))
                *turn = t->valueint;
        }

        cJSON *s = cJSON_GetObjectItem(row, "status");
        if (status && status_size > 0) {
            if (s && cJSON_IsString(s) && s->valuestring)
                snprintf(status, status_size, "%s", sanitize_status(s->valuestring));
            else
                snprintf(status, status_size, "%s", "waiting");
        }

        cJSON *p = cJSON_GetObjectItem(row, "players");
        if (p) {
            if (cJSON_IsString(p) && p->valuestring)
                *players = atoi(p->valuestring);
            else if (cJSON_IsNumber(p))
                *players = p->valueint;
        }

        cJSON *m = cJSON_GetObjectItem(row, "mode");
        if (mode && mode_size > 0) {
            if (m && cJSON_IsString(m) && m->valuestring)
                snprintf(mode, mode_size, "%s", sanitize_mode(m->valuestring));
            else
                snprintf(mode, mode_size, "%s", "othello");
        }

        update_activity(db, room_id);
    }
    if (res) cJSON_Delete(res);
    pthread_mutex_unlock(&db_mutex);
}

void update_game_state(cwist_db *db, int room_id, int board[SIZE][SIZE], int turn,
                       const char *status, int players, const char *mode) {
    char board_str[1024];
    serialize_board(board, board_str, sizeof(board_str));
    char sql[2048];
    snprintf(
        sql, sizeof(sql),
        "UPDATE games SET board='%s', turn=%d, status='%s', players=%d, mode='%s', last_activity=CURRENT_TIMESTAMP WHERE room_id=%d;",
        board_str, turn, sanitize_status(status), players, sanitize_mode(mode), room_id);
    pthread_mutex_lock(&db_mutex);
    cwist_db_exec(db, sql);
    pthread_mutex_unlock(&db_mutex);
}

int db_join_game(cwist_db *db, int room_id, const char *requested_mode, int *player_id, char *mode,
                 size_t mode_size, char *player_token, size_t token_size) {
    if (!player_id || !mode || mode_size == 0 || !player_token || token_size < OTHELLO_TOKEN_LEN) {
        return -1;
    }

    char token_buf[OTHELLO_TOKEN_LEN];
    if (generate_token(token_buf, sizeof(token_buf)) != 0) {
        return -1;
    }

    pthread_mutex_lock(&db_mutex);
    char sql[256];
    snprintf(sql, sizeof(sql),
             "SELECT board, turn, status, players, mode FROM games WHERE room_id = %d;", room_id);
    cJSON *res = NULL;
    cwist_db_query(db, sql, &res);

    if (!res || cJSON_GetArraySize(res) == 0) {
        int board[SIZE][SIZE];
        memset(board, 0, sizeof(int) * SIZE * SIZE);
        const char *safe_mode = sanitize_mode(requested_mode);
        snprintf(mode, mode_size, "%s", safe_mode);
        if (strcmp(safe_mode, "othello") == 0) {
            board[3][3] = WHITE;
            board[3][4] = BLACK;
            board[4][3] = BLACK;
            board[4][4] = WHITE;
        }
        int turn = BLACK;
        int players = 1;
        *player_id = 1;
        snprintf(player_token, token_size, "%s", token_buf);
        char board_str[1024];
        serialize_board(board, board_str, sizeof(board_str));
        char insert[2048];
        snprintf(
            insert, sizeof(insert),
            "INSERT INTO games (room_id, board, turn, status, players, mode, p1_token, p2_token, last_activity) VALUES (%d, '%s', %d, 'waiting', %d, '%s', '%s', '', CURRENT_TIMESTAMP);",
            room_id, board_str, turn, players, safe_mode, token_buf);
        cwist_db_exec(db, insert);
    } else {
        cJSON *row = cJSON_GetArrayItem(res, 0);
        cJSON *p = cJSON_GetObjectItem(row, "players");
        int current_players = 0;
        if (p) {
            if (cJSON_IsString(p) && p->valuestring)
                current_players = atoi(p->valuestring);
            else if (cJSON_IsNumber(p))
                current_players = p->valueint;
        }
        if (current_players >= 2) {
            cJSON_Delete(res);
            pthread_mutex_unlock(&db_mutex);
            return -1;
        }
        current_players++;
        *player_id = current_players;
        snprintf(player_token, token_size, "%s", token_buf);
        cJSON *m = cJSON_GetObjectItem(row, "mode");
        const char *safe_mode = (m && cJSON_IsString(m) && m->valuestring)
                                    ? sanitize_mode(m->valuestring)
                                    : "othello";
        snprintf(mode, mode_size, "%s", safe_mode);
        const char *new_status = (current_players == 2) ? "active" : "waiting";
        const char *token_col = (current_players == 1) ? "p1_token" : "p2_token";
        char update[512];
        snprintf(
            update, sizeof(update),
            "UPDATE games SET players=%d, status='%s', %s='%s', last_activity=CURRENT_TIMESTAMP WHERE room_id=%d;",
            current_players, new_status, token_col, token_buf, room_id);
        cwist_db_exec(db, update);
    }
    if (res) cJSON_Delete(res);
    pthread_mutex_unlock(&db_mutex);
    return 0;
}

int db_resolve_player_token(cwist_db *db, int room_id, const char *token) {
    if (!db || !token || strlen(token) != OTHELLO_TOKEN_BYTES * 2) return 0;

    char sql[256];
    snprintf(sql, sizeof(sql), "SELECT p1_token, p2_token FROM games WHERE room_id = %d;", room_id);

    pthread_mutex_lock(&db_mutex);
    cJSON *res = NULL;
    cwist_db_query(db, sql, &res);
    int player_id = 0;
    if (res && cJSON_GetArraySize(res) > 0) {
        cJSON *row = cJSON_GetArrayItem(res, 0);
        cJSON *t1 = cJSON_GetObjectItem(row, "p1_token");
        cJSON *t2 = cJSON_GetObjectItem(row, "p2_token");
        if (t1 && cJSON_IsString(t1) && t1->valuestring && ct_streq(token, t1->valuestring)) {
            player_id = BLACK;
        } else if (t2 && cJSON_IsString(t2) && t2->valuestring &&
                   ct_streq(token, t2->valuestring)) {
            player_id = WHITE;
        }
    }
    if (res) cJSON_Delete(res);
    pthread_mutex_unlock(&db_mutex);
    return player_id;
}
