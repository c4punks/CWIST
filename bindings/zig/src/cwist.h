/* The C API the Zig bindings use, translated by build.zig (addTranslateC)
 * from the installed CWIST headers.
 *
 * Covered: every header under include/cwist/<area>/ except the WASM/WASI and
 * bare-metal port headers (cwist/wasm/, cwist/sys/wasi.h, cwist/sys/port*).
 * The top-level include/cwist/*.h files are legacy umbrella headers that
 * carry stale copies of some structs (tests/abi_layout.h) and are left out,
 * except openapi.h and livemsg.h, which are the canonical headers of their
 * APIs. scripts/ci/check_binding_coverage.py checks this list against
 * docs/api/v4.0-api-baseline.txt.
 *
 * The system <stdatomic.h> and <pthread.h> come first so that libttak's
 * headers use them instead of their portable fallback (build.zig defines
 * __TTAK_STDATOMIC_SYSTEM_INCLUDED to match). */
#include <stdatomic.h>
#include <pthread.h>

#include <cwist/core/crypto/sha256.h>
#include <cwist/core/db/migrate.h>
#include <cwist/core/db/mysql.h>
#include <cwist/core/db/nuke_db.h>
#include <cwist/core/db/pg.h>
#include <cwist/core/db/pool.h>
#include <cwist/core/db/sql.h>
#include <cwist/core/html/builder.h>
#include <cwist/core/html/component.h>
#include <cwist/core/html/css_composer.h>
#include <cwist/core/log.h>
#include <cwist/core/macros.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/arena.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/mem/intercept.h>
#include <cwist/core/orm/orm.h>
#include <cwist/core/orm/orm_socket.h>
#include <cwist/core/seq/seq.h>
#include <cwist/core/seq/seq_auth.h>
#include <cwist/core/siphash/siphash.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/core/template/template.h>
#include <cwist/core/utils/json_builder.h>
#include <cwist/core/utils/json_heal.h>
#include <cwist/core/utils/zod.h>
#include <cwist/core/validation/bind.h>
#include <cwist/err/cwist_err.h>
#include <cwist/net/db_sync/db_sync.h>
#include <cwist/net/graphql/graphql.h>
#include <cwist/net/graphql/graphql_ws.h>
#include <cwist/net/grpc/grpc.h>
#include <cwist/net/grpc/grpc_channel.h>
#include <cwist/net/grpc/grpc_client.h>
#include <cwist/net/grpc/protobuf.h>
#include <cwist/net/http/async.h>
#include <cwist/net/http/async_server.h>
#include <cwist/net/http/cookie.h>
#include <cwist/net/http/html_response.h>
#include <cwist/net/http/http.h>
#include <cwist/net/http/http2.h>
#include <cwist/net/http/http2_flow_control.h>
#include <cwist/net/http/http3.h>
#include <cwist/net/http/http3_client.h>
#include <cwist/net/http/http_client.h>
#include <cwist/net/http/https.h>
#include <cwist/net/http/multipart.h>
#include <cwist/net/http/mux.h>
#include <cwist/net/http/query.h>
#include <cwist/net/http/session.h>
#include <cwist/net/http/sse.h>
#include <cwist/net/http/writer_fast.h>
#include <cwist/net/nats/cwist_nats.h>
#include <cwist/net/proxy/proxy.h>
#include <cwist/net/quic_flow_control.h>
#include <cwist/net/redis/cwist_redis.h>
#include <cwist/net/webrtc.h>
#include <cwist/net/websocket/websocket.h>
#include <cwist/net/websocket/websocket_async.h>
#include <cwist/security/db_crypt/db_crypt.h>
#include <cwist/security/jwt/jwt.h>
#include <cwist/security/tls/ech.h>
#include <cwist/sys/app/app.h>
#include <cwist/sys/app/assets.h>
#include <cwist/sys/app/big_dumb_reply.h>
#include <cwist/sys/app/compress.h>
#include <cwist/sys/app/config.h>
#include <cwist/sys/app/csrf.h>
#include <cwist/sys/app/endpoint_opts.h>
#include <cwist/sys/app/logger.h>
#include <cwist/sys/app/middleware.h>
#include <cwist/sys/app/otel.h>
#include <cwist/sys/app/shutdown.h>
#include <cwist/sys/app/test_client.h>
#include <cwist/sys/app/waf.h>
#include <cwist/sys/err/cwist_err.h>
#include <cwist/sys/health/healthz.h>
#include <cwist/sys/io/cwist_io.h>
#include <cwist/sys/io/reactor.h>
#include <cwist/sys/io/uring_sqpoll.h>
#include <cwist/sys/job/durable_queue.h>
#include <cwist/sys/job/scheduler.h>
#include <cwist/sys/metrics/metrics.h>
#include <cwist/sys/platform.h>
#include <cwist/sys/session/flash.h>
#include <cwist/sys/session/session_manager.h>
#include <cwist/sys/sys_info.h>
#include <cwist/openapi.h>
#include <cwist/livemsg.h>
