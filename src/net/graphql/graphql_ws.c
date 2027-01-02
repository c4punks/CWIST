/**
 * @file graphql_ws.c
 * @brief Experimental GraphQL subscriptions over the graphql-ws WebSocket
 * subprotocol (v3.7 Phase 4).
 *
 * Protocol (Sec-WebSocket-Protocol: graphql-transport-ws):
 *   connection_init  -> connection_ack
 *   subscribe {id, payload:{query,variables,operationName}}
 *                    -> one `next` {id, payload:{data:{field: <event>}}} per
 *                       published event; `error` {id, payload:[...]} when the
 *                       operation fails to start; `complete` {id} when the
 *                       operation ends (client `complete` or socket close)
 *   ping/pong        -> JSON keepalive at any time
 *   subscribe before connection_init closes the socket with 4401; duplicate
 *   initialization closes with 4429; other violations close with 4400/4409.
 *
 * Broker model: a subscription resolver returns an event source (a set of
 * topics). cwist_graphql_publish() is the single fan-out entry point and may
 * be called from ANY thread: matched operations queue a serialized `next`
 * message, and a reactor-posted flush node drains the queue on the owning
 * reactor thread (only the reactor thread may touch the socket). Connection
 * teardown is reported by the WS layer's on_close hook, which unlinks every
 * operation of the connection from the broker and releases the protocol
 * state; refcounting keeps the state alive until in-flight flush nodes have
 * drained.
 */
#include <cwist/net/graphql/graphql_ws.h>
#include <cwist/net/websocket/websocket.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/net/websocket/websocket_async.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <cwist/sys/app/app.h>
#include "../../sys/app/app_route_internal.h"
#include "../websocket/ws_async_internal.h"
#include "../websocket/ws_tls.h"
#include "../../core/utils/json_internal.h"

extern bool cwist_graphql_internal_parse_subscription(const char *query, const char *operation_name,
                                                      const cJSON *variables, char *field_out,
                                                      size_t field_cap, char *alias_out,
                                                      size_t alias_cap, cJSON **args_out,
                                                      char **selection_out);
extern cJSON *cwist_graphql_internal_apply_selection(const char *selection, const cJSON *variables,
                                                     const cJSON *payload);
extern bool cwist_graphql_internal_has_duplicate_keys(const cJSON *node);

/* graphql-ws close codes (https://github.com/enisdenjo/graphql-ws/blob/master/PROTOCOL.md). */
#define GQL_WS_CLOSE_BAD_REQUEST 4400
#define GQL_WS_CLOSE_UNAUTHORIZED 4401
#define GQL_WS_CLOSE_DUPLICATE_ID 4409
#define GQL_WS_CLOSE_TOO_MANY_INIT 4429
#define GQL_WS_CLOSE_INIT_TIMEOUT 4408
#define GQL_WS_INIT_TIMEOUT_MS 5000
#define CWIST_GQL_WS_MAX_ID_LEN 256U
#define GQL_WS_PING_MAX_DEPTH 8U
#define GQL_WS_PING_MAX_NODES 64U
#define GQL_WS_PING_MAX_BYTES 4096U

static bool gql_ws_subprotocol_offered(const char *value) {
    static const char protocol[] = "graphql-transport-ws";
    if (!value) return false;
    const char *p = value;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        if ((size_t)(end - start) == sizeof(protocol) - 1 &&
            memcmp(start, protocol, sizeof(protocol) - 1) == 0)
            return true;
        if (*p) p++;
    }
    return false;
}

bool cwist_graphql_ws_upgrade_response(cwist_http_request *req, cwist_http_response *res) {
    return cwist_graphql_ws_upgrade_response_ex(req, res, NULL, 0);
}

bool cwist_graphql_ws_upgrade_response_ex(cwist_http_request *req, cwist_http_response *res,
                                          const char *const *allowed_origins, size_t origin_count) {
    if (!req || !res) return false;
    const char *offered = cwist_http_header_get(req->headers, "Sec-WebSocket-Protocol");
    if (!gql_ws_subprotocol_offered(offered)) {
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->status_text, (char *)cwist_http_status_reason(res->status_code));
        cwist_sstring_assign(res->body, "graphql-transport-ws subprotocol required");
        return false;
    }
    if (!cwist_websocket_upgrade_response_ex(req, res, allowed_origins, origin_count)) return false;
    cwist_error_t err =
        cwist_http_header_add(&res->headers, "Sec-WebSocket-Protocol", "graphql-transport-ws");
    if (!cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        cwist_ws_internal_forget_upgrade(req->client_fd); /* #1507 */
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->status_text, "Internal Server Error");
        return false;
    }
    cwist_error_dispose(&err);
    return true;
}

bool cwist_graphql_ws_upgrade(cwist_http_request *req, int client_fd) {
    return cwist_graphql_ws_upgrade_ex(req, client_fd, NULL, 0);
}

bool cwist_graphql_ws_upgrade_ex(cwist_http_request *req, int client_fd,
                                 const char *const *allowed_origins, size_t origin_count) {
    if (!req || client_fd < 0) return false;
    cwist_http_response *res = cwist_http_response_create();
    if (!res) return false;
    bool ok = cwist_graphql_ws_upgrade_response_ex(req, res, allowed_origins, origin_count);
    if (!ok) {
        if (res->status_code != CWIST_HTTP_OK) cwist_http_send_response(client_fd, res);
        cwist_http_response_destroy(res);
        return false;
    }
    if (cwist_http_send_response(client_fd, res).error.err_i16 != 0) {
        cwist_http_response_destroy(res);
        cwist_ws_internal_forget_upgrade(req->client_fd); /* #1507 */
        return false;
    }
    cwist_http_response_destroy(res);
    req->upgraded = true;
    return true;
}

/* ------------------------------------------------------------------ */
/* Event source                                                        */
/* ------------------------------------------------------------------ */

struct cwist_graphql_event_source {
    char **topics;
    size_t topic_count;
    size_t topic_cap;
};

/**
 * @brief Create an empty event source (topic interest set).
 * @return New event source, or NULL on allocation failure. Owned by the
 *         caller; free with cwist_graphql_event_source_destroy().
 */
cwist_graphql_event_source_t *cwist_graphql_event_source_create(void) {
    cwist_graphql_event_source_t *src =
        (cwist_graphql_event_source_t *)cwist_alloc(sizeof(cwist_graphql_event_source_t));
    if (src && cwist_full_gc_enabled()) cwist_gc_scope_disown(src);
    return src;
}

/**
 * @brief Add a topic to an event source.
 *
 * Idempotent: adding a topic that is already present succeeds without
 * duplicating it. The topic string is copied, so the caller keeps ownership
 * of @p topic.
 *
 * @param src Event source to modify; must not be NULL.
 * @param topic Topic name to add; must be a non-empty string.
 * @return true on success (including the already-present case), false on
 *         invalid arguments or allocation failure.
 */
bool cwist_graphql_event_source_add_topic(cwist_graphql_event_source_t *src, const char *topic) {
    if (!src || !topic || topic[0] == '\0') return false;
    for (size_t i = 0; i < src->topic_count; i++) {
        if (strcmp(src->topics[i], topic) == 0) return true; /* idempotent */
    }
    if (src->topic_count == src->topic_cap) {
        size_t new_cap = src->topic_cap ? src->topic_cap * 2 : 4;
        char **nt = (char **)cwist_alloc_array(new_cap, sizeof(char *));
        if (!nt) return false;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nt);
        if (src->topic_count > 0) memcpy(nt, src->topics, src->topic_count * sizeof(char *));
        cwist_free(src->topics);
        src->topics = nt;
        src->topic_cap = new_cap;
    }
    char *copy = cwist_strdup(topic);
    if (!copy) return false;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
    src->topics[src->topic_count++] = copy;
    return true;
}

/**
 * @brief Destroy an event source, freeing all topic strings and the set.
 *
 * @param src Event source to free; NULL is a no-op.
 */
void cwist_graphql_event_source_destroy(cwist_graphql_event_source_t *src) {
    if (!src) return;
    for (size_t i = 0; i < src->topic_count; i++) cwist_free(src->topics[i]);
    cwist_free(src->topics);
    cwist_free(src);
}

/**
 * @brief Test whether an event source is interested in @p topic.
 * @param src Event source; must not be NULL.
 * @param topic Topic name to look up.
 * @return true if @p topic is in the set, false otherwise.
 */
static bool gql_src_has_topic(const cwist_graphql_event_source_t *src, const char *topic) {
    for (size_t i = 0; i < src->topic_count; i++) {
        if (strcmp(src->topics[i], topic) == 0) return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* Endpoint (subscription field registry)                              */
/* ------------------------------------------------------------------ */

typedef struct gql_sub_field {
    char *name;
    cwist_graphql_subscribe_fn fn;
    void *ctx;
    struct gql_sub_field *next;
} gql_sub_field_t;

struct cwist_graphql_ws {
    cwist_graphql_schema_t *schema; /* not owned */
    gql_sub_field_t *subs;
    atomic_int refs;
    _Atomic size_t max_ops; /* per connection; 0 means unlimited */
    cwist_graphql_ws_auth_fn auth_cb;
    void *auth_user_data;
};

static void gql_ws_endpoint_ref(cwist_graphql_ws_t *gws) {
    atomic_fetch_add_explicit(&gws->refs, 1, memory_order_relaxed);
}

static void gql_ws_endpoint_unref(cwist_graphql_ws_t *gws) {
    if (atomic_fetch_sub_explicit(&gws->refs, 1, memory_order_acq_rel) != 1) return;
    gql_sub_field_t *f = gws->subs;
    while (f) {
        gql_sub_field_t *next = f->next;
        cwist_free(f->name);
        cwist_free(f);
        f = next;
    }
    cwist_free(gws);
}

/**
 * @brief Create a graphql-ws endpoint holding a subscription field registry.
 * @param schema GraphQL schema the endpoint answers to; not owned, must
 *        outlive the endpoint.
 * @return New endpoint, or NULL if @p schema is NULL or allocation fails.
 *         Free with cwist_graphql_ws_destroy().
 */
cwist_graphql_ws_t *cwist_graphql_ws_create(cwist_graphql_schema_t *schema) {
    if (!schema) return NULL;
    cwist_graphql_ws_t *gws = (cwist_graphql_ws_t *)cwist_alloc(sizeof(*gws));
    if (gws) {
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(gws);
        gws->schema = schema;
        gws->subs = NULL;
        atomic_init(&gws->refs, 1);
        atomic_init(&gws->max_ops, (size_t)CWIST_GRAPHQL_WS_DEFAULT_MAX_OPERATIONS);
        gws->auth_cb = NULL;
        gws->auth_user_data = NULL;
    }
    return gws;
}

/**
 * @brief Set how many subscriptions one connection may keep open.
 *
 * A `subscribe` beyond the limit gets an operation-level `error` and the
 * connection stays open. Applies to later subscribes on every connection
 * of the endpoint.
 *
 * @param gws Endpoint to configure; NULL is ignored.
 * @param max Limit per connection; 0 removes the limit.
 */
void cwist_graphql_ws_set_max_operations(cwist_graphql_ws_t *gws, size_t max) {
    if (gws) atomic_store_explicit(&gws->max_ops, max, memory_order_relaxed);
}

/**
 * @brief Drop the caller's endpoint reference.
 *
 * The resolver registry remains alive until every attached connection closes.
 *
 * @param gws Endpoint to release; NULL is a no-op.
 */
void cwist_graphql_ws_destroy(cwist_graphql_ws_t *gws) {
    if (gws) gql_ws_endpoint_unref(gws);
}

/**
 * @brief Register (or replace) the resolver for a subscription root field.
 *
 * If the field is already registered, its resolver and context are replaced
 * in place; otherwise a new entry is prepended to the registry. The field
 * name is copied.
 *
 * @param gws Endpoint to register on; must not be NULL.
 * @param field Subscription root field name; must be a non-empty string.
 * @param subscribe_fn Resolver invoked per `subscribe` for @p field; must not
 *        be NULL. It receives the parsed arguments and variables and returns
 *        an event source (owned by the broker) or NULL to reject the
 *        operation.
 * @param ctx Opaque pointer passed through to @p subscribe_fn.
 * @return true on success, false on invalid arguments or allocation failure.
 */
bool cwist_graphql_ws_add_subscription(cwist_graphql_ws_t *gws, const char *field,
                                       cwist_graphql_subscribe_fn subscribe_fn, void *ctx) {
    if (!gws || !field || field[0] == '\0' || !subscribe_fn) return false;
    for (gql_sub_field_t *f = gws->subs; f; f = f->next) {
        if (strcmp(f->name, field) == 0) {
            f->fn = subscribe_fn;
            f->ctx = ctx;
            return true;
        }
    }
    gql_sub_field_t *f = (gql_sub_field_t *)cwist_alloc(sizeof(*f));
    if (!f) return false;
    f->name = cwist_strdup(field);
    if (!f->name) {
        cwist_free(f);
        return false;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(f);
        cwist_gc_scope_disown(f->name);
    }
    f->fn = subscribe_fn;
    f->ctx = ctx;
    f->next = gws->subs;
    gws->subs = f;
    return true;
}

/* ------------------------------------------------------------------ */
/* Broker: operations, connections, pending queues                     */
/* ------------------------------------------------------------------ */

/* One live `subscribe` operation. Operations live in the global broker list
 * while active; each belongs to exactly one connection. */
typedef struct gql_ws_op {
    char *id;        /* client operation id (owned) */
    char *field;     /* subscription root field name (owned) */
    char *alias;     /* subscription response alias or field name (owned) */
    char *selection; /* validated nested selection set slice, or NULL (owned) */
    cJSON *variables; /* cloned operation variables for @include/@skip evaluation (owned) */
    cwist_graphql_event_source_t *src; /* topic interest (owned) */
    struct gql_ws_conn *conn;
    atomic_int refs;
    bool active; /* guarded by g_broker_lock */
    struct gql_ws_op *next;
} gql_ws_op_t;

typedef struct gql_ws_conn {
    cwist_graphql_ws_t *gws;   /* not owned */
    cwist_websocket_async *ws; /* NULL until attach succeeds; cleared at teardown */
    cwist_reactor_t *reactor;
    atomic_int refs;
    bool init_done; /* connection_init received (reactor thread only) */
    bool dead;      /* teardown started; guarded by g_broker_lock */
    /* Queued `next` messages (malloc'd strings via cJSON_Print). Guarded by
     * g_broker_lock; drained by flush nodes on the reactor thread. */
    char **pending;
    size_t pending_count;
    size_t pending_cap;
    size_t pending_bytes;
    bool flush_pending;
    cwist_reactor_timer_t init_timer;
    cwist_reactor_post_t init_post;
    uint64_t init_timeout_us;
} gql_ws_conn_t;

/* Reactor-posted flush node: drains a connection's pending queue on the
 * reactor thread. Holds a conn reference until dispatched. */
typedef struct gql_ws_flush {
    cwist_reactor_post_t node;
    gql_ws_conn_t *conn;
} gql_ws_flush_t;

static pthread_mutex_t g_broker_lock = PTHREAD_MUTEX_INITIALIZER;
static gql_ws_op_t *g_broker_ops; /* all active operations, all endpoints */

void cwist_graphql_ws_set_auth_cb(cwist_graphql_ws_t *ws, cwist_graphql_ws_auth_fn cb,
                                  void *user_data) {
    if (!ws) return;
    pthread_mutex_lock(&g_broker_lock);
    ws->auth_cb = cb;
    ws->auth_user_data = user_data;
    pthread_mutex_unlock(&g_broker_lock);
}

/**
 * @brief Take a connection reference (atomic, thread-safe).
 * @param conn Connection to ref.
 */
static void gql_ws_conn_ref(gql_ws_conn_t *conn) {
    atomic_fetch_add_explicit(&conn->refs, 1, memory_order_relaxed);
}

/**
 * @brief Frees the connection state once the WS layer, the protocol layer, and all
 * in-flight flush nodes have released their references.
 */
static void gql_ws_conn_free(gql_ws_conn_t *conn) {
    for (size_t i = 0; i < conn->pending_count; i++) cwist_free(conn->pending[i]);
    cwist_free(conn->pending);
    gql_ws_endpoint_unref(conn->gws);
    cwist_free(conn);
}

/**
 * @brief Drop a connection reference; frees the connection at zero.
 *
 * Thread-safe (atomic). The last unref runs gql_ws_conn_free().
 */
static void gql_ws_conn_unref(gql_ws_conn_t *conn) {
    if (atomic_fetch_sub_explicit(&conn->refs, 1, memory_order_acq_rel) == 1)
        gql_ws_conn_free(conn);
}

/**
 * @brief Free a broker operation and everything it owns (id, field, event source).
 */
static void gql_ws_op_free(gql_ws_op_t *op) {
    cwist_free(op->id);
    cwist_free(op->field);
    cwist_free(op->alias);
    cwist_free(op->selection);
    cJSON_Delete(op->variables);
    cwist_graphql_event_source_destroy(op->src);
    cwist_free(op);
}

static void gql_ws_op_ref(gql_ws_op_t *op) {
    atomic_fetch_add_explicit(&op->refs, 1, memory_order_relaxed);
}

static void gql_ws_op_unref(gql_ws_op_t *op) {
    if (atomic_fetch_sub_explicit(&op->refs, 1, memory_order_acq_rel) == 1)
        gql_ws_op_free(op);
}

/**
 * @brief Remove @p victim from the global broker list.
 *
 * @param victim Operation to unlink. Caller must hold g_broker_lock.
 */
static void gql_ws_op_unlink(gql_ws_op_t *victim) {
    gql_ws_op_t **pp = &g_broker_ops;
    while (*pp && *pp != victim) pp = &(*pp)->next;
    if (*pp) *pp = victim->next;
    victim->active = false;
}

/**
 * @brief Unlink and drop the broker's reference to every operation of @p conn.
 *
 * @param conn Connection whose operations are purged. Caller must hold
 *        g_broker_lock.
 */
static void gql_ws_conn_purge_ops(gql_ws_conn_t *conn) {
    gql_ws_op_t *op = g_broker_ops;
    while (op) {
        gql_ws_op_t *next = op->next;
        if (op->conn == conn) {
            gql_ws_op_unlink(op);
            gql_ws_op_unref(op);
        }
        op = next;
    }
}

/* ------------------------------------------------------------------ */
/* Wire helpers (reactor thread only)                                  */
/* ------------------------------------------------------------------ */

/**
 * @brief Serialize and send a JSON message, then destroy it.
 *
 * Takes ownership of @p msg regardless of outcome. Closes the socket on
 * print or send failure.
 *
 * @param ws Socket to send on; reactor thread only.
 * @param msg cJSON message; consumed by this call.
 */
static void gql_ws_send_json(cwist_websocket_async *ws, cJSON *msg) {
    char *printed = cJSON_PrintUnformatted(msg);
    cJSON_Delete(msg);
    if (!printed) {
        cwist_websocket_async_close(ws);
        return;
    }
    if (cwist_websocket_async_send(ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)printed,
                                   strlen(printed)) != 0)
        cwist_websocket_async_close(ws);
    cwist_free(printed);
}

/**
 * @brief Send a graphql-ws `error` message {type,id,payload:[{message}]}.
 *
 * Closes the socket if the message cannot be built.
 *
 * @param ws Socket to send on; reactor thread only.
 * @param id Operation id, or NULL for connection-level errors (sent as "").
 * @param message Human-readable error text.
 */
static void gql_ws_send_error(cwist_websocket_async *ws, const char *id, const char *message) {
    cJSON *err = cJSON_CreateObject();
    cJSON *payload = cJSON_CreateArray();
    cJSON *entry = cJSON_CreateObject();
    if (!err || !payload || !entry) {
        cJSON_Delete(err);
        cJSON_Delete(payload);
        cJSON_Delete(entry);
        cwist_websocket_async_close(ws);
        return;
    }
    if (!cJSON_AddStringToObject(err, "type", "error") ||
        !cJSON_AddStringToObject(err, "id", id ? id : "") ||
        !cJSON_AddStringToObject(entry, "message", message)) {
        cJSON_Delete(err);
        cJSON_Delete(payload);
        cJSON_Delete(entry);
        cwist_websocket_async_close(ws);
        return;
    }
    if (!cJSON_AddItemToArray(payload, entry)) {
        cJSON_Delete(err);
        cJSON_Delete(payload);
        cJSON_Delete(entry);
        cwist_websocket_async_close(ws);
        return;
    }
    if (!cJSON_AddItemToObject(err, "payload", payload)) {
        cJSON_Delete(err);
        cJSON_Delete(payload);
        cwist_websocket_async_close(ws);
        return;
    }
    gql_ws_send_json(ws, err);
}

/* ------------------------------------------------------------------ */
/* Pending queue + flush delivery                                      */
/* ------------------------------------------------------------------ */

#define GQL_WS_MAX_PENDING_BYTES (1024u * 1024u)

/* Append a `next` message to the connection's queue (caller holds g_broker_lock). */
static bool gql_ws_pending_push(gql_ws_conn_t *conn, char *msg) {
    size_t msg_len = strlen(msg);
    if (msg_len > GQL_WS_MAX_PENDING_BYTES ||
        conn->pending_bytes > GQL_WS_MAX_PENDING_BYTES - msg_len)
        return false;
    if (conn->pending_count == conn->pending_cap) {
        size_t new_cap = conn->pending_cap ? conn->pending_cap * 2 : 8;
        char **np = (char **)cwist_alloc_array(new_cap, sizeof(char *));
        if (!np) return false;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(np);
        if (conn->pending_count > 0)
            memcpy(np, conn->pending, conn->pending_count * sizeof(char *));
        cwist_free(conn->pending);
        conn->pending = np;
        conn->pending_cap = new_cap;
    }
    conn->pending[conn->pending_count++] = msg;
    conn->pending_bytes += msg_len;
    return true;
}

/* Serialize one `next` message for @p op (malloc'd string, or NULL on OOM). */
static char *gql_ws_build_next(const gql_ws_op_t *op, const cJSON *payload) {
    char *printed = NULL;
    cJSON *msg = cJSON_CreateObject();
    cJSON *pl = cJSON_CreateObject();
    cJSON *data = cJSON_CreateObject();
    cJSON *value = op->selection ? cwist_graphql_internal_apply_selection(op->selection,
                                                                          op->variables, payload)
                                 : (payload ? cJSON_Duplicate(payload, true) : cJSON_CreateNull());
    const char *key = (op->alias && op->alias[0] != '\0') ? op->alias : op->field;
    if (!msg || !pl || !data || !value) goto out;
    if (!cJSON_AddStringToObject(msg, "type", "next") ||
        !cJSON_AddStringToObject(msg, "id", op->id))
        goto out;
    if (!cJSON_AddItemToObject(data, key, value)) goto out;
    value = NULL;
    if (!cJSON_AddItemToObject(pl, "data", data)) goto out;
    data = NULL;
    if (!cJSON_AddItemToObject(msg, "payload", pl)) goto out;
    pl = NULL;
    printed = cJSON_PrintUnformatted(msg);
out:
    cJSON_Delete(value);
    cJSON_Delete(data);
    cJSON_Delete(pl);
    cJSON_Delete(msg);
    return printed;
}

/* Runs on the reactor thread; drains the pending queue to the wire. */
static void gql_ws_flush_cb(void *ctx) {
    gql_ws_flush_t *flush = (gql_ws_flush_t *)ctx;
    gql_ws_conn_t *conn = flush->conn;
    char **msgs = NULL;
    size_t count = 0;

    pthread_mutex_lock(&g_broker_lock);
    /* Teardown runs on this same thread, so conn->ws is stable here: once
     * dead, the socket is gone and the queue was already freed. A NULL ws
     * (attach still finalizing) leaves the queue for a later flush. */
    if (!conn->dead && conn->ws && conn->pending_count > 0) {
        count = conn->pending_count;
        msgs = (char **)cwist_alloc_array(count, sizeof(char *));
        if (msgs) {
            memcpy(msgs, conn->pending, count * sizeof(char *));
            conn->pending_count = 0;
            conn->pending_bytes = 0;
        } else {
            count = 0; /* OOM: leave queued for the next flush */
        }
    }
    conn->flush_pending = false;
    pthread_mutex_unlock(&g_broker_lock);

    for (size_t i = 0; i < count; i++) {
        if (cwist_websocket_async_send(conn->ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)msgs[i],
                                       strlen(msgs[i])) != 0) {
            cwist_websocket_async_close(conn->ws);
        }
        cwist_free(msgs[i]);
    }
    cwist_free(msgs);

    gql_ws_conn_unref(conn);
    cwist_free(flush);
}

/* Queue a flush node for @p conn; takes a reference released by the callback. */
static void gql_ws_post_flush(gql_ws_conn_t *conn) {
    pthread_mutex_lock(&g_broker_lock);
    if (conn->flush_pending) {
        pthread_mutex_unlock(&g_broker_lock);
        return;
    }
    conn->flush_pending = true;
    pthread_mutex_unlock(&g_broker_lock);

    gql_ws_flush_t *flush = (gql_ws_flush_t *)cwist_alloc(sizeof(*flush));
    if (!flush) {
        pthread_mutex_lock(&g_broker_lock);
        conn->flush_pending = false;
        pthread_mutex_unlock(&g_broker_lock);
        return;
    }
    /* Disown before handing off to the reactor thread so a publishing thread's
     * full-GC exit sweep does not free @p flush before gql_ws_flush_cb() runs. */
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(flush);
    flush->conn = conn;
    flush->node.cb = gql_ws_flush_cb;
    flush->node.ctx = flush;
    gql_ws_conn_ref(conn);
    if (!cwist_reactor_post(conn->reactor, &flush->node)) {
        pthread_mutex_lock(&g_broker_lock);
        conn->flush_pending = false;
        pthread_mutex_unlock(&g_broker_lock);
        gql_ws_conn_unref(conn);
        cwist_free(flush);
    }
}

size_t cwist_graphql_publish(const char *topic, const cJSON *payload) {
    if (!topic || topic[0] == '\0') return 0;

    gql_ws_op_t **ops = NULL;
    size_t op_count = 0, op_cap = 0;

    pthread_mutex_lock(&g_broker_lock);
    for (gql_ws_op_t *op = g_broker_ops; op; op = op->next) {
        if (!op->active || op->conn->dead || !gql_src_has_topic(op->src, topic)) continue;
        if (op_count == op_cap) {
            size_t new_cap = op_cap ? op_cap * 2 : 8;
            gql_ws_op_t **no = (gql_ws_op_t **)cwist_alloc_array(new_cap, sizeof(*no));
            if (!no) break;
            if (op_count > 0) memcpy(no, ops, op_count * sizeof(*no));
            cwist_free(ops);
            ops = no;
            op_cap = new_cap;
        }
        gql_ws_op_ref(op);
        gql_ws_conn_ref(op->conn);
        ops[op_count++] = op;
    }
    pthread_mutex_unlock(&g_broker_lock);

    if (op_count == 0) return 0;

    char **msgs = (char **)cwist_alloc_array(op_count, sizeof(*msgs));
    if (msgs) {
        for (size_t i = 0; i < op_count; i++) {
            msgs[i] = gql_ws_build_next(ops[i], payload);
        }
    }

    gql_ws_conn_t **conns = NULL;
    size_t conn_count = 0, conn_cap = 0;
    size_t delivered = 0;

    if (msgs) {
        pthread_mutex_lock(&g_broker_lock);
        for (size_t i = 0; i < op_count; i++) {
            gql_ws_op_t *op = ops[i];
            char *msg = msgs[i];
            msgs[i] = NULL;
            if (!msg) continue;
            if (!op->active || op->conn->dead || !gql_ws_pending_push(op->conn, msg)) {
                cwist_free(msg);
                continue;
            }
            delivered++;
            bool seen = false;
            for (size_t j = 0; j < conn_count; j++) {
                if (conns[j] == op->conn) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                if (conn_count == conn_cap) {
                    size_t new_cap = conn_cap ? conn_cap * 2 : 4;
                    gql_ws_conn_t **nc =
                        (gql_ws_conn_t **)cwist_alloc_array(new_cap, sizeof(*nc));
                    if (!nc) continue; /* queue stays; drained by an earlier flush */
                    if (conn_count > 0) memcpy(nc, conns, conn_count * sizeof(*nc));
                    cwist_free(conns);
                    conns = nc;
                    conn_cap = new_cap;
                }
                conns[conn_count] = op->conn;
                gql_ws_conn_ref(op->conn);
                conn_count++;
            }
        }
        pthread_mutex_unlock(&g_broker_lock);
    }

    for (size_t i = 0; i < op_count; i++) {
        gql_ws_conn_t *c = ops[i]->conn;
        gql_ws_op_unref(ops[i]);
        gql_ws_conn_unref(c);
    }
    cwist_free(msgs);
    cwist_free(ops);

    for (size_t i = 0; i < conn_count; i++) {
        gql_ws_post_flush(conns[i]); /* adopts the reference */
        gql_ws_conn_unref(conns[i]); /* release the publish-side reference */
    }
    cwist_free(conns);
    return delivered;
}

/* ------------------------------------------------------------------ */
/* Protocol handling (reactor thread only)                             */
/* ------------------------------------------------------------------ */

static void gql_ws_handle_subscribe(cwist_websocket_async *ws, gql_ws_conn_t *conn,
                                    const cJSON *msg) {
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(msg, "id");
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(msg, "payload");
    const cJSON *query =
        cJSON_IsObject(payload) ? cJSON_GetObjectItemCaseSensitive(payload, "query") : NULL;
    const cJSON *operation_name =
        cJSON_IsObject(payload) ? cJSON_GetObjectItemCaseSensitive(payload, "operationName") : NULL;
    const cJSON *variables =
        cJSON_IsObject(payload) ? cJSON_GetObjectItemCaseSensitive(payload, "variables") : NULL;
    const cJSON *extensions =
        cJSON_IsObject(payload) ? cJSON_GetObjectItemCaseSensitive(payload, "extensions") : NULL;
    if (!cJSON_IsString(id) || !id->valuestring || id->valuestring[0] == '\0' ||
        !cJSON_IsString(query) || !query->valuestring ||
        (operation_name && !cJSON_IsNull(operation_name) && !cJSON_IsString(operation_name)) ||
        (variables && !cJSON_IsNull(variables) && !cJSON_IsObject(variables)) ||
        (extensions && !cJSON_IsNull(extensions) && !cJSON_IsObject(extensions))) {
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_BAD_REQUEST);
        return;
    }
    const char *op_id = id->valuestring;
    if (strnlen(op_id, CWIST_GQL_WS_MAX_ID_LEN + 1) > CWIST_GQL_WS_MAX_ID_LEN) {
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_BAD_REQUEST);
        return;
    }
    if (strlen(query->valuestring) > CWIST_GRAPHQL_MAX_QUERY_SIZE) {
        gql_ws_send_error(ws, op_id, "Subscription query exceeds the size limit");
        return;
    }

    pthread_mutex_lock(&g_broker_lock);
    if (conn->dead) {
        pthread_mutex_unlock(&g_broker_lock);
        return;
    }
    bool duplicate = false;
    size_t conn_ops = 0;
    for (gql_ws_op_t *op = g_broker_ops; op; op = op->next) {
        if (op->conn != conn) continue;
        conn_ops++;
        if (strcmp(op->id, op_id) == 0) {
            duplicate = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_broker_lock);
    if (duplicate) {
        /* graphql-ws: a duplicate subscriber id is a connection-level
         * violation, not an operation-level one. */
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_DUPLICATE_ID);
        return;
    }
    /* Only this connection's reactor thread adds operations for it, so the
     * count cannot grow between this check and the insert below. */
    size_t max_ops = atomic_load_explicit(&conn->gws->max_ops, memory_order_relaxed);
    if (max_ops && conn_ops >= max_ops) {
        gql_ws_send_error(ws, op_id, "Too many subscriptions on this connection");
        return;
    }

    char field[128];
    char alias[128];
    cJSON *args = NULL;
    char *selection = NULL;
    const char *op_name =
        cJSON_IsString(operation_name) ? operation_name->valuestring : NULL;
    if (!cwist_graphql_internal_parse_subscription(query->valuestring, op_name, variables, field,
                                                   sizeof(field), alias, sizeof(alias), &args,
                                                   &selection)) {
        gql_ws_send_error(ws, op_id, "Expected a 'subscription' operation with one root field");
        return;
    }

    gql_sub_field_t *sf = NULL;
    for (gql_sub_field_t *f = conn->gws->subs; f; f = f->next) {
        if (strcmp(f->name, field) == 0) {
            sf = f;
            break;
        }
    }
    if (!sf) {
        cJSON_Delete(args);
        cwist_free(selection);
        char buf[192];
        snprintf(buf, sizeof(buf), "Cannot subscribe field '%s' on schema", field);
        gql_ws_send_error(ws, op_id, buf);
        return;
    }

    cwist_graphql_event_source_t *src = sf->fn(args, variables, sf->ctx);
    cJSON_Delete(args);
    pthread_mutex_lock(&g_broker_lock);
    bool dead_after_resolver = conn->dead;
    pthread_mutex_unlock(&g_broker_lock);
    if (dead_after_resolver) {
        cwist_free(selection);
        cwist_graphql_event_source_destroy(src);
        return;
    }
    if (!src) {
        cwist_free(selection);
        gql_ws_send_error(ws, op_id, "Subscription resolver rejected the operation");
        return;
    }

    gql_ws_op_t *op = (gql_ws_op_t *)cwist_alloc(sizeof(*op));
    if (!op) {
        cwist_free(selection);
        cwist_graphql_event_source_destroy(src);
        gql_ws_send_error(ws, op_id, "Out of memory");
        return;
    }
    op->id = cwist_strdup(op_id);
    op->field = cwist_strdup(field);
    op->alias = cwist_strdup(alias[0] ? alias : field);
    op->selection = selection;
    op->variables = variables ? cJSON_Duplicate(variables, true) : NULL;
    if (!op->id || !op->field || !op->alias || (variables && !op->variables)) {
        cwist_free(op->id);
        cwist_free(op->field);
        cwist_free(op->alias);
        cwist_free(op->selection);
        cJSON_Delete(op->variables);
        cwist_free(op);
        cwist_graphql_event_source_destroy(src);
        gql_ws_send_error(ws, op_id, "Out of memory");
        return;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(op);
        cwist_gc_scope_disown(op->id);
        cwist_gc_scope_disown(op->field);
        cwist_gc_scope_disown(op->alias);
        if (op->selection) cwist_gc_scope_disown(op->selection);
    }
    op->src = src;
    op->conn = conn;
    atomic_init(&op->refs, 1);
    op->active = true;

    pthread_mutex_lock(&g_broker_lock);
    if (conn->dead) {
        pthread_mutex_unlock(&g_broker_lock);
        gql_ws_op_free(op);
        return;
    }
    op->next = g_broker_ops;
    g_broker_ops = op;
    pthread_mutex_unlock(&g_broker_lock);
}

static bool gql_ws_optional_record_valid(const cJSON *msg) {
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(msg, "payload");
    return !payload || cJSON_IsNull(payload) || cJSON_IsObject(payload);
}

static bool gql_ws_json_add_escaped_len(const char *s, size_t *bytes, size_t limit) {
    if (!s) return true;
    if (*bytes >= limit || limit - *bytes < 2) return false;
    *bytes += 2; /* surrounding quotes */
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        size_t add = 1;
        if (*p == '"' || *p == '\\' || *p == '\b' || *p == '\f' ||
            *p == '\n' || *p == '\r' || *p == '\t') {
            add = 2;
        } else if (*p < 0x20) {
            add = 6; /* \u00xx */
        }
        if (limit - *bytes < add) return false;
        *bytes += add;
    }
    return true;
}

static bool gql_ws_check_ping_payload(const cJSON *node, unsigned int depth, size_t *nodes,
                                      size_t *bytes) {
    if (!node) return true;
    if (depth > GQL_WS_PING_MAX_DEPTH) return false;
    if (*nodes >= GQL_WS_PING_MAX_NODES) return false;
    (*nodes)++;

    if (depth > 0 && node->string) {
        if (!gql_ws_json_add_escaped_len(node->string, bytes, GQL_WS_PING_MAX_BYTES)) return false;
        if (*bytes >= GQL_WS_PING_MAX_BYTES) return false;
        (*bytes)++; /* ':' */
    }
    if (depth > 0 && node->next) {
        if (*bytes >= GQL_WS_PING_MAX_BYTES) return false;
        (*bytes)++; /* ',' */
    }

    if (cJSON_IsString(node)) {
        if (!gql_ws_json_add_escaped_len(node->valuestring, bytes, GQL_WS_PING_MAX_BYTES))
            return false;
    } else if (cJSON_IsNumber(node)) {
        if (GQL_WS_PING_MAX_BYTES - *bytes < 24) return false;
        *bytes += 24;
    } else if (cJSON_IsBool(node)) {
        size_t add = cJSON_IsTrue(node) ? 4 : 5;
        if (GQL_WS_PING_MAX_BYTES - *bytes < add) return false;
        *bytes += add;
    } else if (cJSON_IsNull(node)) {
        if (GQL_WS_PING_MAX_BYTES - *bytes < 4) return false;
        *bytes += 4;
    } else if (cJSON_IsObject(node) || cJSON_IsArray(node)) {
        if (GQL_WS_PING_MAX_BYTES - *bytes < 2) return false;
        *bytes += 2;
        for (const cJSON *child = node->child; child; child = child->next) {
            if (!gql_ws_check_ping_payload(child, depth + 1, nodes, bytes)) return false;
        }
    } else {
        return false;
    }
    return true;
}

static void gql_ws_handle_keepalive(cwist_websocket_async *ws, const cJSON *msg, bool ping) {
    if (!gql_ws_optional_record_valid(msg)) {
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_BAD_REQUEST);
        return;
    }
    if (!ping) return;

    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(msg, "payload");
    if (payload) {
        size_t nodes = 0;
        size_t bytes = 0;
        if (!gql_ws_check_ping_payload(payload, 0, &nodes, &bytes)) {
            cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_BAD_REQUEST);
            return;
        }
    }

    cJSON *pong = cJSON_CreateObject();
    if (!pong) {
        cwist_websocket_async_close(ws);
        return;
    }
    if (!cJSON_AddStringToObject(pong, "type", "pong")) {
        cJSON_Delete(pong);
        cwist_websocket_async_close(ws);
        return;
    }
    if (payload) {
        cJSON *copy = cJSON_Duplicate(payload, true);
        if (!copy || !cJSON_AddItemToObject(pong, "payload", copy)) {
            cJSON_Delete(copy);
            cJSON_Delete(pong);
            cwist_websocket_async_close(ws);
            return;
        }
    }
    char *printed = cJSON_PrintUnformatted(pong);
    cJSON_Delete(pong);
    if (!printed) {
        cwist_websocket_async_close(ws);
        return;
    }
    size_t printed_len = strlen(printed);
    if (printed_len > GQL_WS_PING_MAX_BYTES) {
        cwist_free(printed);
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_BAD_REQUEST);
        return;
    }
    if (cwist_websocket_async_send(ws, CWIST_WS_FRAME_TEXT, (const uint8_t *)printed,
                                   printed_len) != 0)
        cwist_websocket_async_close(ws);
    cwist_free(printed);
}

static void gql_ws_dispatch(cwist_websocket_async *ws, gql_ws_conn_t *conn, cJSON *msg) {
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(msg, "type");
    if (!cJSON_IsString(type) || !type->valuestring) {
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_BAD_REQUEST);
        return;
    }
    const char *t = type->valuestring;

    if (strcmp(t, "ping") == 0 || strcmp(t, "pong") == 0) {
        gql_ws_handle_keepalive(ws, msg, strcmp(t, "ping") == 0);
        return;
    }

    if (!conn->init_done) {
        if (strcmp(t, "connection_init") == 0) {
            if (!gql_ws_optional_record_valid(msg)) {
                cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_BAD_REQUEST);
                return;
            }
            pthread_mutex_lock(&g_broker_lock);
            cwist_graphql_ws_auth_fn auth_cb = conn->gws->auth_cb;
            void *auth_user_data = conn->gws->auth_user_data;
            pthread_mutex_unlock(&g_broker_lock);
            if (auth_cb) {
                const cJSON *params = cJSON_GetObjectItemCaseSensitive(msg, "payload");
                if (params && cJSON_IsNull(params)) params = NULL;
                if (!auth_cb(params, auth_user_data)) {
                    cwist_reactor_timer_cancel(conn->reactor, &conn->init_timer);
                    cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_UNAUTHORIZED);
                    return;
                }
            }
            cwist_reactor_timer_cancel(conn->reactor, &conn->init_timer);
            conn->init_done = true;
            cJSON *ack = cJSON_CreateObject();
            if (!ack) {
                cwist_websocket_async_close(ws);
                return;
            }
            if (!cJSON_AddStringToObject(ack, "type", "connection_ack")) {
                cJSON_Delete(ack);
                cwist_websocket_async_close(ws);
                return;
            }
            gql_ws_send_json(ws, ack);
        } else {
            cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_UNAUTHORIZED);
        }
        return;
    }
    if (strcmp(t, "connection_init") == 0) {
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_TOO_MANY_INIT);
    } else if (strcmp(t, "subscribe") == 0) {
        gql_ws_handle_subscribe(ws, conn, msg);
    } else if (strcmp(t, "complete") == 0) {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(msg, "id");
        if (!cJSON_IsString(id) || !id->valuestring) {
            cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_BAD_REQUEST);
            return;
        }
        pthread_mutex_lock(&g_broker_lock);
        for (gql_ws_op_t *op = g_broker_ops; op; op = op->next) {
            if (op->conn == conn && strcmp(op->id, id->valuestring) == 0) {
                gql_ws_op_unlink(op);
                gql_ws_op_unref(op);
                break;
            }
        }
        pthread_mutex_unlock(&g_broker_lock);
        /* A client `complete` gets no response; the operation is simply gone. */
    } else {
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_BAD_REQUEST);
    }
}

/* ------------------------------------------------------------------ */
/* Connection lifecycle                                                */
/* ------------------------------------------------------------------ */

static void gql_ws_init_timeout(void *ctx) {
    gql_ws_conn_t *conn = ctx;
    pthread_mutex_lock(&g_broker_lock);
    bool dead = conn->dead;
    cwist_websocket_async *ws = conn->ws;
    pthread_mutex_unlock(&g_broker_lock);
    if (!dead && !conn->init_done && ws)
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_INIT_TIMEOUT);
}

static void gql_ws_arm_init_timeout(void *ctx) {
    gql_ws_conn_t *conn = ctx;
    pthread_mutex_lock(&g_broker_lock);
    bool dead = conn->dead;
    cwist_websocket_async *ws = conn->ws;
    pthread_mutex_unlock(&g_broker_lock);
    if (!dead && !conn->init_done && ws &&
        !cwist_reactor_timer_arm(conn->reactor, &conn->init_timer, conn->init_timeout_us))
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_INIT_TIMEOUT);
    gql_ws_conn_unref(conn);
}

static gql_ws_conn_t *gql_ws_conn_create(cwist_graphql_ws_t *gws, cwist_reactor_t *reactor) {
    gql_ws_conn_t *conn = (gql_ws_conn_t *)cwist_alloc(sizeof(*conn));
    if (!conn) return NULL;
    /* Connection state may be allocated on an attaching thread and outlive it
     * on the reactor thread until gql_ws_conn_unref() drops the last ref. */
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(conn);
    gql_ws_endpoint_ref(gws);
    conn->gws = gws;
    conn->ws = NULL;
    conn->reactor = reactor;
    atomic_init(&conn->refs, 1); /* owned by the protocol layer until teardown */
    conn->init_done = false;
    conn->dead = false;
    conn->pending = NULL;
    conn->pending_count = 0;
    conn->pending_cap = 0;
    conn->pending_bytes = 0;
    conn->flush_pending = false;
    cwist_reactor_timer_init(&conn->init_timer, gql_ws_init_timeout, conn);
    return conn;
}

/* Shared by on_close (teardown) and the attach-failure path: mark dead, purge
 * broker operations and the pending queue, release the protocol reference.
 * Posted callbacks still in flight keep the state alive and no-op on dispatch. */
static void gql_ws_conn_dispose(gql_ws_conn_t *conn) {
    cwist_reactor_timer_cancel(conn->reactor, &conn->init_timer);
    pthread_mutex_lock(&g_broker_lock);
    conn->dead = true;
    conn->ws = NULL;
    gql_ws_conn_purge_ops(conn);
    for (size_t i = 0; i < conn->pending_count; i++) cwist_free(conn->pending[i]);
    conn->pending_count = 0;
    conn->pending_bytes = 0;
    pthread_mutex_unlock(&g_broker_lock);
    gql_ws_conn_unref(conn);
}

/* WS layer teardown hook (reactor thread). */
static void gql_ws_on_close(cwist_websocket_async *ws, void *user_data) {
    (void)ws;
    gql_ws_conn_dispose((gql_ws_conn_t *)user_data);
}

static void gql_ws_on_message(cwist_websocket_async *ws, cwist_ws_frame *frame, void *user_data) {
    gql_ws_conn_t *conn = (gql_ws_conn_t *)user_data;
    if (frame->opcode == CWIST_WS_FRAME_PING || frame->opcode == CWIST_WS_FRAME_PONG) {
        cwist_websocket_frame_destroy(frame);
        return;
    }
    if (frame->opcode != CWIST_WS_FRAME_TEXT) {
        cwist_websocket_frame_destroy(frame);
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_BAD_REQUEST);
        return;
    }
    if (frame->payload_len > 0 && (strlen((const char *)frame->payload) != frame->payload_len ||
                                   cwist_json_has_nul_escape((const char *)frame->payload))) {
        cwist_websocket_frame_destroy(frame);
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_BAD_REQUEST);
        return;
    }
    const char *json = (const char *)frame->payload;
    cJSON *msg = cJSON_ParseWithLengthOpts(json, frame->payload_len + 1, NULL, true);
    cwist_websocket_frame_destroy(frame);
    if (!cJSON_IsObject(msg) || cwist_graphql_internal_has_duplicate_keys(msg)) {
        cJSON_Delete(msg);
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_BAD_REQUEST);
        return;
    }
    gql_ws_conn_ref(conn);
    gql_ws_dispatch(ws, conn, msg);
    gql_ws_conn_unref(conn);
    cJSON_Delete(msg);
}

bool cwist_graphql_ws_attach_ex(cwist_graphql_ws_t *gws, int fd, cwist_reactor_t *reactor,
                                const uint8_t *initial, size_t initial_len,
                                uint64_t init_timeout_ms) {
    if (!gws || fd < 0 || !reactor) {
        if (fd >= 0) cwist_ws_internal_forget_upgrade(fd);
        return false;
    }

    gql_ws_conn_t *conn = gql_ws_conn_create(gws, reactor);
    if (!conn) {
        cwist_ws_internal_forget_upgrade(fd); /* #1507 */
        close(fd);
        return false;
    }

    /* Initialize post/timeout fields and hold an attach-side ref before the
     * socket becomes visible to the reactor thread (which may immediately
     * handle EOF/CLOSE and drop the protocol ref). */
    conn->init_timeout_us = init_timeout_ms * 1000;
    conn->init_post.cb = gql_ws_arm_init_timeout;
    conn->init_post.ctx = conn;
    gql_ws_conn_ref(conn);

    /* on_close releases the protocol state at teardown. */
    cwist_websocket_async *ws = cwist_websocket_async_attach_ex(
        fd, reactor, gql_ws_on_message, gql_ws_on_close, conn, initial, initial_len);
    if (!ws) {
        /* Attach failed after any inline initial-bytes delivery; no on_close
         * will ever run, so clean up here. */
        gql_ws_conn_dispose(conn);
        gql_ws_conn_unref(conn);
        return false;
    }

    pthread_mutex_lock(&g_broker_lock);
    bool alive = !conn->dead;
    if (alive) conn->ws = ws;
    pthread_mutex_unlock(&g_broker_lock);

    if (alive && init_timeout_ms > 0) {
        gql_ws_conn_ref(conn);
        if (!cwist_reactor_post(reactor, &conn->init_post)) {
            /* Do not touch ws from a non-reactor thread; the reactor owns ws
             * and may already have freed it. */
            gql_ws_conn_unref(conn);
        }
    }

    /* Drain anything queued by inline initial-bytes delivery. */
    if (alive) gql_ws_post_flush(conn);
    gql_ws_conn_unref(conn);
    return true;
}

/* ------------------------------------------------------------------ */
/* Application route                                                   */
/* ------------------------------------------------------------------ */

/* Context of one registration. A fresh one per cwist_app_graphql_ws() call,
 * so that registering the same endpoint on the same path again replaces
 * (and releases) the old context instead of being taken for the same one. */
typedef struct gql_ws_route {
    cwist_graphql_ws_t *gws; /* holds a reference */
} gql_ws_route_t;

/* The route's callbacks all receive the registration; the per-connection
 * state hangs off the WebSocket connection. on_open runs on the reactor
 * thread before the first message, so the state exists for every message. */
static void gql_ws_route_open(cwist_websocket_async *ws, void *user_data) {
    cwist_graphql_ws_t *gws = ((gql_ws_route_t *)user_data)->gws;
    gql_ws_conn_t *conn = gql_ws_conn_create(gws, cwist_ws_internal_async_reactor(ws));
    if (!conn) {
        /* 1011: the server cannot serve this connection. */
        cwist_websocket_async_close_code(ws, 1011);
        return;
    }
    pthread_mutex_lock(&g_broker_lock);
    conn->ws = ws;
    pthread_mutex_unlock(&g_broker_lock);
    cwist_ws_internal_async_set_protocol_data(ws, conn);
    /* Already on the run thread: arm the connection_init timer directly. */
    conn->init_timeout_us = (uint64_t)GQL_WS_INIT_TIMEOUT_MS * 1000;
    if (!cwist_reactor_timer_arm(conn->reactor, &conn->init_timer, conn->init_timeout_us))
        cwist_websocket_async_close_code(ws, GQL_WS_CLOSE_INIT_TIMEOUT);
}

static void gql_ws_route_message(cwist_websocket_async *ws, cwist_ws_frame *frame,
                                 void *user_data) {
    (void)user_data;
    gql_ws_conn_t *conn = (gql_ws_conn_t *)cwist_ws_internal_async_protocol_data(ws);
    if (!conn) {
        /* on_open could not create the state and is closing the connection. */
        cwist_websocket_frame_destroy(frame);
        return;
    }
    gql_ws_on_message(ws, frame, conn);
}

static void gql_ws_route_close(cwist_websocket_async *ws, void *user_data) {
    (void)user_data;
    gql_ws_conn_t *conn = (gql_ws_conn_t *)cwist_ws_internal_async_protocol_data(ws);
    if (!conn) return;
    cwist_ws_internal_async_set_protocol_data(ws, NULL);
    gql_ws_conn_dispose(conn);
}

/* Releases the registration and the reference it holds on its endpoint. */
static void gql_ws_route_release(void *user_ctx) {
    gql_ws_route_t *route = (gql_ws_route_t *)user_ctx;
    gql_ws_endpoint_unref(route->gws);
    cwist_free(route);
}

cwist_error_t cwist_app_graphql_ws(cwist_app *app, const char *path, cwist_graphql_ws_t *gws) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    if (!app || !path || !gws) return err;
    /* The route keeps the endpoint alive until it is replaced or its app is
     * destroyed; a failed registration drops the reference again. */
    gql_ws_route_t *route = (gql_ws_route_t *)cwist_alloc(sizeof(*route));
    if (!route) return err;
    /* It lives until the route is replaced or the app destroyed, not for
     * the unit of work that registers it. */
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(route);
    gql_ws_endpoint_ref(gws);
    route->gws = gws;
    if (cwist_app_internal_ws_async_proto(app, path, gql_ws_route_message, gql_ws_route_open,
                                          gql_ws_route_close, route, gql_ws_route_release,
                                          "graphql-transport-ws"))
        err.error.err_i16 = 0;
    return err;
}

bool cwist_graphql_ws_attach(cwist_graphql_ws_t *gws, int fd, cwist_reactor_t *reactor,
                             const uint8_t *initial, size_t initial_len) {
    return cwist_graphql_ws_attach_ex(gws, fd, reactor, initial, initial_len,
                                      GQL_WS_INIT_TIMEOUT_MS);
}
