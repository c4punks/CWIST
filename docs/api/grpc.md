# gRPC and Protobuf API

*Headers:* `<cwist/net/grpc/grpc.h>`, `<cwist/net/grpc/grpc_client.h>`, `<cwist/net/grpc/grpc_channel.h>`, `<cwist/net/grpc/protobuf.h>`

gRPC server registration, streaming and incremental framing, HTTP/2 gRPC client, load-balancing channels with gRFC A6 retry policies, and minimal Protobuf wire-format serialization helpers.

## Server and Framing

*Header:* `<cwist/net/grpc/grpc.h>`

### `cwist_grpc_status_t`
```c
typedef enum cwist_grpc_status {
    CWIST_GRPC_OK = 0,
    CWIST_GRPC_CANCELLED = 1,
    CWIST_GRPC_UNKNOWN = 2,
    CWIST_GRPC_INVALID_ARGUMENT = 3,
    CWIST_GRPC_DEADLINE_EXCEEDED = 4,
    CWIST_GRPC_NOT_FOUND = 5,
    CWIST_GRPC_ALREADY_EXISTS = 6,
    CWIST_GRPC_PERMISSION_DENIED = 7,
    CWIST_GRPC_RESOURCE_EXHAUSTED = 8,
    CWIST_GRPC_FAILED_PRECONDITION = 9,
    CWIST_GRPC_ABORTED = 10,
    CWIST_GRPC_OUT_OF_RANGE = 11,
    CWIST_GRPC_UNIMPLEMENTED = 12,
    CWIST_GRPC_INTERNAL = 13,
    CWIST_GRPC_UNAVAILABLE = 14,
    CWIST_GRPC_DATA_LOSS = 15,
    CWIST_GRPC_UNAUTHENTICATED = 16,
} cwist_grpc_status_t;
```
Standard gRPC status codes (`0` through `16`).

### Core Types and Callbacks
```c
typedef struct cwist_grpc_message {
    uint8_t compressed;
    const uint8_t *data;
    size_t len;
} cwist_grpc_message;

typedef struct cwist_grpc_stream {
    cwist_http_request *req;
    cwist_http_response *res;
    const cwist_grpc_message *messages;
    size_t message_count;
    cwist_grpc_status_t status;
    const char *status_message;
    int closed;
    int (*write_frame)(void *ctx, const uint8_t *frame, size_t frame_len, int end_stream);
    void *write_frame_ctx;
    void *session;
    int cancelled;
    uint64_t deadline_ms;
    size_t recv_pos;
    int retry_pushback_set;
    int32_t retry_pushback_ms;
} cwist_grpc_stream;

typedef struct cwist_grpc_decoder {
    uint8_t header[5];
    size_t header_len;
    uint8_t *payload;
    size_t payload_len;
    size_t payload_used;
    uint8_t compressed;
    size_t max_message_size;
} cwist_grpc_decoder;

typedef int (*cwist_grpc_message_callback)(void *ctx, const cwist_grpc_message *message);
typedef void (*cwist_grpc_unary_handler_func)(cwist_http_request *req, cwist_http_response *res,
                                              const cwist_grpc_message *message, void *user_ctx);
typedef void (*cwist_grpc_stream_handler_func)(cwist_grpc_stream *stream, void *user_ctx);
typedef void (*cwist_grpc_release_func)(void *user_ctx);
```
`cwist_grpc_message` holds a single decoded gRPC length-prefixed frame. `cwist_grpc_stream` represents an active streaming RPC on either the incremental HTTP/2 path (`session != NULL`) or buffered in-process path. `cwist_grpc_decoder` incrementally reassembles gRPC frames across arbitrarily split HTTP/2 `DATA` chunks.

### Message Encoding, Decoding, and Responses
```c
int cwist_grpc_decode_message(const void *frame, size_t frame_len, cwist_grpc_message *out);
int cwist_grpc_decode_next_message(const void *frames, size_t frames_len, size_t *offset,
                                   cwist_grpc_message *out);
int cwist_grpc_encode_message(const void *payload, size_t payload_len, uint8_t compressed,
                              uint8_t **out, size_t *out_len);
void cwist_grpc_set_response(cwist_http_response *res, cwist_grpc_status_t status,
                             const char *message, const void *payload, size_t payload_len);
void cwist_grpc_set_error(cwist_http_response *res, cwist_grpc_status_t status,
                          const char *message);
void cwist_grpc_decoder_init(cwist_grpc_decoder *decoder, size_t max_message_size);
void cwist_grpc_decoder_destroy(cwist_grpc_decoder *decoder);
int cwist_grpc_decoder_feed(cwist_grpc_decoder *decoder, const void *data, size_t len,
                            cwist_grpc_message_callback callback, void *ctx);
```
`cwist_grpc_encode_message()` allocates a 5-byte framed buffer in `*out` (free with `cwist_free()`). `cwist_grpc_decode_message()` and `cwist_grpc_decode_next_message()` decode one frame or iterate over concatenated frames without copying payloads. `cwist_grpc_set_response()` and `cwist_grpc_set_error()` populate unary response headers, body, and gRPC status trailers. `cwist_grpc_decoder_feed()` invokes `callback` for every complete frame decoded from incremental chunks.

### Stream Operations and Metadata
```c
int cwist_grpc_stream_send(cwist_grpc_stream *stream, const void *payload, size_t payload_len);
void cwist_grpc_stream_close(cwist_grpc_stream *stream, cwist_grpc_status_t status,
                             const char *message);
void cwist_grpc_stream_set_retry_pushback(cwist_grpc_stream *stream, int32_t ms);
void cwist_grpc_stream_set_writer(cwist_grpc_stream *stream,
                                  int (*write_frame)(void *, const uint8_t *, size_t, int),
                                  void *ctx);
int cwist_grpc_stream_recv(cwist_grpc_stream *stream, cwist_grpc_message *out);
int cwist_grpc_stream_cancelled(cwist_grpc_stream *stream);
uint64_t cwist_grpc_stream_deadline_remaining_ms(cwist_grpc_stream *stream);
const char *cwist_grpc_metadata_get(cwist_http_request *req, const char *key);
int cwist_grpc_metadata_get_binary(cwist_http_request *req, const char *key, uint8_t *out,
                                   size_t out_cap, size_t *out_len);
int cwist_grpc_parse_timeout(const char *value, uint64_t *out_ms);
```
`cwist_grpc_stream_recv()` blocks on the HTTP/2 path and returns `1` on message arrival (`out->data` remains valid until the next `recv`), `0` on client half-close (`END_STREAM`), or `-1` on cancellation, deadline expiry, or transport error (updating `stream->status` and `stream->status_message` when server-terminated). `cwist_grpc_stream_cancelled()` returns non-zero when cancelled or expired; `cwist_grpc_stream_deadline_remaining_ms()` returns remaining milliseconds or `UINT64_MAX` when no `grpc-timeout` was set. `cwist_grpc_stream_set_retry_pushback()` attaches `grpc-retry-pushback-ms` to trailers (negative requests no retry). `cwist_grpc_metadata_get_binary()` base64-decodes `*-bin` headers (`0` on success, `-1` if absent/invalid, `-2` if `out_cap` is too small with required size in `*out_len`). `cwist_grpc_parse_timeout()` parses values such as `"100m"` or `"2S"` into milliseconds (`0` on success, `-1` on malformed input).

### App Registration, Built-in Services, and HTTP/2 Hooks
```c
int cwist_app_grpc_health(struct cwist_app *app);
int cwist_app_grpc_health_set_status(struct cwist_app *app, const char *service, int serving);
int cwist_app_grpc_health_watchers(struct cwist_app *app);
int cwist_app_grpc_reflection(struct cwist_app *app);
int cwist_app_grpc_unary(struct cwist_app *app, const char *service, const char *method,
                         cwist_grpc_unary_handler_func handler, void *user_ctx);
int cwist_app_grpc_stream(struct cwist_app *app, const char *service, const char *method,
                          cwist_grpc_stream_handler_func handler, void *user_ctx);
int cwist_app_grpc_unary_ex(struct cwist_app *app, const char *service, const char *method,
                            cwist_grpc_unary_handler_func handler, void *user_ctx,
                            cwist_grpc_release_func release);
int cwist_app_grpc_stream_ex(struct cwist_app *app, const char *service, const char *method,
                             cwist_grpc_stream_handler_func handler, void *user_ctx,
                             cwist_grpc_release_func release);
int cwist_app_grpc_unregister(struct cwist_app *app, const char *service, const char *method,
                              cwist_grpc_release_func release);
const cwist_http2_stream_hooks *cwist_grpc_http2_hooks(void);
void cwist_grpc_routes_destroy(struct cwist_app *app);
int cwist_grpc_routes_clone(struct cwist_app *dst, const struct cwist_app *src);
```
`cwist_app_grpc_health()` registers `grpc.health.v1.Health` (`Check` and `Watch`); empty service name `""` represents whole-server health (default `SERVING`). `cwist_app_grpc_reflection()` registers `grpc.reflection.v1alpha.ServerReflection`. `cwist_app_grpc_unary_ex()` and `cwist_app_grpc_stream_ex()` accept an optional `release` callback invoked once after all in-flight calls finish when unregistered, replaced with a different `user_ctx`, or destroyed. `cwist_app_grpc_unregister()` immediately causes new calls to return `UNIMPLEMENTED` while letting in-flight calls complete; removing either `Health` method removes the entire health service and terminates active `Watch` streams with `UNAVAILABLE`. `cwist_grpc_http2_hooks()` returns the HTTP/2 stream hooks for incremental streaming transport.

## gRPC Client

*Header:* `<cwist/net/grpc/grpc_client.h>`

Single-connection HTTP/2 gRPC client supporting cleartext `h2c` and TLS with ALPN `"h2"`. Allows one active call per connection.

### `cwist_grpc_client_options`
```c
typedef struct cwist_grpc_client cwist_grpc_client;
typedef struct cwist_grpc_call cwist_grpc_call;

typedef struct cwist_grpc_client_options {
    const char *authority;
    int use_tls;
    int verify_peer;
    uint64_t connect_timeout_ms;
    const char *tls_server_name;
} cwist_grpc_client_options;
```
`authority` overrides `:authority` (defaults to `host:port`). `use_tls = 0` uses `h2c` cleartext and `1` uses TLS with ALPN `"h2"`. `verify_peer >= 0` verifies certificates and hostname; `< 0` disables verification. `connect_timeout_ms = 0` defaults to `10000`. `tls_server_name` sets TLS SNI (defaults to connect host).

### Client and Call Functions
```c
cwist_grpc_client *cwist_grpc_client_connect(const char *host, uint16_t port,
                                             const cwist_grpc_client_options *options);
void cwist_grpc_client_close(cwist_grpc_client *client);
int cwist_grpc_client_dead(cwist_grpc_client *client);
cwist_grpc_call *cwist_grpc_call_start(cwist_grpc_client *client, const char *method,
                                       const void *request, size_t request_len,
                                       uint64_t timeout_ms);
cwist_grpc_call *cwist_grpc_call_start_ex(cwist_grpc_client *client, const char *method,
                                          const void *request, size_t request_len,
                                          uint64_t timeout_ms, uint32_t previous_attempts);
int cwist_grpc_call_await_headers(cwist_grpc_call *call);
int cwist_grpc_call_committed(const cwist_grpc_call *call);
int cwist_grpc_call_refused(const cwist_grpc_call *call);
int cwist_grpc_call_retry_pushback_ms(const cwist_grpc_call *call, int32_t *out_ms);
cwist_grpc_status_t cwist_grpc_call_status(const cwist_grpc_call *call);
int cwist_grpc_call_recv(cwist_grpc_call *call, cwist_grpc_message *out);
cwist_grpc_status_t cwist_grpc_call_finish(cwist_grpc_call *call, const char **message);
void cwist_grpc_call_cancel(cwist_grpc_call *call);
void cwist_grpc_call_destroy(cwist_grpc_call *call);
```
`cwist_grpc_call_start()` sends one framed protobuf request with `END_STREAM` to `method` (e.g., `"/pkg.Service/Method"`) and enforces `timeout_ms` both via `grpc-timeout` and locally (`CWIST_GRPC_DEADLINE_EXCEEDED` on expiry). `cwist_grpc_call_start_ex()` additionally attaches `grpc-previous-rpc-attempts` when `previous_attempts != 0`. `cwist_grpc_call_await_headers()` pumps until response headers arrive (`0`), the stream ends (`1`), or invalid arguments (`-1`). `cwist_grpc_call_recv()` returns `1` with a message (`out->data` valid until the next `recv` or destroy), `0` on stream end, or `-1` on error. `cwist_grpc_call_finish()` waits for trailers and returns `grpc-status` (optionally setting `*message` to `grpc-message`). `cwist_grpc_call_cancel()` sends `RST_STREAM(CANCEL)`.

## gRPC Client Channel

*Header:* `<cwist/net/grpc/grpc_channel.h>`

Resolves target names (`dns:`, `ipv4:`, `ipv6:`, or bare `host[:port]`), manages lazy subchannels with exponential backoff, applies client-side load balancing (`pick_first` or `round_robin`), and implements gRFC A6 retry policies and retry throttling.

### Policies, State, and Options
```c
typedef struct cwist_grpc_channel cwist_grpc_channel;
typedef struct cwist_grpc_channel_call cwist_grpc_channel_call;

typedef enum cwist_grpc_lb_policy {
    CWIST_GRPC_LB_PICK_FIRST = 0,
    CWIST_GRPC_LB_ROUND_ROBIN = 1,
} cwist_grpc_lb_policy;

typedef enum cwist_grpc_channel_state {
    CWIST_GRPC_CHANNEL_IDLE = 0,
    CWIST_GRPC_CHANNEL_CONNECTING,
    CWIST_GRPC_CHANNEL_READY,
    CWIST_GRPC_CHANNEL_TRANSIENT_FAILURE,
    CWIST_GRPC_CHANNEL_SHUTDOWN,
} cwist_grpc_channel_state;

#define CWIST_GRPC_STATUS_BIT(code) (1u << (code))

typedef struct cwist_grpc_retry_policy {
    uint32_t max_attempts;
    uint64_t initial_backoff_ms;
    uint64_t max_backoff_ms;
    double backoff_multiplier;
    uint32_t retryable_status_mask;
} cwist_grpc_retry_policy;

typedef struct cwist_grpc_retry_throttle {
    double max_tokens;
    double token_ratio;
} cwist_grpc_retry_throttle;

typedef struct cwist_grpc_channel_options {
    const char *authority;
    int use_tls;
    int verify_peer;
    uint64_t connect_timeout_ms;
    cwist_grpc_lb_policy lb_policy;
    const cwist_grpc_retry_policy *retry_policy;
    const cwist_grpc_retry_throttle *retry_throttle;
    uint64_t per_rpc_buffer_limit;
    int wait_for_ready;
} cwist_grpc_channel_options;
```
`cwist_grpc_retry_policy` requires `max_attempts >= 2` (clamped to `5`), positive `initial_backoff_ms`, `max_backoff_ms`, and finite `backoff_multiplier`, and a non-empty `retryable_status_mask` naming only codes `0..16`. `cwist_grpc_retry_throttle` requires `max_tokens` in `(0, 1000]` and `token_ratio > 0`. `per_rpc_buffer_limit = 0` defaults to `256 KiB` (larger requests are sent without retrying).

### Channel Functions
```c
cwist_grpc_channel *cwist_grpc_channel_connect(const char *target,
                                               const cwist_grpc_channel_options *options);
void cwist_grpc_channel_close(cwist_grpc_channel *channel);
cwist_grpc_channel_state cwist_grpc_channel_get_state(cwist_grpc_channel *channel);
int cwist_grpc_channel_apply_service_config_json(cwist_grpc_channel *channel, const char *json);
cwist_grpc_channel_call *cwist_grpc_channel_call_start(cwist_grpc_channel *channel,
                                                       const char *method, const void *request,
                                                       size_t request_len, uint64_t timeout_ms);
int cwist_grpc_channel_call_recv(cwist_grpc_channel_call *call, cwist_grpc_message *out);
cwist_grpc_status_t cwist_grpc_channel_call_finish(cwist_grpc_channel_call *call,
                                                   const char **message);
void cwist_grpc_channel_call_cancel(cwist_grpc_channel_call *call);
void cwist_grpc_channel_call_destroy(cwist_grpc_channel_call *call);
uint32_t cwist_grpc_channel_call_attempts(const cwist_grpc_channel_call *call);
cwist_grpc_status_t cwist_grpc_channel_unary(cwist_grpc_channel *channel, const char *method,
                                             const void *request, size_t request_len,
                                             uint64_t timeout_ms, uint8_t **response,
                                             size_t *response_len, char **status_message);
```
`cwist_grpc_channel_connect()` resolves `target` and validates options, returning `NULL` on invalid targets, unsupported schemes, resolution failure, or invalid retry configuration. `cwist_grpc_channel_apply_service_config_json()` applies a JSON service config (`loadBalancingConfig`, `loadBalancingPolicy`, `methodConfig`, `retryThrottling`), returning `0` on success or `-1` on validation error without mutating the channel. `cwist_grpc_channel_unary()` runs a unary RPC and returns heap-allocated `*response` and optional `*status_message` (caller frees).

## Protobuf Wire Helpers

*Header:* `<cwist/net/grpc/protobuf.h>`

### Types and Constants
```c
typedef enum cwist_pb_wire_type {
    CWIST_PB_VARINT = 0,
    CWIST_PB_64BIT = 1,
    CWIST_PB_LEN = 2,
    CWIST_PB_32BIT = 5,
} cwist_pb_wire_type_t;

#define CWIST_PB_MAX_FIELD_NUMBER 536870911u

typedef struct cwist_pb_writer {
    uint8_t *data;
    size_t len;
    size_t cap;
} cwist_pb_writer;

typedef struct cwist_pb_reader {
    const uint8_t *data;
    size_t len;
    size_t pos;
} cwist_pb_reader;

typedef struct cwist_pb_field {
    uint32_t number;
    cwist_pb_wire_type_t wire_type;
    uint64_t varint;
    const uint8_t *bytes;
    size_t len;
} cwist_pb_field;
```

### Writer Functions
```c
void cwist_pb_writer_init(cwist_pb_writer *w);
void cwist_pb_writer_free(cwist_pb_writer *w);
int cwist_pb_writer_reserve(cwist_pb_writer *w, size_t extra);
int cwist_pb_write_varint(cwist_pb_writer *w, uint64_t value);
int cwist_pb_write_key(cwist_pb_writer *w, uint32_t field_number, cwist_pb_wire_type_t wire_type);
int cwist_pb_write_uint64_field(cwist_pb_writer *w, uint32_t field_number, uint64_t value);
int cwist_pb_write_int64_field(cwist_pb_writer *w, uint32_t field_number, int64_t value);
int cwist_pb_write_bool_field(cwist_pb_writer *w, uint32_t field_number, int value);
int cwist_pb_write_raw32(cwist_pb_writer *w, uint32_t value);
int cwist_pb_write_raw64(cwist_pb_writer *w, uint64_t value);
int cwist_pb_write_fixed32_field(cwist_pb_writer *w, uint32_t field_number, uint32_t value);
int cwist_pb_write_fixed64_field(cwist_pb_writer *w, uint32_t field_number, uint64_t value);
int cwist_pb_write_float_field(cwist_pb_writer *w, uint32_t field_number, float value);
int cwist_pb_write_double_field(cwist_pb_writer *w, uint32_t field_number, double value);
int cwist_pb_write_bytes_field(cwist_pb_writer *w, uint32_t field_number, const void *data,
                               size_t len);
int cwist_pb_write_string_field(cwist_pb_writer *w, uint32_t field_number, const char *value);
```
Writer functions grow `w->data` as needed and return `0` on success or `-1` on allocation/argument error. Call `cwist_pb_writer_free()` when done.

### Reader, Bit-Loading, and ZigZag Helpers
```c
void cwist_pb_reader_init(cwist_pb_reader *r, const void *data, size_t len);
int cwist_pb_read_varint(cwist_pb_reader *r, uint64_t *out);
int cwist_pb_read_field(cwist_pb_reader *r, cwist_pb_field *field);
int cwist_pb_skip_field(cwist_pb_reader *r, const cwist_pb_field *field);
uint64_t cwist_pb_zigzag_encode(int64_t value);
int64_t cwist_pb_zigzag_decode(uint64_t value);

static inline uint32_t cwist_pb_load32_le(const uint8_t *p);
static inline uint64_t cwist_pb_load64_le(const uint8_t *p);
static inline uint32_t cwist_pb_float_bits(float value);
static inline uint64_t cwist_pb_double_bits(double value);
static inline float cwist_pb_load_float(const uint8_t *p);
static inline double cwist_pb_load_double(const uint8_t *p);
```
`cwist_pb_read_field()` returns `1` when a field is read, `0` at end-of-buffer, and `-1` on malformed wire data. Inline helpers convert fixed-width little-endian bytes and IEEE-754 float/double representations without unaligned access.

## Example

```c
#include <cwist/net/grpc/grpc_channel.h>
#include <cwist/net/grpc/protobuf.h>
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    cwist_grpc_channel_options opts = { .use_tls = 0, .lb_policy = CWIST_GRPC_LB_ROUND_ROBIN };
    cwist_grpc_channel *ch = cwist_grpc_channel_connect("ipv4:127.0.0.1:50051", &opts);
    if (!ch) return 1;

    cwist_pb_writer w;
    cwist_pb_writer_init(&w);
    cwist_pb_write_string_field(&w, 1, "world");

    uint8_t *resp = NULL;
    size_t resp_len = 0;
    char *msg = NULL;
    cwist_grpc_status_t st = cwist_grpc_channel_unary(
        ch, "/echo.EchoService/SayHello", w.data, w.len, 2000, &resp, &resp_len, &msg);

    printf("status=%d len=%zu msg=%s\n", (int)st, resp_len, msg ? msg : "");
    free(resp);
    free(msg);
    cwist_pb_writer_free(&w);
    cwist_grpc_channel_close(ch);
    return 0;
}
```
