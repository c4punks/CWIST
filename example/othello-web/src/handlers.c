#include "handlers.h"
#include "common.h"
#include "db.h"
#include "utils.h"
#include <cwist/sys/app/app.h>
#include <cwist/net/http/http.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/net/http/query.h>
#include <cwist/core/utils/json_builder.h>
#include <cwist/core/template/template.h>
#include <cwist/core/mem/alloc.h>
#include <cjson/cJSON.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int get_room_id(cwist_http_request *req) {
    int room_id = 1;
    const char *room_str = cwist_query_map_get(req->query_params, "room");
    if (room_str && room_str[0] != '\0') {
        errno = 0;
        char *end = NULL;
        long val = strtol(room_str, &end, 10);
        if (errno == 0 && end != room_str && *end == '\0' && val > 0 && val <= INT_MAX) {
            room_id = (int)val;
        }
    }
    return room_id;
}

void root_handler(cwist_http_request *req, cwist_http_response *res) {
    int room_id = get_room_id(req);

    int board[SIZE][SIZE];
    int turn, players;
    char status[OTHELLO_STATUS_LEN];
    char mode[OTHELLO_MODE_LEN];
    get_game_state(req->db, room_id, board, &turn, status, sizeof(status), &players, mode,
                   sizeof(mode), NULL);

    cJSON *context = cJSON_CreateObject();
    cJSON_AddNumberToObject(context, "room_id", room_id);
    cJSON_AddStringToObject(context, "mode", mode);
    cJSON_AddStringToObject(context, "status", status);

    const char *turn_str = "None";
    if (turn == 1)
        turn_str = "Black";
    else if (turn == 2)
        turn_str = "White";
    cJSON_AddStringToObject(context, "turn", turn_str);

    cJSON *board_json = cJSON_CreateArray();
    for (int i = 0; i < SIZE; i++) {
        cJSON *row_json = cJSON_CreateArray();
        for (int j = 0; j < SIZE; j++) {
            cJSON_AddItemToArray(row_json, cJSON_CreateNumber(board[i][j]));
        }
        cJSON_AddItemToArray(board_json, row_json);
    }
    cJSON_AddItemToObject(context, "board", board_json);

    cwist_sstring *rendered_html = cwist_template_render_file("public/index.html.tmpl", context);
    if (rendered_html) {
        cwist_sstring_assign(res->body, rendered_html->data);
        cwist_sstring_destroy(rendered_html);
    } else {
        res->status_code = 500;
        cwist_sstring_assign(res->body, "Failed to render template");
    }

    cJSON_Delete(context);
    cwist_http_header_add(&res->headers, "Content-Type", "text/html");
}

static int is_valid_move(int board[SIZE][SIZE], int r, int c, int p) {
    if (r < 0 || r >= SIZE || c < 0 || c >= SIZE || board[r][c] != 0) return 0;
    int opponent = (p == BLACK) ? WHITE : BLACK;
    int dr[] = {-1, -1, -1, 0, 0, 1, 1, 1};
    int dc[] = {-1, 0, 1, -1, 1, -1, 0, 1};
    for (int i = 0; i < 8; i++) {
        int nr = r + dr[i];
        int nc = c + dc[i];
        int count = 0;
        while (nr >= 0 && nr < SIZE && nc >= 0 && nc < SIZE && board[nr][nc] == opponent) {
            nr += dr[i];
            nc += dc[i];
            count++;
        }
        if (count > 0 && nr >= 0 && nr < SIZE && nc >= 0 && nc < SIZE && board[nr][nc] == p) {
            return 1;
        }
    }
    return 0;
}

static int has_valid_moves(int board[SIZE][SIZE], int p) {
    for (int r = 0; r < SIZE; r++) {
        for (int c = 0; c < SIZE; c++) {
            if (is_valid_move(board, r, c, p)) return 1;
        }
    }
    return 0;
}

static int count_pieces(int board[SIZE][SIZE]) {
    int count = 0;
    for (int r = 0; r < SIZE; r++)
        for (int c = 0; c < SIZE; c++)
            if (board[r][c] != 0) count++;
    return count;
}

void join_handler(cwist_http_request *req, cwist_http_response *res) {
    int room_id = get_room_id(req);
    int pid = 0;
    char mode[OTHELLO_MODE_LEN];
    char player_token[OTHELLO_TOKEN_LEN];
    const char *requested_mode = cwist_query_map_get(req->query_params, "mode");

    if (db_join_game(req->db, room_id, requested_mode, &pid, mode, sizeof(mode), player_token,
                     sizeof(player_token)) < 0) {
        res->status_code = CWIST_HTTP_FORBIDDEN;
        cwist_http_header_add(&res->headers, "Content-Type", "application/json");
        cwist_sstring_assign(res->body, "{\"error\": \"Room full\"}");
        return;
    }

    cJSON *json = cJSON_CreateObject();
    cJSON_AddNumberToObject(json, "player_id", pid);
    cJSON_AddStringToObject(json, "player_token", player_token);
    cJSON_AddNumberToObject(json, "room_id", room_id);
    cJSON_AddStringToObject(json, "mode", mode);

    char *str = cJSON_PrintUnformatted(json);
    if (str) {
        cwist_sstring_assign(res->body, str);
        cJSON_free(str);
    } else {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    }
    cJSON_Delete(json);

    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
}

void state_handler(cwist_http_request *req, cwist_http_response *res) {
    int room_id = get_room_id(req);
    int board[SIZE][SIZE];
    int turn, players;
    char status[OTHELLO_STATUS_LEN];
    char mode[OTHELLO_MODE_LEN];
    get_game_state(req->db, room_id, board, &turn, status, sizeof(status), &players, mode,
                   sizeof(mode), NULL);

    cJSON *json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "status", status);
    cJSON_AddNumberToObject(json, "turn", turn);
    cJSON_AddStringToObject(json, "mode", mode);
    cJSON_AddNumberToObject(json, "room_id", room_id);

    cJSON *board_arr = cJSON_CreateArray();
    for (int r = 0; r < SIZE; r++) {
        cJSON *row_arr = cJSON_CreateArray();
        for (int c = 0; c < SIZE; c++) {
            cJSON_AddItemToArray(row_arr, cJSON_CreateNumber(board[r][c]));
        }
        cJSON_AddItemToArray(board_arr, row_arr);
    }
    cJSON_AddItemToObject(json, "board", board_arr);

    char *str = cJSON_PrintUnformatted(json);
    if (str) {
        cwist_sstring_assign(res->body, str);
        cJSON_free(str);
    } else {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    }
    cJSON_Delete(json);
    cwist_http_header_add(&res->headers, "Content-Type", "application/json");
}

void move_handler(cwist_http_request *req, cwist_http_response *res) {
    int room_id = get_room_id(req);
    if (!req->body || !req->body->data) {
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        return;
    }

    cJSON *json = cJSON_Parse(req->body->data);
    if (!json) {
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        return;
    }

    cJSON *r_item = cJSON_GetObjectItem(json, "r");
    cJSON *c_item = cJSON_GetObjectItem(json, "c");
    if (!cJSON_IsNumber(r_item) || !cJSON_IsNumber(c_item)) {
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cJSON_Delete(json);
        return;
    }

    int r = r_item->valueint;
    int c = c_item->valueint;
    if (r < 0 || r >= SIZE || c < 0 || c >= SIZE) {
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cJSON_Delete(json);
        return;
    }

    /* Bind player identity strictly to server-issued session token. */
    const char *token = cwist_http_header_get(req->headers, "X-Player-Token");
    if (!token || token[0] == '\0') {
        cJSON *tok_item = cJSON_GetObjectItem(json, "player_token");
        if (cJSON_IsString(tok_item) && tok_item->valuestring) {
            token = tok_item->valuestring;
        }
    }

    int p = db_resolve_player_token(req->db, room_id, token);
    if (p != BLACK && p != WHITE) {
        res->status_code = CWIST_HTTP_UNAUTHORIZED;
        cwist_http_header_add(&res->headers, "Content-Type", "application/json");
        cwist_sstring_assign(res->body, "{\"error\":\"invalid player token\"}");
        cJSON_Delete(json);
        return;
    }

    int board[SIZE][SIZE];
    int turn, players;
    char status[OTHELLO_STATUS_LEN];
    char mode[OTHELLO_MODE_LEN];
    get_game_state(req->db, room_id, board, &turn, status, sizeof(status), &players, mode,
                   sizeof(mode), NULL);

    if (strcmp(status, "active") == 0 && p == turn) {
        int pieces = count_pieces(board);
        int is_reversi_setup = (strcmp(mode, "reversi") == 0 && pieces < 4);

        if (is_reversi_setup) {
            if (r < 3 || r > 4 || c < 3 || c > 4 || board[r][c] != 0) {
                res->status_code = CWIST_HTTP_BAD_REQUEST;
                cJSON_Delete(json);
                return;
            }
        } else if (!is_valid_move(board, r, c, p)) {
            res->status_code = CWIST_HTTP_BAD_REQUEST;
            cJSON_Delete(json);
            return;
        }

        // Apply Move
        board[r][c] = p;
        int opponent = (p == BLACK) ? WHITE : BLACK;

        if (!is_reversi_setup) {
            int dr[] = {-1, -1, -1, 0, 0, 1, 1, 1};
            int dc[] = {-1, 0, 1, -1, 1, -1, 0, 1};
            for (int i = 0; i < 8; i++) {
                int nr = r + dr[i], nc = c + dc[i];
                int r_temp = nr, c_temp = nc, count = 0;
                while (r_temp >= 0 && r_temp < SIZE && c_temp >= 0 && c_temp < SIZE &&
                       board[r_temp][c_temp] == opponent) {
                    r_temp += dr[i];
                    c_temp += dc[i];
                    count++;
                }
                if (count > 0 && r_temp >= 0 && r_temp < SIZE && c_temp >= 0 && c_temp < SIZE &&
                    board[r_temp][c_temp] == p) {
                    int rr = r + dr[i], cc = c + dc[i];
                    while (rr >= 0 && rr < SIZE && cc >= 0 && cc < SIZE &&
                           board[rr][cc] == opponent) {
                        board[rr][cc] = p;
                        rr += dr[i];
                        cc += dc[i];
                    }
                }
            }
        }

        // Determine next turn
        if (is_reversi_setup && count_pieces(board) < 4) {
            turn = opponent;
        } else {
            if (has_valid_moves(board, opponent)) {
                turn = opponent;
            } else if (!has_valid_moves(board, p)) {
                snprintf(status, sizeof(status), "%s", "finished");
            }
        }

        update_game_state(req->db, room_id, board, turn, status, players, mode);
        cwist_http_header_add(&res->headers, "Content-Type", "application/json");
        cwist_sstring_assign(res->body, "{\"status\":\"ok\"}");
    } else {
        res->status_code = CWIST_HTTP_FORBIDDEN;
    }
    cJSON_Delete(json);
}
