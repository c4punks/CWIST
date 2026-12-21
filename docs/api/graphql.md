# GraphQL and Subscriptions API

*Headers:* `<cwist/net/graphql/graphql.h>`, `<cwist/net/graphql/graphql_ws.h>`

GraphQL query and mutation execution engine plus `graphql-transport-ws` WebSocket subscriptions backed by an in-process thread-safe pub/sub broker.

## Queries and Mutations

*Header:* `<cwist/net/graphql/graphql.h>`

### Limits and Types

| Constant | Value | Meaning |
|---|---|---|
| `CWIST_GRAPHQL_MAX_QUERY_SIZE` | `65536` | Maximum GraphQL query length (64 KiB) |
| `CWIST_GRAPHQL_MAX_FIELDS` | `128` | Maximum fields per selection |
| `CWIST_GRAPHQL_MAX_DEPTH` | `16` | Maximum query nesting depth |

```c
typedef struct cwist_graphql_schema cwist_graphql_schema_t;
typedef cJSON *(*cwist_graphql_resolver_fn)(const cJSON *args, const cJSON *variables, void *ctx);
```
`cwist_graphql_resolver_fn` receives borrowed `args` and `variables` `cJSON` objects (or `NULL` if absent) and returns a newly allocated `cJSON *` value whose ownership transfers to CWIST on success.

### Schema and Execution Functions
```c
cwist_graphql_schema_t *cwist_graphql_schema_create(void);
void cwist_graphql_schema_destroy(cwist_graphql_schema_t *schema);
bool cwist_graphql_add_query(cwist_graphql_schema_t *schema, const char *field,
                             cwist_graphql_resolver_fn resolver, void *ctx);
bool cwist_graphql_add_mutation(cwist_graphql_schema_t *schema, const char *field,
                                cwist_graphql_resolver_fn resolver, void *ctx);
cwist_error_t cwist_graphql_execute(cwist_graphql_schema_t *schema, const char *request_json,
                                    cwist_sstring **out_json);
bool cwist_graphql_parse_subscription(const char *query, const cJSON *variables, char *field_out,
                                      size_t field_cap, cJSON **args_out);
void cwist_graphql_serve(cwist_graphql_schema_t *schema, cwist_http_request *req,
                         cwist_http_response *res);
```
`cwist_graphql_add_query()` and `cwist_graphql_add_mutation()` register or replace top-level field resolvers. `cwist_graphql_execute()` executes a JSON request body containing `query` and optional `operationName` / `variables`, writing the serialized response into `*out_json`. `cwist_graphql_parse_subscription()` extracts the root field name and parsed arguments of a `subscription` operation (`args_out` receives a caller-owned `cJSON` object or `NULL`). `cwist_graphql_serve()` adapts a schema to a CWIST HTTP POST handler supporting `application/json` and GraphQL request bodies.

## Subscriptions (`graphql-transport-ws`)

*Header:* `<cwist/net/graphql/graphql_ws.h>`

Implements the `graphql-transport-ws` WebSocket subprotocol (`connection_init` -> `connection_ack`, `subscribe` -> `next` / `complete` / `error`, `ping` / `pong`) on top of the non-blocking reactor WebSocket path (`C1M` mode).

### Constants and Types
```c
#define CWIST_GRAPHQL_WS_DEFAULT_MAX_OPERATIONS 100

typedef struct cwist_graphql_ws cwist_graphql_ws_t;
typedef struct cwist_graphql_event_source cwist_graphql_event_source_t;

typedef cwist_graphql_event_source_t *(*cwist_graphql_subscribe_fn)(const cJSON *args,
                                                                    const cJSON *variables,
                                                                    void *ctx);
typedef bool (*cwist_graphql_ws_auth_fn)(const cJSON *connection_params, void *user_data);
```
A subscription resolver runs on the reactor thread when `subscribe` arrives. Returning `NULL` rejects the operation with a GraphQL `error` message. `cwist_graphql_ws_auth_fn` runs during `connection_init` with the `payload` JSON object (`connection_params`, may be `NULL`); returning `true` sends `connection_ack` and returning `false` closes the connection with code `4401`.

### Endpoint Lifecycle and Registration
```c
cwist_graphql_ws_t *cwist_graphql_ws_create(cwist_graphql_schema_t *schema);
void cwist_graphql_ws_destroy(cwist_graphql_ws_t *gws);
void cwist_graphql_ws_set_auth_cb(cwist_graphql_ws_t *ws, cwist_graphql_ws_auth_fn cb,
                                  void *user_data);
void cwist_graphql_ws_set_max_operations(cwist_graphql_ws_t *gws, size_t max);
bool cwist_graphql_ws_add_subscription(cwist_graphql_ws_t *gws, const char *field,
                                       cwist_graphql_subscribe_fn subscribe_fn, void *ctx);
cwist_error_t cwist_app_graphql_ws(struct cwist_app *app, const char *path,
                                   cwist_graphql_ws_t *gws);
```
`cwist_graphql_ws_create()` binds an endpoint to `schema` (not owned; `schema` must outlive the endpoint and all active connections). `cwist_graphql_ws_set_auth_cb()` registers an authentication callback invoked on `connection_init` (passing `NULL` disables custom authentication). `cwist_graphql_ws_set_max_operations()` limits concurrent subscriptions per connection (default `100`; `0` disables the limit). `cwist_app_graphql_ws()` registers a `GET` WebSocket route on `app` in reactor (`C1M`) mode (returns `501` in classic mode, `400` if `graphql-transport-ws` is not offered, closes with `4408` if `connection_init` does not complete within 5 seconds). The route and each connection hold internal references to `gws`, so the caller may release its own reference with `cwist_graphql_ws_destroy()` after registering.

### Low-Level Upgrade and Reactor Attach
```c
bool cwist_graphql_ws_upgrade_response(cwist_http_request *req, cwist_http_response *res);
bool cwist_graphql_ws_upgrade_response_ex(cwist_http_request *req, cwist_http_response *res,
                                          const char *const *allowed_origins,
                                          size_t origin_count);
bool cwist_graphql_ws_upgrade(cwist_http_request *req, int client_fd);
bool cwist_graphql_ws_upgrade_ex(cwist_http_request *req, int client_fd,
                                 const char *const *allowed_origins, size_t origin_count);
bool cwist_graphql_ws_attach(cwist_graphql_ws_t *gws, int fd, cwist_reactor_t *reactor,
                             const uint8_t *initial, size_t initial_len);
bool cwist_graphql_ws_attach_ex(cwist_graphql_ws_t *gws, int fd, cwist_reactor_t *reactor,
                                const uint8_t *initial, size_t initial_len,
                                uint64_t init_timeout_ms);
```
`cwist_graphql_ws_upgrade_response()` and `cwist_graphql_ws_upgrade()` enforce `graphql-transport-ws` negotiation and WebSocket Origin policy (returning `403` on rejected Origin); the `_ex` variants accept an explicit allow-list. `cwist_graphql_ws_attach()` transfers `fd` to `reactor` with a 5000 ms `connection_init` timeout (`cwist_graphql_ws_attach_ex()` accepts a custom timeout where `0` disables the timer). On failure, `fd` is closed and `false` is returned.

### Event Sources and Broker Publishing
```c
cwist_graphql_event_source_t *cwist_graphql_event_source_create(void);
bool cwist_graphql_event_source_add_topic(cwist_graphql_event_source_t *src, const char *topic);
void cwist_graphql_event_source_destroy(cwist_graphql_event_source_t *src);
size_t cwist_graphql_publish(const char *topic, const cJSON *payload);
```
A subscription resolver allocates a `cwist_graphql_event_source_t`, adds one or more topics via `cwist_graphql_event_source_add_topic()`, and returns it (the endpoint destroys it automatically when the subscription ends). `cwist_graphql_publish()` is thread-safe and delivers `payload` (borrowed, or `NULL` for JSON `null`) to all matching subscriptions in the calling process on their owning reactor threads, returning the number of queued `next` messages.

## Example

```c
#include <cwist/net/graphql/graphql.h>
#include <cwist/net/graphql/graphql_ws.h>

static cJSON *resolve_hello(const cJSON *args, const cJSON *vars, void *ctx) {
    (void)args; (void)vars; (void)ctx;
    return cJSON_CreateString("hello from CWIST");
}

static cwist_graphql_event_source_t *sub_ticks(const cJSON *args, const cJSON *vars, void *ctx) {
    (void)args; (void)vars; (void)ctx;
    cwist_graphql_event_source_t *src = cwist_graphql_event_source_create();
    if (src) cwist_graphql_event_source_add_topic(src, "ticks");
    return src;
}

void register_graphql(cwist_graphql_schema_t **out_schema, cwist_graphql_ws_t **out_ws) {
    cwist_graphql_schema_t *schema = cwist_graphql_schema_create();
    cwist_graphql_add_query(schema, "hello", resolve_hello, NULL);

    cwist_graphql_ws_t *gws = cwist_graphql_ws_create(schema);
    cwist_graphql_ws_add_subscription(gws, "ticks", sub_ticks, NULL);

    *out_schema = schema;
    *out_ws = gws;
}
```
