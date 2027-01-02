/*
 @licstart  The following is the entire license notice for the JavaScript code in this file.

 The MIT License (MIT)

 Copyright (C) 1997-2020 by Dimitri van Heesch

 Permission is hereby granted, free of charge, to any person obtaining a copy of this software
 and associated documentation files (the "Software"), to deal in the Software without restriction,
 including without limitation the rights to use, copy, modify, merge, publish, distribute,
 sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
 furnished to do so, subject to the following conditions:

 The above copyright notice and this permission notice shall be included in all copies or
 substantial portions of the Software.

 THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
 BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
 DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

 @licend  The above is the entire license notice for the JavaScript code in this file
*/
var NAVTREE =
[
  [ "cwist", "index.html", [
    [ "CWIST API Reference", "d1/d7e/md_docs_2api-quickref.html", [
      [ "Supported platforms", "index.html#autotoc_md3", null ],
      [ "Quick start", "index.html#autotoc_md4", null ],
      [ "Same routes and handlers across four targets", "index.html#autotoc_md5", null ],
      [ "What CWIST includes", "index.html#autotoc_md6", null ],
      [ "Performance: throughput, latency, and tails", "index.html#autotoc_md7", [
        [ "Low-concurrency latency floor", "index.html#autotoc_md8", null ],
        [ "External the-benchmarker / zrk results for v4.3.10", "index.html#autotoc_md9", null ],
        [ "Two server modes", "index.html#autotoc_md10", null ],
        [ "Holding a million connections", "index.html#autotoc_md11", null ]
      ] ],
      [ "Why C, when Axum and Gin exist?", "index.html#autotoc_md12", null ],
      [ "Memory safety and security in C", "index.html#autotoc_md13", null ],
      [ "Install", "index.html#autotoc_md14", [
        [ "Homebrew", "index.html#autotoc_md15", null ],
        [ "Nix", "index.html#autotoc_md16", null ]
      ] ],
      [ "Platform support", "index.html#autotoc_md17", null ],
      [ "Bare-metal STM32", "index.html#autotoc_md18", null ],
      [ "The cwist CLI and hot reload", "index.html#autotoc_md19", null ],
      [ "Linking", "index.html#autotoc_md20", null ],
      [ "Configuration", "index.html#autotoc_md21", null ],
      [ "Feature notes", "index.html#autotoc_md22", null ],
      [ "Latest benchmark run", "index.html#autotoc_md23", null ],
      [ "Stability and conformance", "index.html#autotoc_md24", null ],
      [ "Documentation", "index.html#autotoc_md25", null ],
      [ "Examples", "index.html#autotoc_md26", null ],
      [ "Community", "index.html#autotoc_md27", null ],
      [ "Third-party licenses", "index.html#autotoc_md28", null ],
      [ "Error Handling", "d1/d7e/md_docs_2api-quickref.html#autotoc_md30", [
        [ "make_error", "d1/d7e/md_docs_2api-quickref.html#autotoc_md31", null ],
        [ "cwist_error_is_ok / cwist_error_is_ok_extern", "d1/d7e/md_docs_2api-quickref.html#autotoc_md32", null ],
        [ "Other exported inline helpers", "d1/d7e/md_docs_2api-quickref.html#autotoc_md33", null ]
      ] ],
      [ "SString (cwist_sstring)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md34", [
        [ "Lifecycle", "d1/d7e/md_docs_2api-quickref.html#autotoc_md35", null ],
        [ "Core helpers", "d1/d7e/md_docs_2api-quickref.html#autotoc_md36", null ],
        [ "Trimming", "d1/d7e/md_docs_2api-quickref.html#autotoc_md37", null ],
        [ "Append / Copy", "d1/d7e/md_docs_2api-quickref.html#autotoc_md38", null ],
        [ "Compare / Query", "d1/d7e/md_docs_2api-quickref.html#autotoc_md39", null ]
      ] ],
      [ "HTTP", "d1/d7e/md_docs_2api-quickref.html#autotoc_md40", [
        [ "Request lifecycle", "d1/d7e/md_docs_2api-quickref.html#autotoc_md41", null ],
        [ "Response lifecycle", "d1/d7e/md_docs_2api-quickref.html#autotoc_md42", null ],
        [ "Header helpers", "d1/d7e/md_docs_2api-quickref.html#autotoc_md43", null ],
        [ "Method helpers", "d1/d7e/md_docs_2api-quickref.html#autotoc_md44", null ],
        [ "Socket helpers", "d1/d7e/md_docs_2api-quickref.html#autotoc_md45", null ]
      ] ],
      [ "Session manager", "d1/d7e/md_docs_2api-quickref.html#autotoc_md46", [
        [ "Arena", "d1/d7e/md_docs_2api-quickref.html#autotoc_md47", null ],
        [ "Shared sessions (intrusive ref count)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md48", null ],
        [ "Manager", "d1/d7e/md_docs_2api-quickref.html#autotoc_md49", null ]
      ] ],
      [ "Query & Cookies", "d1/d7e/md_docs_2api-quickref.html#autotoc_md50", [
        [ "Query map (<cwist/net/http/query.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md51", null ],
        [ "Cookies (<cwist/net/http/cookie.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md52", null ]
      ] ],
      [ "JSON Builder (<cwist/core/utils/json_builder.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md53", null ],
      [ "Database & Connection Pools", "d1/d7e/md_docs_2api-quickref.html#autotoc_md54", [
        [ "SQLite (<cwist/core/db/sql.h>, <cwist/core/db/pool.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md55", null ],
        [ "PostgreSQL (<cwist/core/db/pg.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md56", null ],
        [ "MySQL / MariaDB (<cwist/core/db/mysql.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md57", null ]
      ] ],
      [ "HTTP Client (<cwist/net/http/http_client.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md58", null ],
      [ "GraphQL Subscriptions (<cwist/net/graphql/graphql_ws.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md59", null ],
      [ "Redis & NATS", "d1/d7e/md_docs_2api-quickref.html#autotoc_md60", [
        [ "Redis (<cwist/net/redis/cwist_redis.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md61", null ],
        [ "NATS (<cwist/net/nats/cwist_nats.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md62", null ]
      ] ],
      [ "Security, Middleware, Telemetry & Health", "d1/d7e/md_docs_2api-quickref.html#autotoc_md63", [
        [ "JWT (<cwist/security/jwt/jwt.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md64", null ],
        [ "WAF & CSRF (<cwist/sys/app/waf.h>, <cwist/sys/app/csrf.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md65", null ],
        [ "CORS & OpenTelemetry (<cwist/sys/app/middleware.h>, <cwist/sys/app/otel.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md66", null ],
        [ "Health Probes (<cwist/sys/health/healthz.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md67", null ]
      ] ],
      [ "Durable Job Queue (<cwist/sys/job/durable_queue.h>)", "d1/d7e/md_docs_2api-quickref.html#autotoc_md68", null ]
    ] ],
    [ "CWIST API Documentation", "d7/d15/md_docs_2API.html", [
      [ "Modules", "d7/d15/md_docs_2API.html#autotoc_md70", null ],
      [ "See also", "d7/d15/md_docs_2API.html#autotoc_md71", null ]
    ] ],
    [ "Framework & App API", "de/d19/md_docs_2api_2app.html", [
      [ "Routing", "de/d19/md_docs_2api_2app.html#autotoc_md78", [
        [ "cwist_app_create", "de/d19/md_docs_2api_2app.html#autotoc_md73", null ],
        [ "cwist_app_use_https", "de/d19/md_docs_2api_2app.html#autotoc_md74", null ],
        [ "cwist_app_use_https2 / cwist_use_https2", "de/d19/md_docs_2api_2app.html#autotoc_md75", null ],
        [ "cwist_app_use_pqc_layer", "de/d19/md_docs_2api_2app.html#autotoc_md76", null ],
        [ "cwist_app_use_db", "de/d19/md_docs_2api_2app.html#autotoc_md77", null ],
        [ "cwist_app_get / cwist_app_post", "de/d19/md_docs_2api_2app.html#autotoc_md79", null ],
        [ "cwist_app_get_ex / _post_ex / _put_ex / _delete_ex / _patch_ex", "de/d19/md_docs_2api_2app.html#autotoc_md80", null ],
        [ "cwist_app_route_ex", "de/d19/md_docs_2api_2app.html#autotoc_md81", null ],
        [ "cwist_app_dispatch_memory", "de/d19/md_docs_2api_2app.html#autotoc_md82", null ],
        [ "cwist_app_ws", "de/d19/md_docs_2api_2app.html#autotoc_md83", null ],
        [ "cwist_app_ws_ex / cwist_app_ws_opt_ex", "de/d19/md_docs_2api_2app.html#autotoc_md84", null ],
        [ "cwist_app_ws_allow_origins", "de/d19/md_docs_2api_2app.html#autotoc_md85", null ],
        [ "cwist_app_ws_set_deflate", "de/d19/md_docs_2api_2app.html#autotoc_md86", null ],
        [ "cwist_endpoint_opt_t", "de/d19/md_docs_2api_2app.html#autotoc_md87", null ]
      ] ],
      [ "Static Assets", "de/d19/md_docs_2api_2app.html#autotoc_md88", [
        [ "cwist_app_static", "de/d19/md_docs_2api_2app.html#autotoc_md89", null ]
      ] ],
      [ "Error Handling", "de/d19/md_docs_2api_2app.html#autotoc_md90", [
        [ "cwist_app_set_error_handler", "de/d19/md_docs_2api_2app.html#autotoc_md91", null ],
        [ "cwist_app_set_error_handler_ex / cwist_app_register_error_handler_ex", "de/d19/md_docs_2api_2app.html#autotoc_md92", null ],
        [ "Unused Variables", "de/d19/md_docs_2api_2app.html#autotoc_md93", null ]
      ] ],
      [ "Health Probes", "de/d19/md_docs_2api_2app.html#autotoc_md94", [
        [ "cwist_healthz_register_ex", "de/d19/md_docs_2api_2app.html#autotoc_md95", null ],
        [ "cwist_healthz_add_probe_ex / cwist_healthz_check_kind", "de/d19/md_docs_2api_2app.html#autotoc_md96", null ]
      ] ],
      [ "gRPC Methods", "de/d19/md_docs_2api_2app.html#autotoc_md97", [
        [ "cwist_app_grpc_unary_ex / cwist_app_grpc_stream_ex", "de/d19/md_docs_2api_2app.html#autotoc_md98", null ]
      ] ],
      [ "Concurrency & Thread-Safety", "de/d19/md_docs_2api_2app.html#autotoc_md99", null ],
      [ "Memory Ownership Rules", "de/d19/md_docs_2api_2app.html#autotoc_md100", [
        [ "cwist_app_listen", "de/d19/md_docs_2api_2app.html#autotoc_md101", null ]
      ] ],
      [ "In-Memory Test Client", "de/d19/md_docs_2api_2app.html#autotoc_md102", [
        [ "cwist_test_client_create / cwist_test_client_destroy", "de/d19/md_docs_2api_2app.html#autotoc_md103", null ],
        [ "Request helpers", "de/d19/md_docs_2api_2app.html#autotoc_md104", null ],
        [ "Cookie jar", "de/d19/md_docs_2api_2app.html#autotoc_md105", null ],
        [ "Test assertion macros", "de/d19/md_docs_2api_2app.html#autotoc_md106", null ]
      ] ]
    ] ],
    [ "Cookie API", "dc/d80/md_docs_2api_2cookie.html", [
      [ "Reading cookies", "dc/d80/md_docs_2api_2cookie.html#autotoc_md108", [
        [ "cwist_cookie_parse", "dc/d80/md_docs_2api_2cookie.html#autotoc_md109", null ],
        [ "cwist_cookie_get", "dc/d80/md_docs_2api_2cookie.html#autotoc_md110", null ]
      ] ],
      [ "Writing cookies", "dc/d80/md_docs_2api_2cookie.html#autotoc_md111", [
        [ "cwist_cookie_options", "dc/d80/md_docs_2api_2cookie.html#autotoc_md112", null ],
        [ "cwist_cookie_set", "dc/d80/md_docs_2api_2cookie.html#autotoc_md113", null ],
        [ "cwist_cookie_set_ex", "dc/d80/md_docs_2api_2cookie.html#autotoc_md114", null ],
        [ "cwist_cookie_delete", "dc/d80/md_docs_2api_2cookie.html#autotoc_md115", null ],
        [ "cwist_cookie_delete_ex", "dc/d80/md_docs_2api_2cookie.html#autotoc_md116", null ]
      ] ],
      [ "Encoding", "dc/d80/md_docs_2api_2cookie.html#autotoc_md117", [
        [ "cwist_cookie_encode", "dc/d80/md_docs_2api_2cookie.html#autotoc_md118", null ],
        [ "cwist_cookie_decode", "dc/d80/md_docs_2api_2cookie.html#autotoc_md119", null ]
      ] ],
      [ "Example", "dc/d80/md_docs_2api_2cookie.html#autotoc_md120", null ]
    ] ],
    [ "Database Drivers, Pool, Migrations, Sync, and Encryption API", "df/db7/md_docs_2api_2db-drivers.html", [
      [ "SQLite Connection Pool", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md122", [
        [ "cwist_db_pool_t", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md123", null ],
        [ "cwist_db_pool_create", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md124", null ],
        [ "cwist_db_pool_destroy", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md125", null ],
        [ "cwist_db_pool_destroy_timeout", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md126", null ],
        [ "cwist_db_pool_acquire / cwist_db_pool_acquire_timeout", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md127", null ],
        [ "cwist_db_pool_release / cwist_db_pool_in_use", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md128", null ],
        [ "cwist_db_pool_exec / cwist_db_pool_query", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md129", null ]
      ] ],
      [ "PostgreSQL Client Driver", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md130", [
        [ "cwist_pg_t / cwist_pg_pool_t", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md131", null ],
        [ "cwist_pg_connect / cwist_pg_disconnect / cwist_pg_is_connected", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md132", null ],
        [ "cwist_pg_exec / cwist_pg_exec_params", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md133", null ],
        [ "cwist_pg_begin / cwist_pg_commit / cwist_pg_rollback / cwist_pg_last_error", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md134", null ],
        [ "cwist_pg_ping / cwist_pg_set_timeout_ms", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md135", null ],
        [ "PostgreSQL Connection Pool", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md136", null ]
      ] ],
      [ "MySQL / MariaDB Client Driver", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md137", [
        [ "cwist_mysql_t / cwist_mysql_pool_t", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md138", null ],
        [ "cwist_mysql_connect / cwist_mysql_disconnect / cwist_mysql_is_connected", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md139", null ],
        [ "cwist_mysql_exec / cwist_mysql_exec_params", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md140", null ],
        [ "cwist_mysql_begin / cwist_mysql_commit / cwist_mysql_rollback / cwist_mysql_last_error", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md141", null ],
        [ "cwist_mysql_ping", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md142", null ],
        [ "MySQL / MariaDB Connection Pool", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md143", null ]
      ] ],
      [ "Schema Migrations", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md144", [
        [ "Return Codes", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md145", null ],
        [ "cwist_migration_t", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md146", null ],
        [ "cwist_migrate_up / cwist_migrate_down / cwist_migrate_version", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md147", null ]
      ] ],
      [ "NukeDB Persistent Mirror", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md148", [
        [ "Return Codes", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md149", null ],
        [ "cwist_nuke_db_t", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md150", null ],
        [ "Lifecycle and Sync Functions", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md151", null ],
        [ "cwist_nuke_serialize / cwist_nuke_deserialize", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md152", null ]
      ] ],
      [ "Database Blob Encryption", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md153", [
        [ "Constants", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md154", null ],
        [ "cwist_db_crypt_ctx_t", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md155", null ],
        [ "cwist_db_crypt_seal / cwist_db_crypt_open / cwist_db_crypt_open_legacy", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md156", null ]
      ] ],
      [ "Server-to-Server Database Sync", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md157", [
        [ "Constants", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md158", null ],
        [ "cwist_db_sync_serve / cwist_db_sync_pull", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md159", null ]
      ] ],
      [ "Example", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md160", null ]
    ] ],
    [ "GraphQL and Subscriptions API", "d5/d9b/md_docs_2api_2graphql.html", [
      [ "Queries and Mutations", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md162", [
        [ "Limits and Types", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md163", null ],
        [ "Schema and Execution Functions", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md164", null ]
      ] ],
      [ "Subscriptions (graphql-transport-ws)", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md165", [
        [ "Constants and Types", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md166", null ],
        [ "Endpoint Lifecycle and Registration", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md167", null ],
        [ "Low-Level Upgrade and Reactor Attach", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md168", null ],
        [ "Event Sources and Broker Publishing", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md169", null ]
      ] ],
      [ "Example", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md170", null ]
    ] ],
    [ "gRPC and Protobuf API", "da/dc5/md_docs_2api_2grpc.html", [
      [ "Server and Framing", "da/dc5/md_docs_2api_2grpc.html#autotoc_md172", [
        [ "cwist_grpc_status_t", "da/dc5/md_docs_2api_2grpc.html#autotoc_md173", null ],
        [ "Core Types and Callbacks", "da/dc5/md_docs_2api_2grpc.html#autotoc_md174", null ],
        [ "Message Encoding, Decoding, and Responses", "da/dc5/md_docs_2api_2grpc.html#autotoc_md175", null ],
        [ "Stream Operations and Metadata", "da/dc5/md_docs_2api_2grpc.html#autotoc_md176", null ],
        [ "App Registration, Built-in Services, and HTTP/2 Hooks", "da/dc5/md_docs_2api_2grpc.html#autotoc_md177", null ]
      ] ],
      [ "gRPC Client", "da/dc5/md_docs_2api_2grpc.html#autotoc_md178", [
        [ "cwist_grpc_client_options", "da/dc5/md_docs_2api_2grpc.html#autotoc_md179", null ],
        [ "Client and Call Functions", "da/dc5/md_docs_2api_2grpc.html#autotoc_md180", null ]
      ] ],
      [ "gRPC Client Channel", "da/dc5/md_docs_2api_2grpc.html#autotoc_md181", [
        [ "Policies, State, and Options", "da/dc5/md_docs_2api_2grpc.html#autotoc_md182", null ],
        [ "Channel Functions", "da/dc5/md_docs_2api_2grpc.html#autotoc_md183", null ]
      ] ],
      [ "Protobuf Wire Helpers", "da/dc5/md_docs_2api_2grpc.html#autotoc_md184", [
        [ "Types and Constants", "da/dc5/md_docs_2api_2grpc.html#autotoc_md185", null ],
        [ "Writer Functions", "da/dc5/md_docs_2api_2grpc.html#autotoc_md186", null ],
        [ "Reader, Bit-Loading, and ZigZag Helpers", "da/dc5/md_docs_2api_2grpc.html#autotoc_md187", null ]
      ] ],
      [ "Example", "da/dc5/md_docs_2api_2grpc.html#autotoc_md188", null ]
    ] ],
    [ "HTML Components, Scoped CSS, Fragments and Assets", "d8/d83/md_docs_2api_2html.html", [
      [ "Components", "d8/d83/md_docs_2api_2html.html#autotoc_md190", [
        [ "cwist_html_component_create / cwist_html_component_destroy", "d8/d83/md_docs_2api_2html.html#autotoc_md191", null ],
        [ "cwist_html_component_instantiate", "d8/d83/md_docs_2api_2html.html#autotoc_md192", null ]
      ] ],
      [ "Scoped CSS", "d8/d83/md_docs_2api_2html.html#autotoc_md193", [
        [ "cwist_css_scope_init / cwist_css_scope_destroy", "d8/d83/md_docs_2api_2html.html#autotoc_md194", null ],
        [ "cwist_css_scope_class", "d8/d83/md_docs_2api_2html.html#autotoc_md195", null ],
        [ "cwist_css_scope_add_rule", "d8/d83/md_docs_2api_2html.html#autotoc_md196", null ],
        [ "cwist_css_scope_generate_stylesheet", "d8/d83/md_docs_2api_2html.html#autotoc_md197", null ]
      ] ],
      [ "HTML over the wire", "d8/d83/md_docs_2api_2html.html#autotoc_md198", [
        [ "cwist_http_request_wants_fragment / cwist_http_request_fragment_target", "d8/d83/md_docs_2api_2html.html#autotoc_md199", null ],
        [ "cwist_http_response_set_view", "d8/d83/md_docs_2api_2html.html#autotoc_md200", null ],
        [ "cwist_http_response_set_html", "d8/d83/md_docs_2api_2html.html#autotoc_md201", null ],
        [ "cwist_http_response_add_oob", "d8/d83/md_docs_2api_2html.html#autotoc_md202", null ],
        [ "cwist_http_response_html_redirect", "d8/d83/md_docs_2api_2html.html#autotoc_md203", null ],
        [ "Handler example", "d8/d83/md_docs_2api_2html.html#autotoc_md204", null ]
      ] ],
      [ "Asset pipeline", "d8/d83/md_docs_2api_2html.html#autotoc_md205", [
        [ "cwist_css_minify / cwist_css_bundle", "d8/d83/md_docs_2api_2html.html#autotoc_md206", null ],
        [ "cwist_app_asset_add / cwist_app_asset_add_file / cwist_app_asset_url", "d8/d83/md_docs_2api_2html.html#autotoc_md207", null ],
        [ "Putting it together", "d8/d83/md_docs_2api_2html.html#autotoc_md208", null ]
      ] ],
      [ "Rendering the same views in WASM", "d8/d83/md_docs_2api_2html.html#autotoc_md209", null ],
      [ "Example", "d8/d83/md_docs_2api_2html.html#autotoc_md210", null ]
    ] ],
    [ "HTTP Core API", "d2/d9e/md_docs_2api_2http.html", [
      [ "Constants", "d2/d9e/md_docs_2api_2http.html#autotoc_md212", [
        [ "cwist_http_request_create", "d2/d9e/md_docs_2api_2http.html#autotoc_md213", null ],
        [ "cwist_http_parse_request", "d2/d9e/md_docs_2api_2http.html#autotoc_md214", null ],
        [ "cwist_http_receive_request", "d2/d9e/md_docs_2api_2http.html#autotoc_md215", null ],
        [ "cwist_http_response_create", "d2/d9e/md_docs_2api_2http.html#autotoc_md216", null ],
        [ "cwist_http_response_send_file", "d2/d9e/md_docs_2api_2http.html#autotoc_md217", null ],
        [ "cwist_http_header_add", "d2/d9e/md_docs_2api_2http.html#autotoc_md218", null ],
        [ "cwist_http_response_header_add", "d2/d9e/md_docs_2api_2http.html#autotoc_md219", null ],
        [ "cwist_http_header_get", "d2/d9e/md_docs_2api_2http.html#autotoc_md220", null ],
        [ "Request and response field accessors", "d2/d9e/md_docs_2api_2http.html#autotoc_md221", null ],
        [ "cwist_mux_handle_ex / cwist_mux_group_handle_ex", "d2/d9e/md_docs_2api_2http.html#autotoc_md222", null ]
      ] ],
      [ "Sessions", "d2/d9e/md_docs_2api_2http.html#autotoc_md223", [
        [ "cwist_session_detach", "d2/d9e/md_docs_2api_2http.html#autotoc_md224", null ]
      ] ],
      [ "Server Core", "d2/d9e/md_docs_2api_2http.html#autotoc_md225", [
        [ "Keep-alive handling", "d2/d9e/md_docs_2api_2http.html#autotoc_md226", null ],
        [ "Regression testing", "d2/d9e/md_docs_2api_2http.html#autotoc_md227", null ],
        [ "cwist_http_server_loop", "d2/d9e/md_docs_2api_2http.html#autotoc_md228", null ],
        [ "cwist_accept_socket", "d2/d9e/md_docs_2api_2http.html#autotoc_md229", null ],
        [ "cwist_http_continuation_shed_count", "d2/d9e/md_docs_2api_2http.html#autotoc_md230", null ]
      ] ],
      [ "Security Headers", "d2/d9e/md_docs_2api_2http.html#autotoc_md231", [
        [ "cwist_http_response_add_security_headers", "d2/d9e/md_docs_2api_2http.html#autotoc_md232", null ],
        [ "cwist_http_response_add_hsts", "d2/d9e/md_docs_2api_2http.html#autotoc_md233", null ]
      ] ]
    ] ],
    [ "HTTP/3 Server, HTTP/3 Client, and HTTP Client API", "d8/dbc/md_docs_2api_2http3-client.html", [
      [ "HTTP/3 Client", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md235", [
        [ "Types", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md236", null ],
        [ "Lifecycle and Configuration", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md237", null ],
        [ "Request Execution and Datagrams", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md238", null ],
        [ "WebTransport Client", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md239", null ]
      ] ],
      [ "HTTP/3 Server", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md240", [
        [ "Constants, Callbacks, and Context", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md241", null ],
        [ "Lifecycle, Reload, and Event Loop", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md242", null ],
        [ "0-RTT, Push, and Stream Priority", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md243", null ],
        [ "Server Datagrams", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md244", null ],
        [ "Server WebTransport", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md245", null ],
        [ "Diagnostics and Resilience Timeouts", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md246", null ]
      ] ],
      [ "Unified HTTP/1.1 and HTTP/2 Client", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md247", [
        [ "Functions", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md248", null ]
      ] ],
      [ "Example", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md249", null ]
    ] ],
    [ "HTTPS API", "d4/d45/md_docs_2api_2https.html", [
      [ "HTTP/3 from an application", "d4/d45/md_docs_2api_2https.html#autotoc_md257", [
        [ "cwist_https_init_context", "d4/d45/md_docs_2api_2https.html#autotoc_md251", null ],
        [ "cwist_https_init_context_with_options", "d4/d45/md_docs_2api_2https.html#autotoc_md252", null ],
        [ "cwist_https_accept", "d4/d45/md_docs_2api_2https.html#autotoc_md253", null ],
        [ "cwist_https_send_response", "d4/d45/md_docs_2api_2https.html#autotoc_md254", null ],
        [ "cwist_https_connection_uses_http2", "d4/d45/md_docs_2api_2https.html#autotoc_md255", null ],
        [ "cwist_http2_serve_connection", "d4/d45/md_docs_2api_2https.html#autotoc_md256", null ],
        [ "cwist_app_http3_context", "d4/d45/md_docs_2api_2https.html#autotoc_md258", null ],
        [ "cwist_http3_request_conn", "d4/d45/md_docs_2api_2https.html#autotoc_md259", null ]
      ] ]
    ] ],
    [ "Jobs, Async I/O, io_uring SQPOLL, and lwIP Port API", "db/d42/md_docs_2api_2jobs-and-io.html", [
      [ "Durable Job Queue", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md261", [
        [ "Types and Options", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md262", null ],
        [ "Queue Lifecycle and Job Operations", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md263", null ]
      ] ],
      [ "Background Scheduler", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md264", [
        [ "Types and Functions", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md265", null ]
      ] ],
      [ "Platform-Agnostic Async I/O Queue", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md266", [
        [ "Types and Functions", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md267", null ]
      ] ],
      [ "Linux io_uring SQPOLL Engine", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md268", [
        [ "Types and Functions", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md269", null ]
      ] ],
      [ "lwIP Raw TCP Adapter", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md270", [
        [ "Configuration, State, and Statistics Types", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md271", null ],
        [ "Listener and TLS Functions", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md272", null ]
      ] ],
      [ "Example", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md273", null ]
    ] ],
    [ "JSON Builder API", "d8/deb/md_docs_2api_2json.html", [
      [ "Keys", "d8/deb/md_docs_2api_2json.html#autotoc_md275", null ],
      [ "Functions", "d8/deb/md_docs_2api_2json.html#autotoc_md276", [
        [ "cwist_json_builder_create", "d8/deb/md_docs_2api_2json.html#autotoc_md277", null ],
        [ "cwist_json_begin_object / cwist_json_end_object", "d8/deb/md_docs_2api_2json.html#autotoc_md278", null ],
        [ "cwist_json_begin_object_key", "d8/deb/md_docs_2api_2json.html#autotoc_md279", null ],
        [ "cwist_json_add_string", "d8/deb/md_docs_2api_2json.html#autotoc_md280", null ],
        [ "cwist_json_add_int", "d8/deb/md_docs_2api_2json.html#autotoc_md281", null ],
        [ "cwist_json_add_bool", "d8/deb/md_docs_2api_2json.html#autotoc_md282", null ],
        [ "cwist_json_add_null", "d8/deb/md_docs_2api_2json.html#autotoc_md283", null ],
        [ "cwist_json_add_int64", "d8/deb/md_docs_2api_2json.html#autotoc_md284", null ],
        [ "cwist_json_add_uint64", "d8/deb/md_docs_2api_2json.html#autotoc_md285", null ],
        [ "cwist_json_add_double", "d8/deb/md_docs_2api_2json.html#autotoc_md286", null ],
        [ "cwist_json_add_raw", "d8/deb/md_docs_2api_2json.html#autotoc_md287", null ],
        [ "cwist_json_begin_array / cwist_json_end_array", "d8/deb/md_docs_2api_2json.html#autotoc_md288", null ],
        [ "cwist_json_get_raw", "d8/deb/md_docs_2api_2json.html#autotoc_md289", null ],
        [ "cwist_json_builder_destroy", "d8/deb/md_docs_2api_2json.html#autotoc_md290", null ]
      ] ],
      [ "Example", "d8/deb/md_docs_2api_2json.html#autotoc_md291", null ]
    ] ],
    [ "Live message runtime (experimental)", "db/dbb/md_docs_2api_2livemsg.html", [
      [ "Minimal server", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md293", null ],
      [ "Configuration", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md294", null ],
      [ "Message and result ownership", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md295", null ],
      [ "Replies, push, and backpressure", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md296", null ],
      [ "External signaling and embedding", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md297", null ],
      [ "Validation", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md298", null ]
    ] ],
    [ "Middleware API", "da/dbc/md_docs_2api_2middleware.html", [
      [ "Functions", "da/dbc/md_docs_2api_2middleware.html#autotoc_md300", [
        [ "cwist_app_use", "da/dbc/md_docs_2api_2middleware.html#autotoc_md301", null ]
      ] ],
      [ "Built-in Middlewares", "da/dbc/md_docs_2api_2middleware.html#autotoc_md302", [
        [ "Request ID Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md303", null ],
        [ "Access Log Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md304", [
          [ "Async log output", "da/dbc/md_docs_2api_2middleware.html#autotoc_md305", null ]
        ] ],
        [ "Rate Limiter Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md306", null ],
        [ "Redis-backed shared rate limiter", "da/dbc/md_docs_2api_2middleware.html#autotoc_md307", null ],
        [ "Session Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md308", null ],
        [ "CORS Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md309", null ],
        [ "Prometheus Metrics Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md310", null ],
        [ "JWT Auth Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md311", null ],
        [ "Compression Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md312", null ],
        [ "OpenTelemetry Tracing Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md313", null ]
      ] ],
      [ "Creating Custom Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md314", null ]
    ] ],
    [ "ORM API", "da/df8/md_docs_2api_2orm.html", [
      [ "Types and Enums", "da/df8/md_docs_2api_2orm.html#autotoc_md316", [
        [ "cwist_orm_t", "da/df8/md_docs_2api_2orm.html#autotoc_md317", null ],
        [ "cwist_orm_dialect_t", "da/df8/md_docs_2api_2orm.html#autotoc_md318", null ],
        [ "cwist_orm_value_type_t", "da/df8/md_docs_2api_2orm.html#autotoc_md319", null ],
        [ "cwist_orm_value_t", "da/df8/md_docs_2api_2orm.html#autotoc_md320", null ],
        [ "cwist_orm_result_t", "da/df8/md_docs_2api_2orm.html#autotoc_md321", null ]
      ] ],
      [ "Socket Transport", "da/df8/md_docs_2api_2orm.html#autotoc_md322", [
        [ "cwist_db_transfer_sqlite_to_socket", "da/df8/md_docs_2api_2orm.html#autotoc_md323", null ],
        [ "cwist_orm_socketpair_cloexec", "da/df8/md_docs_2api_2orm.html#autotoc_md324", null ]
      ] ],
      [ "Lifecycle and Transactions", "da/df8/md_docs_2api_2orm.html#autotoc_md325", [
        [ "cwist_orm_open_socket", "da/df8/md_docs_2api_2orm.html#autotoc_md326", null ],
        [ "cwist_orm_close_socket", "da/df8/md_docs_2api_2orm.html#autotoc_md327", null ],
        [ "cwist_orm_immediate_commit", "da/df8/md_docs_2api_2orm.html#autotoc_md328", null ],
        [ "cwist_orm_use_dialect", "da/df8/md_docs_2api_2orm.html#autotoc_md329", null ],
        [ "cwist_orm_commit", "da/df8/md_docs_2api_2orm.html#autotoc_md330", null ],
        [ "cwist_orm_rollback", "da/df8/md_docs_2api_2orm.html#autotoc_md331", null ]
      ] ],
      [ "Low-Level SQL", "da/df8/md_docs_2api_2orm.html#autotoc_md332", [
        [ "cwist_orm_exec", "da/df8/md_docs_2api_2orm.html#autotoc_md333", null ],
        [ "cwist_orm_query", "da/df8/md_docs_2api_2orm.html#autotoc_md334", null ]
      ] ],
      [ "High-Level CRUD Helpers", "da/df8/md_docs_2api_2orm.html#autotoc_md335", [
        [ "cwist_orm_insert", "da/df8/md_docs_2api_2orm.html#autotoc_md336", null ],
        [ "cwist_orm_update", "da/df8/md_docs_2api_2orm.html#autotoc_md337", null ],
        [ "cwist_orm_delete", "da/df8/md_docs_2api_2orm.html#autotoc_md338", null ],
        [ "cwist_orm_select", "da/df8/md_docs_2api_2orm.html#autotoc_md339", null ]
      ] ],
      [ "INSERT with RETURNING", "da/df8/md_docs_2api_2orm.html#autotoc_md340", [
        [ "cwist_orm_insert_r", "da/df8/md_docs_2api_2orm.html#autotoc_md341", null ],
        [ "Typed RETURNING Functions", "da/df8/md_docs_2api_2orm.html#autotoc_md342", null ]
      ] ],
      [ "Single-Scalar SELECT", "da/df8/md_docs_2api_2orm.html#autotoc_md343", [
        [ "cwist_orm_select_one", "da/df8/md_docs_2api_2orm.html#autotoc_md344", null ],
        [ "Typed Single-Scalar Functions", "da/df8/md_docs_2api_2orm.html#autotoc_md345", null ]
      ] ],
      [ "Column-Typed Result Sets", "da/df8/md_docs_2api_2orm.html#autotoc_md346", [
        [ "cwist_orm_query_typed", "da/df8/md_docs_2api_2orm.html#autotoc_md347", null ],
        [ "cwist_orm_result_free", "da/df8/md_docs_2api_2orm.html#autotoc_md348", null ],
        [ "cwist_orm_result_column_index", "da/df8/md_docs_2api_2orm.html#autotoc_md349", null ],
        [ "cwist_orm_result_cell", "da/df8/md_docs_2api_2orm.html#autotoc_md350", null ]
      ] ],
      [ "Example", "da/df8/md_docs_2api_2orm.html#autotoc_md351", null ]
    ] ],
    [ "Query & URI API", "dc/d49/md_docs_2api_2query.html", null ],
    [ "Realtime Messaging, WebRTC, and Reverse Proxy API", "d7/dd0/md_docs_2api_2realtime-messaging.html", [
      [ "Redis Client (RESP2)", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md357", [
        [ "Types and Callbacks", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md358", null ],
        [ "Single-Connection API", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md359", null ],
        [ "Pooled Redis API", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md360", null ]
      ] ],
      [ "NATS Client", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md361", [
        [ "Types and Functions", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md362", null ]
      ] ],
      [ "WebRTC DataChannel Server", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md363", [
        [ "Types and Callbacks", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md364", null ],
        [ "Context and Connection Functions", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md365", null ]
      ] ],
      [ "Reverse Proxy", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md366", [
        [ "Global Configuration", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md367", null ],
        [ "Rule Registration and Lifecycle", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md368", null ]
      ] ],
      [ "Example", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md369", null ]
    ] ],
    [ "Security, Caching, Configuration, OpenAPI, Sequencing, and Arena API", "da/d54/md_docs_2api_2security-and-ops.html", [
      [ "JWT Authentication", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md371", [
        [ "Types and Constants", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md372", null ],
        [ "Signing, Verification, and Claims Access", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md373", null ],
        [ "Sequenced JWT Chunks", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md374", null ]
      ] ],
      [ "WAF-Lite and Output Sanitization", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md375", null ],
      [ "CSRF Protection", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md376", null ],
      [ "Configuration Management", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md377", null ],
      [ "Big Dumb Reply (BDR) Response Cache", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md378", [
        [ "Types", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md379", null ],
        [ "Functions", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md380", null ]
      ] ],
      [ "OpenAPI 3.1 Generation", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md381", null ],
      [ "Sequenced Fragmentation and Authenticated Envelopes", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md382", [
        [ "Constants and Types", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md383", null ],
        [ "Sequencing and Auth Envelope Functions", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md384", null ]
      ] ],
      [ "Request-Scoped Arena Allocator", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md385", null ],
      [ "Example", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md386", null ]
    ] ],
    [ "Database API", "d5/d11/md_docs_2api_2sql.html", [
      [ "Schema Migrations", "d5/d11/md_docs_2api_2sql.html#autotoc_md395", [
        [ "cwist_db_open", "d5/d11/md_docs_2api_2sql.html#autotoc_md388", null ],
        [ "cwist_db_open_memory", "d5/d11/md_docs_2api_2sql.html#autotoc_md389", null ],
        [ "cwist_db_serialize", "d5/d11/md_docs_2api_2sql.html#autotoc_md390", null ],
        [ "cwist_db_exec", "d5/d11/md_docs_2api_2sql.html#autotoc_md391", null ],
        [ "cwist_db_query", "d5/d11/md_docs_2api_2sql.html#autotoc_md392", null ],
        [ "cwist_db_exec_params", "d5/d11/md_docs_2api_2sql.html#autotoc_md393", null ],
        [ "cwist_db_query_params", "d5/d11/md_docs_2api_2sql.html#autotoc_md394", null ],
        [ "Return codes", "d5/d11/md_docs_2api_2sql.html#autotoc_md396", null ],
        [ "cwist_migration_t", "d5/d11/md_docs_2api_2sql.html#autotoc_md397", null ],
        [ "cwist_migrate_up", "d5/d11/md_docs_2api_2sql.html#autotoc_md398", null ],
        [ "cwist_migrate_down", "d5/d11/md_docs_2api_2sql.html#autotoc_md399", null ],
        [ "cwist_migrate_version", "d5/d11/md_docs_2api_2sql.html#autotoc_md400", null ]
      ] ]
    ] ],
    [ "Server-Sent Events API", "d0/d89/md_docs_2api_2sse.html", [
      [ "Types", "d0/d89/md_docs_2api_2sse.html#autotoc_md402", [
        [ "cwist_sse_event_t", "d0/d89/md_docs_2api_2sse.html#autotoc_md403", null ],
        [ "cwist_sse_stream_t", "d0/d89/md_docs_2api_2sse.html#autotoc_md404", null ]
      ] ],
      [ "Response mode", "d0/d89/md_docs_2api_2sse.html#autotoc_md405", [
        [ "cwist_sse_response_init", "d0/d89/md_docs_2api_2sse.html#autotoc_md406", null ],
        [ "cwist_sse_response_event", "d0/d89/md_docs_2api_2sse.html#autotoc_md407", null ],
        [ "cwist_sse_response_write", "d0/d89/md_docs_2api_2sse.html#autotoc_md408", null ],
        [ "cwist_sse_response_comment", "d0/d89/md_docs_2api_2sse.html#autotoc_md409", null ]
      ] ],
      [ "Stream mode", "d0/d89/md_docs_2api_2sse.html#autotoc_md410", [
        [ "cwist_sse_stream_open", "d0/d89/md_docs_2api_2sse.html#autotoc_md411", null ],
        [ "cwist_sse_stream_send", "d0/d89/md_docs_2api_2sse.html#autotoc_md412", null ],
        [ "cwist_sse_stream_write", "d0/d89/md_docs_2api_2sse.html#autotoc_md413", null ],
        [ "cwist_sse_stream_comment", "d0/d89/md_docs_2api_2sse.html#autotoc_md414", null ],
        [ "cwist_sse_stream_close", "d0/d89/md_docs_2api_2sse.html#autotoc_md415", null ]
      ] ],
      [ "Convenience macros", "d0/d89/md_docs_2api_2sse.html#autotoc_md416", null ],
      [ "Example", "d0/d89/md_docs_2api_2sse.html#autotoc_md417", null ]
    ] ],
    [ "SString API", "db/d14/md_docs_2api_2sstring.html", null ],
    [ "Validation, Templates, JSON Recovery, and Multipart API", "de/dfb/md_docs_2api_2validation-and-templates.html", [
      [ "Declarative Request Binding", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md429", [
        [ "Rule and Field Types", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md430", null ],
        [ "Error Result Types and Macros", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md431", null ],
        [ "Binding Functions", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md432", null ]
      ] ],
      [ "Template Engine", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md433", [
        [ "Diagnostics Types", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md434", null ],
        [ "Render Functions", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md435", null ]
      ] ],
      [ "Strict JSON Validation (Zod)", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md436", [
        [ "Result Types and Functions", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md437", null ]
      ] ],
      [ "Self-Healing JSON Recovery", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md438", [
        [ "Schema, Configuration, and Result Types", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md439", null ],
        [ "Recovery Functions", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md440", null ]
      ] ],
      [ "Multipart Form-Data Parser", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md441", [
        [ "Types and Functions", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md442", null ]
      ] ],
      [ "Example", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md443", null ]
    ] ],
    [ "WASI targets", "d6/d26/md_docs_2api_2wasi.html", [
      [ "Flavour detection", "d6/d26/md_docs_2api_2wasi.html#autotoc_md445", null ],
      [ "WASI 0.2 socket server", "d6/d26/md_docs_2api_2wasi.html#autotoc_md446", null ],
      [ "WASI preview1 (retired)", "d6/d26/md_docs_2api_2wasi.html#autotoc_md447", [
        [ "What the preview1 build did differently", "d6/d26/md_docs_2api_2wasi.html#autotoc_md448", null ],
        [ "Verification (historical)", "d6/d26/md_docs_2api_2wasi.html#autotoc_md449", null ]
      ] ]
    ] ],
    [ "CWIST on the WASM component model", "d8/d77/md_docs_2api_2wasm-component.html", [
      [ "Why", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md451", null ],
      [ "The boundary", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md452", null ],
      [ "Toolchain status (measured 2026-09-21)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md453", null ],
      [ "Evaluated: preview3-shim (2026-09-23)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md454", null ],
      [ "Landed: native async for streaming/SSE (2026-09-23)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md455", null ],
      [ "Resolved: socket request path under wasip3 (audited 2026-09-22)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md456", null ],
      [ "Stages", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md457", null ],
      [ "Browser runtime gate (WASI 0.2)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md458", null ],
      [ "Measured while building stage 2", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md459", null ],
      [ "Non-goals", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md460", null ]
    ] ],
    [ "CWIST on WebAssembly (WASI Component Pipeline)", "d5/d0e/md_docs_2api_2wasm.html", [
      [ "Building", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md462", null ],
      [ "What is in the WASM build", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md463", null ],
      [ "Request dispatch from JS", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md464", null ],
      [ "Databases under WASM", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md465", null ],
      [ "Sessions and cookies", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md466", null ],
      [ "Streaming through the boundary", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md467", null ],
      [ "Runnable example: Service Worker app", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md468", null ],
      [ "Streaming producer (handlers generate the body chunk-by-chunk)", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md469", null ]
    ] ],
    [ "WebSocket API", "db/dc5/md_docs_2api_2websocket.html", [
      [ "Functions", "db/dc5/md_docs_2api_2websocket.html#autotoc_md471", [
        [ "cwist_websocket_upgrade", "db/dc5/md_docs_2api_2websocket.html#autotoc_md472", null ],
        [ "cwist_websocket_upgrade_ex", "db/dc5/md_docs_2api_2websocket.html#autotoc_md473", null ],
        [ "Origin policy", "db/dc5/md_docs_2api_2websocket.html#autotoc_md474", null ],
        [ "cwist_websocket_request", "db/dc5/md_docs_2api_2websocket.html#autotoc_md475", null ],
        [ "cwist_websocket_receive", "db/dc5/md_docs_2api_2websocket.html#autotoc_md476", null ],
        [ "cwist_websocket_send", "db/dc5/md_docs_2api_2websocket.html#autotoc_md477", null ]
      ] ],
      [ "Opcode Types", "db/dc5/md_docs_2api_2websocket.html#autotoc_md478", null ],
      [ "Integration with cwist_app", "db/dc5/md_docs_2api_2websocket.html#autotoc_md479", null ],
      [ "Async (C1M) WebSocket API", "db/dc5/md_docs_2api_2websocket.html#autotoc_md480", [
        [ "cwist_app_ws_async", "db/dc5/md_docs_2api_2websocket.html#autotoc_md481", null ],
        [ "cwist_app_ws_async_ex", "db/dc5/md_docs_2api_2websocket.html#autotoc_md482", null ],
        [ "cwist_ws_on_message_t", "db/dc5/md_docs_2api_2websocket.html#autotoc_md483", null ],
        [ "cwist_websocket_async_send", "db/dc5/md_docs_2api_2websocket.html#autotoc_md484", null ],
        [ "cwist_websocket_async_close", "db/dc5/md_docs_2api_2websocket.html#autotoc_md485", null ]
      ] ],
      [ "GraphQL subscriptions (graphql-ws)", "db/dc5/md_docs_2api_2websocket.html#autotoc_md486", [
        [ "cwist_app_graphql_ws", "db/dc5/md_docs_2api_2websocket.html#autotoc_md487", null ]
      ] ],
      [ "Running your own reactor", "db/dc5/md_docs_2api_2websocket.html#autotoc_md488", [
        [ "cwist_reactor_ignore_global_shutdown", "db/dc5/md_docs_2api_2websocket.html#autotoc_md489", null ],
        [ "Teardown order", "db/dc5/md_docs_2api_2websocket.html#autotoc_md490", null ]
      ] ]
    ] ],
    [ "Deferred HTTP ownership under full GC", "df/dc5/md_docs_2async-gc-ownership.html", [
      [ "Handoff sequence", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md492", null ],
      [ "Ownership inventory", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md493", [
        [ "Borrowed and external state", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md494", null ]
      ] ],
      [ "HTTP/2 queue ownership", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md495", null ],
      [ "Verification and limits", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md496", null ],
      [ "Scheduler and IO queue ownership", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md497", null ]
    ] ],
    [ "Compile-time build options", "d5/d9e/md_docs_2build-options.html", null ],
    [ "C1M file limits", "db/d4d/md_docs_2c1m-file-limits.html", [
      [ "Cause", "db/d4d/md_docs_2c1m-file-limits.html#autotoc_md500", null ],
      [ "Change", "db/d4d/md_docs_2c1m-file-limits.html#autotoc_md501", null ],
      [ "Tuning", "db/d4d/md_docs_2c1m-file-limits.html#autotoc_md502", null ],
      [ "Checks", "db/d4d/md_docs_2c1m-file-limits.html#autotoc_md503", null ]
    ] ],
    [ "Classic pool burst starvation (#25 follow-up)", "d9/d56/md_docs_2classic-pool-starvation.html", [
      [ "Cause and change", "d9/d56/md_docs_2classic-pool-starvation.html#autotoc_md505", null ],
      [ "Deterministic regression", "d9/d56/md_docs_2classic-pool-starvation.html#autotoc_md506", null ],
      [ "Validation status", "d9/d56/md_docs_2classic-pool-starvation.html#autotoc_md507", null ],
      [ "HTTP measurements and limits", "d9/d56/md_docs_2classic-pool-starvation.html#autotoc_md508", null ]
    ] ],
    [ "RFC conformance audit", "dc/dd8/md_docs_2conformance_2rfc-audit.html", [
      [ "HTTP semantics and HTTP/1.1 (RFC 9110, 9111, 9112)", "dc/dd8/md_docs_2conformance_2rfc-audit.html#autotoc_md510", null ],
      [ "HTTP/2 (RFC 9113) and HPACK (RFC 7541)", "dc/dd8/md_docs_2conformance_2rfc-audit.html#autotoc_md511", null ],
      [ "HTTP/3 (RFC 9114), QPACK (RFC 9204), QUIC (RFC 9000, 9001, 9368)", "dc/dd8/md_docs_2conformance_2rfc-audit.html#autotoc_md512", null ],
      [ "WebSocket (RFC 6455)", "dc/dd8/md_docs_2conformance_2rfc-audit.html#autotoc_md513", null ]
    ] ],
    [ "Cooperative queuing in the C1M reactor's batch drain (issue #25)", "d1/ddd/md_docs_2cooperative-queuing.html", [
      [ "Background", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md515", null ],
      [ "The gap", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md516", null ],
      [ "The fix", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md517", null ],
      [ "Measured effect", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md518", null ],
      [ "What this does not fix", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md519", null ],
      [ "Tuning", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md520", null ]
    ] ],
    [ "ADR-0001: Restore HTTP response caching through an explicit public FIXED contract", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html", [
      [ "Context", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md522", null ],
      [ "Decision", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md523", [
        [ "1. One parsed eligibility boundary", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md524", null ],
        [ "2. Cache representations, not wire responses", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md525", null ],
        [ "3. Isolate ownership, provenance and capacity", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md526", null ],
        [ "4. Make the compatibility change explicit", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md527", null ]
      ] ],
      [ "Alternatives considered", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md528", null ],
      [ "Consequences", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md529", null ],
      [ "Implementation and release gates", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md530", null ],
      [ "Evidence and source anchors", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md531", null ]
    ] ],
    [ "ADR-0002: TLS certificate hot reload keeps the session-ticket key (STEK) unchanged", "d1/dd3/md_docs_2decisions_20002-tls-hot-reload-stek.html", [
      [ "Context", "d1/dd3/md_docs_2decisions_20002-tls-hot-reload-stek.html#autotoc_md533", null ],
      [ "Decision", "d1/dd3/md_docs_2decisions_20002-tls-hot-reload-stek.html#autotoc_md534", null ],
      [ "Consequences", "d1/dd3/md_docs_2decisions_20002-tls-hot-reload-stek.html#autotoc_md535", null ]
    ] ],
    [ "Prebuilt release assets", "d1/da3/md_docs_2deployment_2release-assets.html", [
      [ "Release branch policy", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md538", null ],
      [ "Platform coverage in release notes", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md539", null ],
      [ "Using a fat bundle", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md540", null ],
      [ "Using the amalgamation", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md541", null ],
      [ "Re-running", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md542", null ]
    ] ],
    [ "Deploy the WASI 0.2 example with Wasmtime", "db/de3/md_docs_2deployment_2wasmtime-appliance.html", [
      [ "Scope and safety", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md544", null ],
      [ "1. Build a known revision", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md545", null ],
      [ "2. Separate the artifact from state", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md546", null ],
      [ "3. Start and verify", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md547", null ],
      [ "4. Restart, back up, and restore", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md548", null ],
      [ "Before adapting this for production", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md549", null ]
    ] ],
    [ "Zero-downtime restart via socket handoff", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html", [
      [ "Requirements", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md551", null ],
      [ "Handoff sequence", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md552", null ],
      [ "systemd integration", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md553", null ],
      [ "UDP and HTTP/3", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md554", null ],
      [ "Verifying a deploy", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md555", null ]
    ] ],
    [ "Durable queue required gate", "d3/dd5/md_docs_2durable-queue-gate.html", [
      [ "Local runs", "d3/dd5/md_docs_2durable-queue-gate.html#autotoc_md557", null ],
      [ "Isolated integration gate", "d3/dd5/md_docs_2durable-queue-gate.html#autotoc_md558", null ],
      [ "CI", "d3/dd5/md_docs_2durable-queue-gate.html#autotoc_md559", null ]
    ] ],
    [ "Bare-metal STM32 with CWIST", "de/d87/md_docs_2embedded_2stm32.html", [
      [ "Supported targets and validation", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md561", null ],
      [ "Build the firmware inputs", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md562", null ],
      [ "Port hooks and runtime contract", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md563", null ],
      [ "HTTP over raw lwIP", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md564", null ],
      [ "Memory sizing", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md565", [
        [ "Request arenas", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md566", null ],
        [ "Connections and responses", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md567", null ],
        [ "lwIP pools", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md568", null ]
      ] ],
      [ "HTTPS", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md569", null ],
      [ "Limitations", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md570", null ]
    ] ],
    [ "FIXED endpoint caching: current behavior", "d3/ddd/md_docs_2fixed-cache-status.html", [
      [ "What the runtime actually does today", "d3/ddd/md_docs_2fixed-cache-status.html#autotoc_md572", null ],
      [ "Evidence", "d3/ddd/md_docs_2fixed-cache-status.html#autotoc_md573", null ],
      [ "Why the learning block is not simply moved", "d3/ddd/md_docs_2fixed-cache-status.html#autotoc_md574", null ],
      [ "Recommended handling", "d3/ddd/md_docs_2fixed-cache-status.html#autotoc_md575", null ]
    ] ],
    [ "Full GC: Automatic Resource Reclamation in CWIST", "d9/dd1/md_docs_2GC.html", [
      [ "Motivation", "d9/dd1/md_docs_2GC.html#autotoc_md577", null ],
      [ "Design", "d9/dd1/md_docs_2GC.html#autotoc_md578", [
        [ "1. cwist_full_gc(bool) - the global toggle", "d9/dd1/md_docs_2GC.html#autotoc_md579", null ],
        [ "2. Reclamation engine: libttak epoch GC", "d9/dd1/md_docs_2GC.html#autotoc_md580", null ],
        [ "3. Thread/process exit sweeps", "d9/dd1/md_docs_2GC.html#autotoc_md581", null ],
        [ "4. Pseudo-RAII for handle-like locals", "d9/dd1/md_docs_2GC.html#autotoc_md582", null ],
        [ "5. Transparent malloc interception", "d9/dd1/md_docs_2GC.html#autotoc_md583", null ],
        [ "6. cwist_alloc internals", "d9/dd1/md_docs_2GC.html#autotoc_md584", null ],
        [ "7. Explicit flushes and reclamation", "d9/dd1/md_docs_2GC.html#autotoc_md585", null ]
      ] ],
      [ "Semantics summary", "d9/dd1/md_docs_2GC.html#autotoc_md586", null ],
      [ "Non-goals and notes", "d9/dd1/md_docs_2GC.html#autotoc_md587", null ],
      [ "Known performance caveat", "d9/dd1/md_docs_2GC.html#autotoc_md588", null ]
    ] ],
    [ "HTTP/1.1 pipeline fairness and framing", "d2/dc2/md_docs_2http-reactor-fairness.html", [
      [ "Scope", "d2/dc2/md_docs_2http-reactor-fairness.html#autotoc_md590", null ],
      [ "Behavioral regression tests", "d2/dc2/md_docs_2http-reactor-fairness.html#autotoc_md591", null ],
      [ "Performance claim boundary", "d2/dc2/md_docs_2http-reactor-fairness.html#autotoc_md592", null ],
      [ "Internal API compatibility", "d2/dc2/md_docs_2http-reactor-fairness.html#autotoc_md593", null ]
    ] ],
    [ "HTTP/3 connection migration", "d8/d64/md_docs_2http3-migration.html", [
      [ "Result for issue #407", "d8/d64/md_docs_2http3-migration.html#autotoc_md595", null ],
      [ "Run the test", "d8/d64/md_docs_2http3-migration.html#autotoc_md596", null ],
      [ "Test coverage", "d8/d64/md_docs_2http3-migration.html#autotoc_md597", null ],
      [ "Limits", "d8/d64/md_docs_2http3-migration.html#autotoc_md598", null ]
    ] ],
    [ "CWIST API 레퍼런스", "d3/d38/md_docs_2ko_2api-quickref.html", [
      [ "에러 처리", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md600", [
        [ "make_error", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md601", null ],
        [ "cwist_error_is_ok / cwist_error_is_ok_extern", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md602", null ],
        [ "그 밖에 export한 inline 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md603", null ]
      ] ],
      [ "SString (cwist_sstring)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md604", [
        [ "라이프사이클", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md605", null ],
        [ "핵심 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md606", null ],
        [ "트림", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md607", null ],
        [ "덧붙이기와 복사", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md608", null ],
        [ "비교와 조회", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md609", null ]
      ] ],
      [ "HTTP", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md610", [
        [ "요청 라이프사이클", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md611", null ],
        [ "응답 라이프사이클", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md612", null ],
        [ "헤더 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md613", null ],
        [ "메서드 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md614", null ],
        [ "소켓 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md615", null ]
      ] ],
      [ "세션 매니저", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md616", [
        [ "아레나", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md617", null ],
        [ "공유 세션 (침습형 참조 카운트)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md618", null ],
        [ "매니저", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md619", null ]
      ] ],
      [ "쿼리와 쿠키", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md620", [
        [ "쿼리 맵 (<cwist/net/http/query.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md621", null ],
        [ "쿠키 (<cwist/net/http/cookie.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md622", null ]
      ] ],
      [ "JSON 빌더 (<cwist/core/utils/json_builder.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md623", null ],
      [ "데이터베이스와 커넥션 풀", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md624", [
        [ "SQLite (<cwist/core/db/sql.h>, <cwist/core/db/pool.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md625", null ],
        [ "PostgreSQL (<cwist/core/db/pg.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md626", null ],
        [ "MySQL / MariaDB (<cwist/core/db/mysql.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md627", null ]
      ] ],
      [ "HTTP 클라이언트 (<cwist/net/http/http_client.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md628", null ],
      [ "GraphQL 구독 (<cwist/net/graphql/graphql_ws.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md629", null ],
      [ "Redis와 NATS", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md630", [
        [ "Redis (<cwist/net/redis/cwist_redis.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md631", null ],
        [ "NATS (<cwist/net/nats/cwist_nats.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md632", null ]
      ] ],
      [ "보안, 미들웨어, 텔레메트리 및 헬스 프로브", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md633", [
        [ "JWT (<cwist/security/jwt/jwt.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md634", null ],
        [ "WAF와 CSRF (<cwist/sys/app/waf.h>, <cwist/sys/app/csrf.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md635", null ],
        [ "CORS와 OpenTelemetry (<cwist/sys/app/middleware.h>, <cwist/sys/app/otel.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md636", null ],
        [ "헬스 프로브 (<cwist/sys/health/healthz.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md637", null ]
      ] ],
      [ "영속 작업 큐 (<cwist/sys/job/durable_queue.h>)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md638", null ]
    ] ],
    [ "CWIST API 문서", "dc/d79/md_docs_2ko_2API.html", [
      [ "모듈", "dc/d79/md_docs_2ko_2API.html#autotoc_md640", null ],
      [ "함께 보기", "dc/d79/md_docs_2ko_2API.html#autotoc_md641", null ]
    ] ],
    [ "프레임워크와 앱 API", "da/dc3/md_docs_2ko_2api_2app.html", [
      [ "라우팅", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md648", [
        [ "cwist_app_create", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md643", null ],
        [ "cwist_app_use_https", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md644", null ],
        [ "cwist_app_use_https2 / cwist_use_https2", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md645", null ],
        [ "cwist_app_use_pqc_layer", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md646", null ],
        [ "cwist_app_use_db", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md647", null ],
        [ "cwist_app_get / cwist_app_post", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md649", null ],
        [ "cwist_app_get_ex / _post_ex / _put_ex / _delete_ex / _patch_ex", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md650", null ],
        [ "cwist_app_route_ex", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md651", null ],
        [ "cwist_app_dispatch_memory", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md652", null ],
        [ "cwist_app_ws", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md653", null ],
        [ "cwist_app_ws_ex / cwist_app_ws_opt_ex", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md654", null ],
        [ "cwist_app_ws_allow_origins", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md655", null ],
        [ "cwist_app_ws_set_deflate", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md656", null ],
        [ "cwist_endpoint_opt_t", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md657", null ]
      ] ],
      [ "정적 에셋", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md658", [
        [ "cwist_app_static", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md659", null ]
      ] ],
      [ "에러 처리", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md660", [
        [ "cwist_app_set_error_handler", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md661", null ],
        [ "cwist_app_set_error_handler_ex / cwist_app_register_error_handler_ex", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md662", null ],
        [ "사용하지 않는 변수", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md663", null ]
      ] ],
      [ "헬스 프로브", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md664", [
        [ "cwist_healthz_register_ex", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md665", null ],
        [ "cwist_healthz_add_probe_ex / cwist_healthz_check_kind", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md666", null ]
      ] ],
      [ "gRPC 메서드", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md667", [
        [ "cwist_app_grpc_unary_ex / cwist_app_grpc_stream_ex", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md668", null ]
      ] ],
      [ "동시성과 스레드 안전성", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md669", null ],
      [ "메모리 소유권 규칙", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md670", [
        [ "cwist_app_listen", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md671", null ]
      ] ],
      [ "인메모리 테스트 클라이언트", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md672", [
        [ "cwist_test_client_create / cwist_test_client_destroy", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md673", null ],
        [ "요청 헬퍼", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md674", null ],
        [ "쿠키 저장소", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md675", null ],
        [ "테스트 단언 매크로", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md676", null ]
      ] ]
    ] ],
    [ "쿠키 API", "db/d04/md_docs_2ko_2api_2cookie.html", [
      [ "쿠키 읽기", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md678", [
        [ "cwist_cookie_parse", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md679", null ],
        [ "cwist_cookie_get", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md680", null ]
      ] ],
      [ "쿠키 쓰기", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md681", [
        [ "cwist_cookie_options", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md682", null ],
        [ "cwist_cookie_set", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md683", null ],
        [ "cwist_cookie_set_ex", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md684", null ],
        [ "cwist_cookie_delete", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md685", null ],
        [ "cwist_cookie_delete_ex", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md686", null ]
      ] ],
      [ "인코딩", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md687", [
        [ "cwist_cookie_encode", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md688", null ],
        [ "cwist_cookie_decode", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md689", null ]
      ] ],
      [ "예제", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md690", null ]
    ] ],
    [ "데이터베이스 드라이버, 풀, 마이그레이션, 동기화 및 암호화 API", "d7/d31/md_docs_2ko_2api_2db-drivers.html", [
      [ "SQLite 커넥션 풀", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md692", [
        [ "cwist_db_pool_t", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md693", null ],
        [ "cwist_db_pool_create", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md694", null ],
        [ "cwist_db_pool_destroy", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md695", null ],
        [ "cwist_db_pool_destroy_timeout", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md696", null ],
        [ "cwist_db_pool_acquire / cwist_db_pool_acquire_timeout", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md697", null ],
        [ "cwist_db_pool_release / cwist_db_pool_in_use", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md698", null ],
        [ "cwist_db_pool_exec / cwist_db_pool_query", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md699", null ]
      ] ],
      [ "PostgreSQL 클라이언트 드라이버", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md700", [
        [ "cwist_pg_t / cwist_pg_pool_t", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md701", null ],
        [ "cwist_pg_connect / cwist_pg_disconnect / cwist_pg_is_connected", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md702", null ],
        [ "cwist_pg_exec / cwist_pg_exec_params", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md703", null ],
        [ "cwist_pg_begin / cwist_pg_commit / cwist_pg_rollback / cwist_pg_last_error", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md704", null ],
        [ "cwist_pg_ping / cwist_pg_set_timeout_ms", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md705", null ],
        [ "PostgreSQL 커넥션 풀", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md706", null ]
      ] ],
      [ "MySQL / MariaDB 클라이언트 드라이버", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md707", [
        [ "cwist_mysql_t / cwist_mysql_pool_t", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md708", null ],
        [ "cwist_mysql_connect / cwist_mysql_disconnect / cwist_mysql_is_connected", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md709", null ],
        [ "cwist_mysql_exec / cwist_mysql_exec_params", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md710", null ],
        [ "cwist_mysql_begin / cwist_mysql_commit / cwist_mysql_rollback / cwist_mysql_last_error", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md711", null ],
        [ "cwist_mysql_ping", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md712", null ],
        [ "MySQL / MariaDB 커넥션 풀", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md713", null ]
      ] ],
      [ "스키마 마이그레이션", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md714", [
        [ "반환 코드", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md715", null ],
        [ "cwist_migration_t", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md716", null ],
        [ "cwist_migrate_up / cwist_migrate_down / cwist_migrate_version", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md717", null ]
      ] ],
      [ "NukeDB 영속 미러", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md718", [
        [ "반환 코드", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md719", null ],
        [ "cwist_nuke_db_t", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md720", null ],
        [ "생명주기 및 동기화 함수", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md721", null ],
        [ "cwist_nuke_serialize / cwist_nuke_deserialize", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md722", null ]
      ] ],
      [ "데이터베이스 블롭 암호화", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md723", [
        [ "상수", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md724", null ],
        [ "cwist_db_crypt_ctx_t", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md725", null ],
        [ "cwist_db_crypt_seal / cwist_db_crypt_open / cwist_db_crypt_open_legacy", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md726", null ]
      ] ],
      [ "서버 간 데이터베이스 동기화", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md727", [
        [ "상수", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md728", null ],
        [ "cwist_db_sync_serve / cwist_db_sync_pull", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md729", null ]
      ] ],
      [ "예제", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md730", null ]
    ] ],
    [ "GraphQL 및 구독 API", "d9/d3a/md_docs_2ko_2api_2graphql.html", [
      [ "쿼리 및 뮤테이션", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md732", [
        [ "제한 상수 및 타입", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md733", null ],
        [ "스키마 및 실행 함수", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md734", null ]
      ] ],
      [ "구독 (graphql-transport-ws)", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md735", [
        [ "상수 및 타입", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md736", null ],
        [ "엔드포인트 생명주기 및 등록", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md737", null ],
        [ "저수준 업그레이드 및 리액터 연결", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md738", null ],
        [ "이벤트 소스와 브로커 발행", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md739", null ]
      ] ],
      [ "예제", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md740", null ]
    ] ],
    [ "gRPC 및 Protobuf API", "d7/d3b/md_docs_2ko_2api_2grpc.html", [
      [ "서버 및 프레이밍", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md742", [
        [ "cwist_grpc_status_t", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md743", null ],
        [ "핵심 타입 및 콜백", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md744", null ],
        [ "메시지 인코딩, 디코딩 및 응답", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md745", null ],
        [ "스트림 조작 및 메타데이터", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md746", null ],
        [ "앱 등록, 내장 서비스 및 HTTP/2 훅", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md747", null ]
      ] ],
      [ "gRPC 클라이언트", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md748", [
        [ "cwist_grpc_client_options", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md749", null ],
        [ "클라이언트 및 호출 함수", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md750", null ]
      ] ],
      [ "gRPC 클라이언트 채널", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md751", [
        [ "정책, 상태 및 옵션", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md752", null ],
        [ "채널 함수", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md753", null ]
      ] ],
      [ "Protobuf 와이어 헬퍼", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md754", [
        [ "타입 및 상수", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md755", null ],
        [ "라이터 함수", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md756", null ],
        [ "리더, 비트 로드 및 ZigZag 헬퍼", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md757", null ]
      ] ],
      [ "예제", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md758", null ]
    ] ],
    [ "HTML 컴포넌트, 스코프 CSS, 프래그먼트, 에셋", "d1/df9/md_docs_2ko_2api_2html.html", [
      [ "컴포넌트", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md760", [
        [ "cwist_html_component_create / cwist_html_component_destroy", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md761", null ],
        [ "cwist_html_component_instantiate", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md762", null ]
      ] ],
      [ "스코프 CSS", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md763", [
        [ "cwist_css_scope_init / cwist_css_scope_destroy", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md764", null ],
        [ "cwist_css_scope_class", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md765", null ],
        [ "cwist_css_scope_add_rule", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md766", null ],
        [ "cwist_css_scope_generate_stylesheet", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md767", null ]
      ] ],
      [ "HTML over the wire", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md768", [
        [ "cwist_http_request_wants_fragment / cwist_http_request_fragment_target", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md769", null ],
        [ "cwist_http_response_set_view", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md770", null ],
        [ "cwist_http_response_set_html", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md771", null ],
        [ "cwist_http_response_add_oob", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md772", null ],
        [ "cwist_http_response_html_redirect", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md773", null ],
        [ "핸들러 예제", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md774", null ]
      ] ],
      [ "에셋 파이프라인", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md775", [
        [ "cwist_css_minify / cwist_css_bundle", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md776", null ],
        [ "cwist_app_asset_add / cwist_app_asset_add_file / cwist_app_asset_url", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md777", null ],
        [ "한데 묶기", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md778", null ]
      ] ],
      [ "WASM에서 같은 뷰 렌더링하기", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md779", null ],
      [ "예제", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md780", null ]
    ] ],
    [ "HTTP 코어 API", "db/ddd/md_docs_2ko_2api_2http.html", [
      [ "상수", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md782", [
        [ "cwist_http_request_create", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md783", null ],
        [ "cwist_http_parse_request", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md784", null ],
        [ "cwist_http_receive_request", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md785", null ],
        [ "cwist_http_response_create", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md786", null ],
        [ "cwist_http_response_send_file", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md787", null ],
        [ "cwist_http_header_add", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md788", null ],
        [ "cwist_http_response_header_add", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md789", null ],
        [ "cwist_http_header_get", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md790", null ],
        [ "요청과 응답 필드 접근 함수", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md791", null ],
        [ "cwist_mux_handle_ex / cwist_mux_group_handle_ex", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md792", null ]
      ] ],
      [ "세션", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md793", [
        [ "cwist_session_detach", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md794", null ]
      ] ],
      [ "서버 코어", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md795", [
        [ "Keep-alive 처리", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md796", null ],
        [ "회귀 테스트", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md797", null ],
        [ "cwist_http_server_loop", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md798", null ],
        [ "cwist_accept_socket", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md799", null ],
        [ "cwist_http_continuation_shed_count", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md800", null ]
      ] ],
      [ "보안 헤더", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md801", [
        [ "cwist_http_response_add_security_headers", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md802", null ],
        [ "cwist_http_response_add_hsts", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md803", null ]
      ] ]
    ] ],
    [ "HTTP/3 서버, HTTP/3 클라이언트 및 HTTP 클라이언트 API", "d0/d31/md_docs_2ko_2api_2http3-client.html", [
      [ "HTTP/3 클라이언트", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md805", [
        [ "타입", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md806", null ],
        [ "생명주기 및 설정", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md807", null ],
        [ "요청 실행 및 데이터그램", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md808", null ],
        [ "WebTransport 클라이언트", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md809", null ]
      ] ],
      [ "HTTP/3 서버", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md810", [
        [ "상수, 콜백 및 컨텍스트", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md811", null ],
        [ "생명주기, 핫 리로드 및 이벤트 루프", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md812", null ],
        [ "0-RTT, 푸시 및 스트림 우선순위", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md813", null ],
        [ "서버 데이터그램", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md814", null ],
        [ "서버 WebTransport", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md815", null ],
        [ "진단 및 네트워크 복원력 타임아웃", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md816", null ]
      ] ],
      [ "통합 HTTP/1.1 및 HTTP/2 클라이언트", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md817", [
        [ "함수", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md818", null ]
      ] ],
      [ "예제", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md819", null ]
    ] ],
    [ "HTTPS API", "d2/d2f/md_docs_2ko_2api_2https.html", [
      [ "애플리케이션에서 HTTP/3 사용하기", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md827", [
        [ "cwist_https_init_context", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md821", null ],
        [ "cwist_https_init_context_with_options", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md822", null ],
        [ "cwist_https_accept", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md823", null ],
        [ "cwist_https_send_response", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md824", null ],
        [ "cwist_https_connection_uses_http2", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md825", null ],
        [ "cwist_http2_serve_connection", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md826", null ],
        [ "cwist_app_http3_context", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md828", null ],
        [ "cwist_http3_request_conn", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md829", null ]
      ] ]
    ] ],
    [ "작업 큐, 비동기 I/O, io_uring SQPOLL 및 lwIP 포트 API", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html", [
      [ "영속 작업 큐", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md831", [
        [ "타입 및 옵션", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md832", null ],
        [ "큐 생명주기 및 작업 조작", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md833", null ]
      ] ],
      [ "백그라운드 스케줄러", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md834", [
        [ "타입 및 함수", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md835", null ]
      ] ],
      [ "플랫폼 독립 비동기 I/O 큐", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md836", [
        [ "타입 및 함수", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md837", null ]
      ] ],
      [ "Linux io_uring SQPOLL 엔진", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md838", [
        [ "타입 및 함수", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md839", null ]
      ] ],
      [ "lwIP 원시 TCP 어댑터", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md840", [
        [ "설정, 상태 및 통계 타입", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md841", null ],
        [ "리스너 및 TLS 함수", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md842", null ]
      ] ],
      [ "예제", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md843", null ]
    ] ],
    [ "JSON 빌더 API", "d8/d3f/md_docs_2ko_2api_2json.html", [
      [ "키", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md845", null ],
      [ "함수", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md846", [
        [ "cwist_json_builder_create", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md847", null ],
        [ "cwist_json_begin_object / cwist_json_end_object", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md848", null ],
        [ "cwist_json_begin_object_key", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md849", null ],
        [ "cwist_json_add_string", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md850", null ],
        [ "cwist_json_add_int", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md851", null ],
        [ "cwist_json_add_bool", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md852", null ],
        [ "cwist_json_add_null", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md853", null ],
        [ "cwist_json_add_int64", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md854", null ],
        [ "cwist_json_add_uint64", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md855", null ],
        [ "cwist_json_add_double", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md856", null ],
        [ "cwist_json_add_raw", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md857", null ],
        [ "cwist_json_begin_array / cwist_json_end_array", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md858", null ],
        [ "cwist_json_get_raw", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md859", null ],
        [ "cwist_json_builder_destroy", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md860", null ]
      ] ],
      [ "예제", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md861", null ]
    ] ],
    [ "라이브 메시지 런타임(실험적)", "d2/daa/md_docs_2ko_2api_2livemsg.html", [
      [ "최소 서버", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md863", null ],
      [ "설정", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md864", null ],
      [ "메시지와 결과의 소유권", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md865", null ],
      [ "응답, 푸시, 백프레셔", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md866", null ],
      [ "외부 시그널링과 임베딩", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md867", null ],
      [ "검증", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md868", null ]
    ] ],
    [ "미들웨어 API", "d5/d3e/md_docs_2ko_2api_2middleware.html", [
      [ "함수", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md870", [
        [ "cwist_app_use", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md871", null ]
      ] ],
      [ "내장 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md872", [
        [ "Request ID 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md873", null ],
        [ "액세스 로그 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md874", [
          [ "비동기 로그 출력", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md875", null ]
        ] ],
        [ "속도 제한 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md876", null ],
        [ "Redis 기반 공유 속도 제한", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md877", null ],
        [ "세션 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md878", null ],
        [ "CORS 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md879", null ],
        [ "Prometheus 메트릭 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md880", null ],
        [ "JWT 인증 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md881", null ],
        [ "압축 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md882", null ],
        [ "OpenTelemetry 트레이싱 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md883", null ]
      ] ],
      [ "커스텀 미들웨어 만들기", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md884", null ]
    ] ],
    [ "ORM API", "dd/d0e/md_docs_2ko_2api_2orm.html", [
      [ "타입 및 열거형", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md886", [
        [ "cwist_orm_t", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md887", null ],
        [ "cwist_orm_dialect_t", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md888", null ],
        [ "cwist_orm_value_type_t", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md889", null ],
        [ "cwist_orm_value_t", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md890", null ],
        [ "cwist_orm_result_t", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md891", null ]
      ] ],
      [ "소켓 전송", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md892", [
        [ "cwist_db_transfer_sqlite_to_socket", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md893", null ],
        [ "cwist_orm_socketpair_cloexec", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md894", null ]
      ] ],
      [ "생명주기 및 트랜잭션", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md895", [
        [ "cwist_orm_open_socket", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md896", null ],
        [ "cwist_orm_close_socket", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md897", null ],
        [ "cwist_orm_immediate_commit", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md898", null ],
        [ "cwist_orm_use_dialect", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md899", null ],
        [ "cwist_orm_commit", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md900", null ],
        [ "cwist_orm_rollback", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md901", null ]
      ] ],
      [ "저수준 SQL", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md902", [
        [ "cwist_orm_exec", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md903", null ],
        [ "cwist_orm_query", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md904", null ]
      ] ],
      [ "고수준 CRUD 헬퍼", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md905", [
        [ "cwist_orm_insert", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md906", null ],
        [ "cwist_orm_update", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md907", null ],
        [ "cwist_orm_delete", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md908", null ],
        [ "cwist_orm_select", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md909", null ]
      ] ],
      [ "RETURNING 포함 INSERT", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md910", [
        [ "cwist_orm_insert_r", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md911", null ],
        [ "타입별 RETURNING 함수", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md912", null ]
      ] ],
      [ "단일 스칼라 SELECT", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md913", [
        [ "cwist_orm_select_one", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md914", null ],
        [ "타입별 단일 스칼라 함수", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md915", null ]
      ] ],
      [ "컬럼 타입 보존 결과 집합", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md916", [
        [ "cwist_orm_query_typed", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md917", null ],
        [ "cwist_orm_result_free", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md918", null ],
        [ "cwist_orm_result_column_index", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md919", null ],
        [ "cwist_orm_result_cell", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md920", null ]
      ] ],
      [ "예제", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md921", null ]
    ] ],
    [ "쿼리와 URI API", "dd/da8/md_docs_2ko_2api_2query.html", null ],
    [ "실시간 메시징, WebRTC 및 리버스 프록시 API", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html", [
      [ "Redis 클라이언트 (RESP2)", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md927", [
        [ "타입 및 콜백", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md928", null ],
        [ "단일 연결 API", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md929", null ],
        [ "커넥션 풀 Redis API", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md930", null ]
      ] ],
      [ "NATS 클라이언트", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md931", [
        [ "타입 및 함수", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md932", null ]
      ] ],
      [ "WebRTC DataChannel 서버", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md933", [
        [ "타입 및 콜백", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md934", null ],
        [ "컨텍스트 및 연결 함수", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md935", null ]
      ] ],
      [ "리버스 프록시", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md936", [
        [ "전역 설정", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md937", null ],
        [ "규칙 등록 및 생명주기", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md938", null ]
      ] ],
      [ "예제", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md939", null ]
    ] ],
    [ "보안, 캐싱, 설정, OpenAPI, 시퀀싱 및 아레나 API", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html", [
      [ "JWT 인증", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md941", [
        [ "타입 및 상수", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md942", null ],
        [ "서명, 검증 및 클레임 조회", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md943", null ],
        [ "시퀀스 기반 JWT 청크", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md944", null ]
      ] ],
      [ "WAF-Lite 및 출력 새니타이징", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md945", null ],
      [ "CSRF 보호", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md946", null ],
      [ "설정 관리", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md947", null ],
      [ "Big Dumb Reply (BDR) 응답 캐시", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md948", [
        [ "타입", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md949", null ],
        [ "함수", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md950", null ]
      ] ],
      [ "OpenAPI 3.1 생성", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md951", null ],
      [ "시퀀스 분할 및 인증 봉투", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md952", [
        [ "상수 및 타입", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md953", null ],
        [ "시퀀싱 및 인증 봉투 함수", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md954", null ]
      ] ],
      [ "요청 단위 아레나 할당기", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md955", null ],
      [ "예제", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md956", null ]
    ] ],
    [ "데이터베이스 API", "d5/d75/md_docs_2ko_2api_2sql.html", [
      [ "스키마 마이그레이션", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md965", [
        [ "cwist_db_open", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md958", null ],
        [ "cwist_db_open_memory", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md959", null ],
        [ "cwist_db_serialize", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md960", null ],
        [ "cwist_db_exec", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md961", null ],
        [ "cwist_db_query", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md962", null ],
        [ "cwist_db_exec_params", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md963", null ],
        [ "cwist_db_query_params", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md964", null ],
        [ "반환 코드", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md966", null ],
        [ "cwist_migration_t", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md967", null ],
        [ "cwist_migrate_up", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md968", null ],
        [ "cwist_migrate_down", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md969", null ],
        [ "cwist_migrate_version", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md970", null ]
      ] ]
    ] ],
    [ "Server-Sent Events API", "d3/df7/md_docs_2ko_2api_2sse.html", [
      [ "타입", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md972", [
        [ "cwist_sse_event_t", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md973", null ],
        [ "cwist_sse_stream_t", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md974", null ]
      ] ],
      [ "응답 모드", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md975", [
        [ "cwist_sse_response_init", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md976", null ],
        [ "cwist_sse_response_event", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md977", null ],
        [ "cwist_sse_response_write", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md978", null ],
        [ "cwist_sse_response_comment", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md979", null ]
      ] ],
      [ "스트림 모드", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md980", [
        [ "cwist_sse_stream_open", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md981", null ],
        [ "cwist_sse_stream_send", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md982", null ],
        [ "cwist_sse_stream_write", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md983", null ],
        [ "cwist_sse_stream_comment", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md984", null ],
        [ "cwist_sse_stream_close", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md985", null ]
      ] ],
      [ "편의 매크로", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md986", null ],
      [ "예제", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md987", null ]
    ] ],
    [ "SString API", "d6/d66/md_docs_2ko_2api_2sstring.html", null ],
    [ "검증, 템플릿, JSON 복구 및 멀티파트 API", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html", [
      [ "선언적 요청 바인딩", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md999", [
        [ "규칙 및 필드 타입", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1000", null ],
        [ "오류 결과 타입 및 매크로", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1001", null ],
        [ "바인딩 함수", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1002", null ]
      ] ],
      [ "템플릿 엔진", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1003", [
        [ "진단 타입", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1004", null ],
        [ "렌더링 함수", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1005", null ]
      ] ],
      [ "엄격한 JSON 검증 (Zod)", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1006", [
        [ "결과 타입 및 함수", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1007", null ]
      ] ],
      [ "자가 복구 JSON 계층", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1008", [
        [ "스키마, 설정 및 결과 타입", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1009", null ],
        [ "복구 함수", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1010", null ]
      ] ],
      [ "멀티파트 폼 데이터 파서", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1011", [
        [ "타입 및 함수", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1012", null ]
      ] ],
      [ "예제", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md1013", null ]
    ] ],
    [ "WASI 타깃", "d0/d3c/md_docs_2ko_2api_2wasi.html", [
      [ "종류 감지", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md1015", null ],
      [ "WASI 0.2 소켓 서버", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md1016", null ],
      [ "WASI preview1 (지원 종료)", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md1017", [
        [ "preview1 빌드에서 달랐던 점", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md1018", null ],
        [ "검증 (과거 기록)", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md1019", null ]
      ] ]
    ] ],
    [ "WASM 컴포넌트 모델에서 동작하는 CWIST", "dd/d41/md_docs_2ko_2api_2wasm-component.html", [
      [ "배경", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md1021", null ],
      [ "경계", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md1022", null ],
      [ "툴체인 현황 (2026-09-21 측정)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md1023", null ],
      [ "평가 완료: preview3-shim (2026-09-23)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md1024", null ],
      [ "반영 완료: 스트리밍과 SSE용 네이티브 async (2026-09-23)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md1025", null ],
      [ "해결됨: wasip3의 소켓 요청 경로 (2026-09-22 조사)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md1026", null ],
      [ "단계", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md1027", null ],
      [ "브라우저 런타임 게이트 (WASI 0.2)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md1028", null ],
      [ "2단계를 구현하며 확인한 사실", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md1029", null ],
      [ "비목표", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md1030", null ]
    ] ],
    [ "WebAssembly에서 동작하는 CWIST (WASI 컴포넌트 파이프라인)", "d2/d56/md_docs_2ko_2api_2wasm.html", [
      [ "빌드", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md1032", null ],
      [ "WASM 빌드에 들어가는 것", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md1033", null ],
      [ "JS에서 요청 디스패치하기", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md1034", null ],
      [ "WASM에서의 데이터베이스", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md1035", null ],
      [ "세션과 쿠키", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md1036", null ],
      [ "경계를 넘나드는 스트리밍", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md1037", null ],
      [ "실행 가능한 예제: Service Worker 앱", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md1038", null ],
      [ "스트리밍 프로듀서 (핸들러가 본문을 청크 단위로 생성)", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md1039", null ]
    ] ],
    [ "WebSocket API", "d7/dec/md_docs_2ko_2api_2websocket.html", [
      [ "함수", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1041", [
        [ "cwist_websocket_upgrade", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1042", null ],
        [ "cwist_websocket_upgrade_ex", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1043", null ],
        [ "Origin 정책", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1044", null ],
        [ "cwist_websocket_request", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1045", null ],
        [ "cwist_websocket_receive", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1046", null ],
        [ "cwist_websocket_send", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1047", null ]
      ] ],
      [ "Opcode 종류", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1048", null ],
      [ "cwist_app과의 연동", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1049", null ],
      [ "비동기 (C1M) WebSocket API", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1050", [
        [ "cwist_app_ws_async", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1051", null ],
        [ "cwist_app_ws_async_ex", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1052", null ],
        [ "cwist_ws_on_message_t", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1053", null ],
        [ "cwist_websocket_async_send", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1054", null ],
        [ "cwist_websocket_async_close", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1055", null ]
      ] ],
      [ "GraphQL 구독 (graphql-ws)", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1056", [
        [ "cwist_app_graphql_ws", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1057", null ]
      ] ],
      [ "리액터를 직접 실행할 때", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1058", [
        [ "cwist_reactor_ignore_global_shutdown", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1059", null ],
        [ "해제 순서", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md1060", null ]
      ] ]
    ] ],
    [ "full GC에서 deferred HTTP의 소유권", "d3/dcc/md_docs_2ko_2async-gc-ownership.html", [
      [ "핸드오프 순서", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md1062", null ],
      [ "소유권 목록", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md1063", [
        [ "빌린 상태와 외부 상태", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md1064", null ]
      ] ],
      [ "HTTP/2 큐 소유권", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md1065", null ],
      [ "검증과 한계", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md1066", null ],
      [ "스케줄러와 IO 큐 소유권", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md1067", null ]
    ] ],
    [ "컴파일 타임 빌드 옵션", "dc/d17/md_docs_2ko_2build-options.html", null ],
    [ "C1M 파일 한도", "db/dc4/md_docs_2ko_2c1m-file-limits.html", [
      [ "원인", "db/dc4/md_docs_2ko_2c1m-file-limits.html#autotoc_md1070", null ],
      [ "변경", "db/dc4/md_docs_2ko_2c1m-file-limits.html#autotoc_md1071", null ],
      [ "튜닝", "db/dc4/md_docs_2ko_2c1m-file-limits.html#autotoc_md1072", null ],
      [ "검사", "db/dc4/md_docs_2ko_2c1m-file-limits.html#autotoc_md1073", null ]
    ] ],
    [ "Classic 풀의 버스트 기아 상태 (#25 후속)", "da/d07/md_docs_2ko_2classic-pool-starvation.html", [
      [ "원인과 변경", "da/d07/md_docs_2ko_2classic-pool-starvation.html#autotoc_md1075", null ],
      [ "결정적 회귀 테스트", "da/d07/md_docs_2ko_2classic-pool-starvation.html#autotoc_md1076", null ],
      [ "검증 상태", "da/d07/md_docs_2ko_2classic-pool-starvation.html#autotoc_md1077", null ],
      [ "HTTP 측정과 한계", "da/d07/md_docs_2ko_2classic-pool-starvation.html#autotoc_md1078", null ]
    ] ],
    [ "RFC 적합성 감사", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html", [
      [ "HTTP 시맨틱과 HTTP/1.1 (RFC 9110, 9111, 9112)", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html#autotoc_md1080", null ],
      [ "HTTP/2 (RFC 9113)와 HPACK (RFC 7541)", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html#autotoc_md1081", null ],
      [ "HTTP/3 (RFC 9114), QPACK (RFC 9204), QUIC (RFC 9000, 9001, 9368)", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html#autotoc_md1082", null ],
      [ "WebSocket (RFC 6455)", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html#autotoc_md1083", null ]
    ] ],
    [ "C1M 리액터 배치 드레인의 협력적 큐잉 (이슈 #25)", "da/d90/md_docs_2ko_2cooperative-queuing.html", [
      [ "배경", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md1085", null ],
      [ "빈틈", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md1086", null ],
      [ "수정", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md1087", null ],
      [ "측정한 효과", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md1088", null ],
      [ "이 수정으로 해결되지 않는 것", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md1089", null ],
      [ "튜닝", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md1090", null ]
    ] ],
    [ "ADR-0001: 명시적인 공개 FIXED 계약으로 HTTP 응답 캐싱 복원하기", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html", [
      [ "배경", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1092", null ],
      [ "결정", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1093", [
        [ "1. 파싱을 거친 단일 자격 경계", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1094", null ],
        [ "2. 와이어 응답이 아니라 표현을 캐시하기", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1095", null ],
        [ "3. 소유권, 출처, 용량 격리하기", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1096", null ],
        [ "4. 호환성 변경을 명시하기", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1097", null ]
      ] ],
      [ "검토한 대안", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1098", null ],
      [ "결과", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1099", null ],
      [ "구현과 릴리스 게이트", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1100", null ],
      [ "근거와 소스 위치", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1101", null ]
    ] ],
    [ "ADR-0002: TLS 인증서 핫 리로드는 세션 티켓 키(STEK)를 바꾸지 않는다", "d1/d8f/md_docs_2ko_2decisions_20002-tls-hot-reload-stek.html", [
      [ "배경", "d1/d8f/md_docs_2ko_2decisions_20002-tls-hot-reload-stek.html#autotoc_md1103", null ],
      [ "결정", "d1/d8f/md_docs_2ko_2decisions_20002-tls-hot-reload-stek.html#autotoc_md1104", null ],
      [ "결과", "d1/d8f/md_docs_2ko_2decisions_20002-tls-hot-reload-stek.html#autotoc_md1105", null ]
    ] ],
    [ "사전 빌드 릴리스 에셋", "da/dcd/md_docs_2ko_2deployment_2release-assets.html", [
      [ "릴리스 브랜치 정책", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md1108", null ],
      [ "릴리스 노트의 플랫폼 지원 범위", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md1109", null ],
      [ "fat 번들 사용하기", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md1110", null ],
      [ "amalgamation 사용하기", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md1111", null ],
      [ "다시 실행하기", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md1112", null ]
    ] ],
    [ "Wasmtime으로 WASI 0.2 예제 배포하기", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html", [
      [ "범위와 안전 수칙", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md1114", null ],
      [ "1. 확인된 리비전 빌드하기", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md1115", null ],
      [ "2. 아티팩트와 상태 분리하기", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md1116", null ],
      [ "3. 시작하고 검증하기", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md1117", null ],
      [ "4. 재시작, 백업, 복원", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md1118", null ],
      [ "프로덕션용으로 바꾸기 전에", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md1119", null ]
    ] ],
    [ "소켓 핸드오프로 무중단 재시작하기", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html", [
      [ "요구 사항", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md1121", null ],
      [ "핸드오프 순서", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md1122", null ],
      [ "systemd 통합", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md1123", null ],
      [ "UDP와 HTTP/3", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md1124", null ],
      [ "배포 검증", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md1125", null ]
    ] ],
    [ "durable 큐 필수 게이트", "dd/dd4/md_docs_2ko_2durable-queue-gate.html", [
      [ "로컬 실행", "dd/dd4/md_docs_2ko_2durable-queue-gate.html#autotoc_md1127", null ],
      [ "격리된 통합 게이트", "dd/dd4/md_docs_2ko_2durable-queue-gate.html#autotoc_md1128", null ],
      [ "CI", "dd/dd4/md_docs_2ko_2durable-queue-gate.html#autotoc_md1129", null ]
    ] ],
    [ "CWIST로 베어메탈 STM32 개발하기", "d4/dc9/md_docs_2ko_2embedded_2stm32.html", [
      [ "지원 타깃과 검증", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1131", null ],
      [ "펌웨어 입력 빌드하기", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1132", null ],
      [ "포트 훅과 런타임 계약", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1133", null ],
      [ "raw lwIP 위의 HTTP", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1134", null ],
      [ "메모리 크기 산정", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1135", [
        [ "요청 아레나", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1136", null ],
        [ "연결과 응답", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1137", null ],
        [ "lwIP 풀", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1138", null ]
      ] ],
      [ "HTTPS", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1139", null ],
      [ "제한 사항", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1140", null ]
    ] ],
    [ "FIXED 엔드포인트 캐싱: 현재 동작", "d7/dab/md_docs_2ko_2fixed-cache-status.html", [
      [ "지금 런타임이 실제로 하는 일", "d7/dab/md_docs_2ko_2fixed-cache-status.html#autotoc_md1142", null ],
      [ "근거", "d7/dab/md_docs_2ko_2fixed-cache-status.html#autotoc_md1143", null ],
      [ "학습 블록을 단순히 옮기지 않는 이유", "d7/dab/md_docs_2ko_2fixed-cache-status.html#autotoc_md1144", null ],
      [ "권장 처리 방법", "d7/dab/md_docs_2ko_2fixed-cache-status.html#autotoc_md1145", null ]
    ] ],
    [ "Full GC: CWIST의 자동 리소스 회수", "d1/dde/md_docs_2ko_2GC.html", [
      [ "동기", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1147", null ],
      [ "설계", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1148", [
        [ "1. cwist_full_gc(bool): 전역 스위치", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1149", null ],
        [ "2. 회수 엔진: libttak 에포크 GC", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1150", null ],
        [ "3. 스레드와 프로세스 종료 스윕", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1151", null ],
        [ "4. 핸들 성격의 지역 변수에 쓰는 의사 RAII", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1152", null ],
        [ "5. 투명한 malloc 가로채기", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1153", null ],
        [ "6. cwist_alloc 내부", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1154", null ],
        [ "7. 명시적 플러시와 회수", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1155", null ]
      ] ],
      [ "동작 요약", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1156", null ],
      [ "목표가 아닌 것과 참고 사항", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1157", null ],
      [ "알려진 성능 주의 사항", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1158", null ]
    ] ],
    [ "HTTP/1.1 파이프라인 공정성과 프레이밍", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html", [
      [ "범위", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html#autotoc_md1160", null ],
      [ "동작 회귀 테스트", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html#autotoc_md1161", null ],
      [ "성능 주장의 범위", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html#autotoc_md1162", null ],
      [ "내부 API 호환성", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html#autotoc_md1163", null ]
    ] ],
    [ "HTTP/3 연결 마이그레이션", "d3/d83/md_docs_2ko_2http3-migration.html", [
      [ "이슈 #407의 결과", "d3/d83/md_docs_2ko_2http3-migration.html#autotoc_md1165", null ],
      [ "테스트 실행", "d3/d83/md_docs_2ko_2http3-migration.html#autotoc_md1166", null ],
      [ "테스트 범위", "d3/d83/md_docs_2ko_2http3-migration.html#autotoc_md1167", null ],
      [ "한계", "d3/d83/md_docs_2ko_2http3-migration.html#autotoc_md1168", null ]
    ] ],
    [ "메인테이너 정책", "d4/df1/md_docs_2ko_2maintaining.html", [
      [ "릴리스 범위", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1170", null ],
      [ "의존성", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1171", [
        [ "main과 LTS는 공식 업스트림 릴리스를 따릅니다", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1172", null ],
        [ "긴급 수정은 patches/에 둡니다", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1173", null ],
        [ "고정 버전 변경은 반드시 알립니다", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1174", null ],
        [ "dev에는 실험적인 포크를 둘 수 있습니다", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1175", null ]
      ] ],
      [ "WebTransport", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1176", null ],
      [ "릴리스 절차", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1177", [
        [ "dev에서 main으로", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1178", null ],
        [ "main 릴리스 태그 만들기", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1179", null ],
        [ "LTS 패치 릴리스", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1180", null ],
        [ "Homebrew 탭", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1181", null ]
      ] ],
      [ "문서 언어", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1182", null ]
    ] ],
    [ "HTTPS C100k 게이트", "dc/d25/md_docs_2ko_2performance_2https-c100k.html", [
      [ "실행 내용", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1184", null ],
      [ "루프백 포트 공간", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1185", null ],
      [ "결과 (2026-10-17, dev)", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1186", null ],
      [ "결과 (2026-10-18, dev): TLS 위의 C1M", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1187", null ],
      [ "결과 (2026-10-11, dev)", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1188", [
        [ "메모리가 쓰이는 곳", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1189", null ]
      ] ],
      [ "단일 호스트에서 게이트 너머로 확장하기", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1190", null ],
      [ "실행 방법", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1191", null ]
    ] ],
    [ "HTTPS 풀 작업 큐: 정적 링과 확장 가능한 링 비교", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html", [
      [ "바뀐 점", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1193", null ],
      [ "환경", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1194", null ],
      [ "1. https_pool_init()만의 RSS", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1195", null ],
      [ "2. 워커 4개, 정상 부하와 churn 부하 (3라운드 교차 실행)", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1196", null ],
      [ "3. 링 확장 강제하기: 워커 1개, 풀 스레드 2개, 동시 연결 6000개", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1197", null ],
      [ "4. 확장 중의 순서와 유실: tests/test_https_pool_queue.c", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1198", null ],
      [ "하지 않은 일과 남은 과제", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1199", null ]
    ] ],
    [ "이슈 #297 시스템 호출 절감 감사 (로컬, 12코어 Ryzen 5600X)", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html", [
      [ "기준 시스템 호출 프로파일", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1201", null ],
      [ "항목별 결과", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1202", [
        [ "1.1 io_uring multishot accept: 부정적 (되돌림)", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1203", null ],
        [ "1.2 더 큰 SQE 배치와 io_uring_enter 줄이기: 이미 구현됨, 나머지는 보류", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1204", null ],
        [ "1.3 accept마다 하는 setsockopt 제거: 부정적 (되돌림)", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1205", null ],
        [ "1.4 시간 캐싱: 이미 구현됨", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1206", null ]
      ] ],
      [ "프로파일이 대신 권하는 작업 (우선순위순)", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1207", null ],
      [ "측정 방법 메모", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1208", null ]
    ] ],
    [ "교체 가능한 TLS 백엔드 (CWIST_TLS)", "d4/dda/md_docs_2ko_2performance_2tls-backends.html", [
      [ "경계 계층(seam)", "d4/dda/md_docs_2ko_2performance_2tls-backends.html#autotoc_md1210", null ],
      [ "CWIST_TLS=mbedtls에서 강제로 꺼지는 기능", "d4/dda/md_docs_2ko_2performance_2tls-backends.html#autotoc_md1211", null ],
      [ "CWIST_TLS=mbedtls에서 제한되는 기능", "d4/dda/md_docs_2ko_2performance_2tls-backends.html#autotoc_md1212", null ],
      [ "임베디드 번들", "d4/dda/md_docs_2ko_2performance_2tls-backends.html#autotoc_md1213", null ]
    ] ],
    [ "옵트인 방식의 wrk 원시 및 보정 지연 시간 히스토그램", "d2/de4/md_docs_2ko_2performance_2wrk-dual-histogram.html", [
      [ "버려도 되는 wrk 체크아웃에서 빌드하기", "d2/de4/md_docs_2ko_2performance_2wrk-dual-histogram.html#autotoc_md1215", null ],
      [ "출력과 해석", "d2/de4/md_docs_2ko_2performance_2wrk-dual-histogram.html#autotoc_md1216", null ],
      [ "검증", "d2/de4/md_docs_2ko_2performance_2wrk-dual-histogram.html#autotoc_md1217", null ]
    ] ],
    [ "io_uring post 작업 웨이크업 회귀 (#25)", "dc/dd4/md_docs_2ko_2reactor-wakeup-regression.html", [
      [ "범위와 원인", "dc/dd4/md_docs_2ko_2reactor-wakeup-regression.html#autotoc_md1219", null ],
      [ "회귀 테스트", "dc/dd4/md_docs_2ko_2reactor-wakeup-regression.html#autotoc_md1220", null ],
      [ "컴포넌트 측정 (2026-09-12)", "dc/dd4/md_docs_2ko_2reactor-wakeup-regression.html#autotoc_md1221", null ]
    ] ],
    [ "CWIST 라이브러리 레퍼런스", "d3/d19/md_docs_2ko_2REFERENCE.html", [
      [ "모듈", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1230", [
        [ "1. SString (스마트 문자열)", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1231", null ],
        [ "2. HTTP 서버", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1232", null ],
        [ "3. HTTPS 지원", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1233", null ],
        [ "4. 쿼리 파싱", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1234", null ],
        [ "5. 데이터베이스 (SQL)", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1235", null ],
        [ "6. SipHash", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1236", null ],
        [ "7. 에러 처리", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1237", null ],
        [ "8. Big Dumb Reply (BDR)", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1238", null ]
      ] ],
      [ "LibTTAK 메모리 기능", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1239", null ],
      [ "예제: Othello Web", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1240", null ],
      [ "의존성", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1241", null ],
      [ "빌드", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1242", null ]
    ] ],
    [ "라틴방진 참고 문헌", "da/d05/md_docs_2ko_2references_2latin__square__references.html", [
      [ "1. 정의", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1244", null ],
      [ "2. 코드에서 쓰는 구성법", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1245", [
        [ "2.1 유한체(소수 거듭제곱)", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1246", null ],
        [ "2.2 홀수 소수 거듭제곱 p^e, e >= 2", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1247", null ],
        [ "2.3 합성수 차수: MacNeish 곱", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1248", null ],
        [ "2.4 코드가 만들지 않는 것", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1249", null ]
      ] ],
      [ "3. 역사적 표: Gusuryak의 차수 9 쌍", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1250", null ],
      [ "4. CWIST에서의 쓰임: 테스트에서 런타임 설정값 쌍 커버하기", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1251", null ]
    ] ],
    [ "Mux 알고리즘 참고 문헌", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html", [
      [ "1. 낙서 마방진(Lo Shu, 洛書)", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md1253", null ],
      [ "2. 직교 라틴방진 순열", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md1254", null ],
      [ "3. 계수 행렬과 연립일차방정식 솔버", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md1255", null ],
      [ "4. 반복법으로 크기 값 다듬기", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md1256", null ],
      [ "5. 한 단계 선형 외삽", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md1257", null ],
      [ "이름을 이렇게 지은 이유", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md1258", null ]
    ] ],
    [ "런타임 설정", "d5/d08/md_docs_2ko_2runtime-config.html", [
      [ "상태", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1260", null ],
      [ "프로세스와 서버 모드", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1261", null ],
      [ "Classic 스레드 풀", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1262", null ],
      [ "HTTP/1.1", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1263", null ],
      [ "HTTPS", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1264", null ],
      [ "HTTP/2", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1265", null ],
      [ "HTTP/3", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1266", null ],
      [ "WebSocket", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1267", null ],
      [ "리액터", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1268", null ],
      [ "애플리케이션", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1269", null ],
      [ "Redis", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1270", null ],
      [ "진단", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1271", null ]
    ] ],
    [ "soak 테스트", "db/d9c/md_docs_2ko_2soak-testing.html", [
      [ "환경", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md1273", null ],
      [ "벤치 서버와 부하 구성", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md1274", null ],
      [ "측정 항목", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md1275", null ],
      [ "PASS와 FAIL 기준", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md1276", null ],
      [ "실패 해석", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md1277", null ]
    ] ],
    [ "CWIST로 CRUD 블로그 만들기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html", [
      [ "1. 애플리케이션 만들기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html#autotoc_md1279", null ],
      [ "2. 라우트 정의하기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html#autotoc_md1280", null ],
      [ "3. JSON을 검증하고 HTTP 의미에 맞게 응답하기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html#autotoc_md1281", null ],
      [ "4. API 테스트하기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html#autotoc_md1282", null ]
    ] ],
    [ "CWIST와 NATS 연동하기", "dd/d38/md_docs_2ko_2tutorials_2nats-integration.html", [
      [ "1. 요청과 워커의 책임 나누기", "dd/d38/md_docs_2ko_2tutorials_2nats-integration.html#autotoc_md1284", null ],
      [ "2. 라우트에서 발행하기", "dd/d38/md_docs_2ko_2tutorials_2nats-integration.html#autotoc_md1285", null ],
      [ "3. 신뢰성 체크리스트", "dd/d38/md_docs_2ko_2tutorials_2nats-integration.html#autotoc_md1286", null ]
    ] ],
    [ "OpenAPI와 Swagger UI로 API 문서화하기", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html", [
      [ "1. 라우트에 어노테이션 달기", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html#autotoc_md1288", [
        [ "어노테이션 태그", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html#autotoc_md1289", null ]
      ] ],
      [ "2. openapi.json 생성하기", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html#autotoc_md1290", null ],
      [ "3. UI 제공하기", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html#autotoc_md1291", null ]
    ] ],
    [ "CWIST로 WebTransport 서버 만들기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html", [
      [ "빌드", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md1293", null ],
      [ "1. HTTP/3과 세션 핸들러 설정하기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md1294", null ],
      [ "2. 세션 프로토콜 설계하기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md1295", [
        [ "WebTransport와 raw 데이터그램 함께 쓰기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md1296", null ]
      ] ],
      [ "3. 안전하게 운영하기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md1297", null ]
    ] ],
    [ "릴리스 코드네임 순서 규격", "d6/de8/md_docs_2ko_2versioning.html", [
      [ "1. 원칙", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md1299", null ],
      [ "2. 두 글자 순서(기본)", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md1300", null ],
      [ "3. 세 글자 확장", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md1301", null ],
      [ "4. 표기", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md1302", null ],
      [ "5. API 안정성 게이트(v4 LTS부터)", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md1303", null ],
      [ "6. 메이저 버전의 첫 번호 매기기", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md1304", null ]
    ] ],
    [ "웹 서버 벤치마크 방법론", "d8/d7e/md_docs_2ko_2webserver-benchmark.html", [
      [ "부하 프로파일", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1306", [
        [ "컨텍스트 스위치 열 해석하기", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1307", null ],
        [ "튜닝한 저지연 실행", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1308", null ]
      ] ],
      [ "CWIST", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1309", null ],
      [ "Actix", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1310", null ],
      [ "Axum", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1311", null ],
      [ "Gin(Go)", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1312", null ],
      [ "Spring Boot(JVM 공정성 설정)", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1313", null ],
      [ "기록하는 메타데이터", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1314", null ],
      [ "지연 시간 분포 차트", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1315", null ],
      [ "알려진 제한 사항", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1316", null ]
    ] ],
    [ "Maintainer Policies", "da/ddf/md_docs_2maintaining.html", [
      [ "Release scope", "da/ddf/md_docs_2maintaining.html#autotoc_md1318", null ],
      [ "Dependencies", "da/ddf/md_docs_2maintaining.html#autotoc_md1319", [
        [ "main and LTS track official upstream releases", "da/ddf/md_docs_2maintaining.html#autotoc_md1320", null ],
        [ "Urgent fixes live in patches/", "da/ddf/md_docs_2maintaining.html#autotoc_md1321", null ],
        [ "Pin changes are called out", "da/ddf/md_docs_2maintaining.html#autotoc_md1322", null ],
        [ "dev may carry an experimental fork", "da/ddf/md_docs_2maintaining.html#autotoc_md1323", null ]
      ] ],
      [ "WebTransport", "da/ddf/md_docs_2maintaining.html#autotoc_md1324", null ],
      [ "Release process", "da/ddf/md_docs_2maintaining.html#autotoc_md1325", [
        [ "From dev to main", "da/ddf/md_docs_2maintaining.html#autotoc_md1326", null ],
        [ "Tagging a main release", "da/ddf/md_docs_2maintaining.html#autotoc_md1327", null ],
        [ "LTS patch releases", "da/ddf/md_docs_2maintaining.html#autotoc_md1328", null ],
        [ "Homebrew tap", "da/ddf/md_docs_2maintaining.html#autotoc_md1329", null ]
      ] ],
      [ "Docs language", "da/ddf/md_docs_2maintaining.html#autotoc_md1330", null ]
    ] ],
    [ "HTTPS C100k gate", "d0/d49/md_docs_2performance_2https-c100k.html", [
      [ "What runs", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1332", null ],
      [ "Loopback port space", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1333", null ],
      [ "Results (2026-10-17, dev)", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1334", null ],
      [ "Results (2026-10-18, dev): C1M over TLS", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1335", null ],
      [ "Results (2026-10-11, dev)", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1336", [
        [ "Where the memory goes", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1337", null ]
      ] ],
      [ "Scaling past the gate on a single host", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1338", null ],
      [ "Running it", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1339", null ]
    ] ],
    [ "HTTPS pool task queue: static ring vs growable ring", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html", [
      [ "What changed", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1341", null ],
      [ "Setup", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1342", null ],
      [ "1. RSS of https_pool_init() alone", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1343", null ],
      [ "2. 4 workers, steady and churn load (3 alternating rounds)", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1344", null ],
      [ "3. Forcing the ring to grow: 1 worker, 2 pool threads, 6000 simultaneous connections", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1345", null ],
      [ "4. Order and loss under growth: tests/test_https_pool_queue.c", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1346", null ],
      [ "Not done / open", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1347", null ]
    ] ],
    [ "Issue #297 syscall-reduction audit (local, 12-core Ryzen 5600X)", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html", [
      [ "Baseline syscall profile", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1349", null ],
      [ "Item results", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1350", [
        [ "1.1 io_uring multishot accept - NEGATIVE (reverted)", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1351", null ],
        [ "1.2 Larger SQE batches / fewer io_uring_enter - ALREADY IMPLEMENTED / BLOCKED", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1352", null ],
        [ "1.3 Per-accept setsockopt removal - NEGATIVE (reverted)", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1353", null ],
        [ "1.4 Time caching - ALREADY IMPLEMENTED", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1354", null ]
      ] ],
      [ "What the profile says to do instead (ranked)", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1355", null ],
      [ "Method notes", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1356", null ]
    ] ],
    [ "Pluggable TLS backend (CWIST_TLS)", "d9/dda/md_docs_2performance_2tls-backends.html", [
      [ "The seam", "d9/dda/md_docs_2performance_2tls-backends.html#autotoc_md1358", null ],
      [ "Forced-off features under CWIST_TLS=mbedtls", "d9/dda/md_docs_2performance_2tls-backends.html#autotoc_md1359", null ],
      [ "Degraded features under CWIST_TLS=mbedtls", "d9/dda/md_docs_2performance_2tls-backends.html#autotoc_md1360", null ],
      [ "Embedded bundle", "d9/dda/md_docs_2performance_2tls-backends.html#autotoc_md1361", null ]
    ] ],
    [ "Opt-in wrk raw/corrected latency histograms", "d1/dfd/md_docs_2performance_2wrk-dual-histogram.html", [
      [ "Build in a disposable wrk checkout", "d1/dfd/md_docs_2performance_2wrk-dual-histogram.html#autotoc_md1363", null ],
      [ "Output and interpretation", "d1/dfd/md_docs_2performance_2wrk-dual-histogram.html#autotoc_md1364", null ],
      [ "Verification", "d1/dfd/md_docs_2performance_2wrk-dual-histogram.html#autotoc_md1365", null ]
    ] ],
    [ "io_uring posted-work wake-up regression (#25)", "dd/d56/md_docs_2reactor-wakeup-regression.html", [
      [ "Scope and cause", "dd/d56/md_docs_2reactor-wakeup-regression.html#autotoc_md1367", null ],
      [ "Regression test", "dd/d56/md_docs_2reactor-wakeup-regression.html#autotoc_md1368", null ],
      [ "Component measurement (2026-09-12)", "dd/d56/md_docs_2reactor-wakeup-regression.html#autotoc_md1369", null ]
    ] ],
    [ "CWIST Library Reference", "da/dca/md_docs_2REFERENCE.html", [
      [ "Modules", "da/dca/md_docs_2REFERENCE.html#autotoc_md1378", [
        [ "1. SString (Smart String)", "da/dca/md_docs_2REFERENCE.html#autotoc_md1379", null ],
        [ "2. HTTP Server", "da/dca/md_docs_2REFERENCE.html#autotoc_md1380", null ],
        [ "3. HTTPS Support", "da/dca/md_docs_2REFERENCE.html#autotoc_md1381", null ],
        [ "4. Query Parsing", "da/dca/md_docs_2REFERENCE.html#autotoc_md1382", null ],
        [ "5. Database (SQL)", "da/dca/md_docs_2REFERENCE.html#autotoc_md1383", null ],
        [ "6. SipHash", "da/dca/md_docs_2REFERENCE.html#autotoc_md1384", null ],
        [ "7. Error Handling", "da/dca/md_docs_2REFERENCE.html#autotoc_md1385", null ],
        [ "8. Big Dumb Reply (BDR)", "da/dca/md_docs_2REFERENCE.html#autotoc_md1386", null ]
      ] ],
      [ "LibTTAK Memory Features", "da/dca/md_docs_2REFERENCE.html#autotoc_md1387", null ],
      [ "Example: Othello Web", "da/dca/md_docs_2REFERENCE.html#autotoc_md1388", null ],
      [ "Dependencies", "da/dca/md_docs_2REFERENCE.html#autotoc_md1389", null ],
      [ "Build", "da/dca/md_docs_2REFERENCE.html#autotoc_md1390", null ]
    ] ],
    [ "Latin Square References", "df/d22/md_docs_2references_2latin__square__references.html", [
      [ "1. Definitions", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1392", null ],
      [ "2. Constructions used in the code", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1393", [
        [ "2.1 Finite fields (prime powers)", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1394", null ],
        [ "2.2 Odd prime powers p^e, e >= 2", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1395", null ],
        [ "2.3 Composite orders: MacNeish's product", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1396", null ],
        [ "2.4 What the code does not construct", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1397", null ]
      ] ],
      [ "3. Historical table: the Gusuryak order-9 pair", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1398", null ],
      [ "4. Use in CWIST: covering runtime knob pairs in tests", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1399", null ]
    ] ],
    [ "Mux Algorithm References", "d6/d9f/md_docs_2references_2mux__algorithm__references.html", [
      [ "1. Lo Shu Magic Square (Naak-seo / 洛書)", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md1401", null ],
      [ "2. Orthogonal Latin-Square Permutation", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md1402", null ],
      [ "3. Coefficient Matrix & Linear System Solver", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md1403", null ],
      [ "4. Iterative Magnitude Refinement", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md1404", null ],
      [ "5. Single-Step Linear Extrapolation", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md1405", null ],
      [ "Naming Rationale", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md1406", null ]
    ] ],
    [ "Runtime configuration", "d9/dfa/md_docs_2runtime-config.html", [
      [ "Status", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1408", null ],
      [ "Processes and server mode", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1409", null ],
      [ "Classic thread pool", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1410", null ],
      [ "HTTP/1.1", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1411", null ],
      [ "HTTPS", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1412", null ],
      [ "HTTP/2", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1413", null ],
      [ "HTTP/3", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1414", null ],
      [ "WebSocket", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1415", null ],
      [ "Reactor", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1416", null ],
      [ "Application", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1417", null ],
      [ "Redis", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1418", null ],
      [ "Diagnostics", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1419", null ]
    ] ],
    [ "Soak testing", "db/d05/md_docs_2soak-testing.html", [
      [ "Environment", "db/d05/md_docs_2soak-testing.html#autotoc_md1421", null ],
      [ "Bench server and workload mix", "db/d05/md_docs_2soak-testing.html#autotoc_md1422", null ],
      [ "Measurement points", "db/d05/md_docs_2soak-testing.html#autotoc_md1423", null ],
      [ "PASS/FAIL criteria", "db/d05/md_docs_2soak-testing.html#autotoc_md1424", null ],
      [ "Interpreting a failure", "db/d05/md_docs_2soak-testing.html#autotoc_md1425", null ]
    ] ],
    [ "CWIST Web Development Tutorial (A to Z)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html", [
      [ "Table of Contents", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1427", null ],
      [ "1. Hello World: Starting Your First Server", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1428", null ],
      [ "2. Routing and Handlers (Mux Router)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1429", null ],
      [ "3. JSON Parsing and Zod Schema Validation", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1430", null ],
      [ "4. Middleware (CORS, Logging)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1431", null ],
      [ "5. Databases and Migrations (SQLite)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1432", null ],
      [ "6. Authentication (JWT and DB Encryption)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1433", null ],
      [ "7. PQC TLS (Post-Quantum Hybrid Key Exchange)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1434", [
        [ "Security Policy Summary", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1435", null ]
      ] ],
      [ "8. WebSocket Integration (Real-Time Bidirectional Communication)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1436", null ],
      [ "9. Template Engine and Static File Serving", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1437", null ],
      [ "10. Dynamic CSS Composer (WASM and SSR)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1438", [
        [ "Approach A: 100% Server-Side Rendering (SSR)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1439", null ],
        [ "Approach B: Client-Side Composition with React + WebAssembly (WASM)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1440", null ],
        [ "Wrapping Up", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1441", null ]
      ] ]
    ] ],
    [ "CWIST 웹 개발 튜토리얼 (A to Z)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html", [
      [ "목차", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1443", null ],
      [ "1. Hello World: 첫 서버 띄우기", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1444", null ],
      [ "2. 라우팅과 핸들러 (Mux Router)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1445", null ],
      [ "3. JSON 파싱과 Zod 스키마 검증", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1446", null ],
      [ "4. 미들웨어 (CORS, 로깅)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1447", null ],
      [ "5. 데이터베이스와 마이그레이션 (SQLite)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1448", null ],
      [ "6. 인증 (JWT와 DB 암호화)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1449", null ],
      [ "7. PQC TLS (양자 내성 하이브리드 키 교환)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1450", [
        [ "보안 정책 요약", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1451", null ]
      ] ],
      [ "8. WebSocket 연동 (실시간 양방향 통신)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1452", null ],
      [ "9. 템플릿 엔진과 정적 파일 제공", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1453", null ],
      [ "10. 동적 CSS Composer (WASM과 SSR)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1454", [
        [ "방법 A: 100% 서버 사이드 렌더링 (SSR)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1455", null ],
        [ "방법 B: React + WebAssembly (WASM)로 클라이언트 사이드 합성", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1456", null ],
        [ "마치며", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1457", null ]
      ] ]
    ] ],
    [ "Build a CRUD blog with CWIST", "d4/db0/md_docs_2tutorials_2blog-crud.html", [
      [ "1. Create the application", "d4/db0/md_docs_2tutorials_2blog-crud.html#autotoc_md1459", null ],
      [ "2. Define the routes", "d4/db0/md_docs_2tutorials_2blog-crud.html#autotoc_md1460", null ],
      [ "3. Validate JSON and return HTTP semantics", "d4/db0/md_docs_2tutorials_2blog-crud.html#autotoc_md1461", null ],
      [ "4. Test the API", "d4/db0/md_docs_2tutorials_2blog-crud.html#autotoc_md1462", null ]
    ] ],
    [ "Integrate NATS with CWIST", "da/d48/md_docs_2tutorials_2nats-integration.html", [
      [ "1. Separate request and worker responsibilities", "da/d48/md_docs_2tutorials_2nats-integration.html#autotoc_md1464", null ],
      [ "2. Publish from a route", "da/d48/md_docs_2tutorials_2nats-integration.html#autotoc_md1465", null ],
      [ "3. Reliability checklist", "da/d48/md_docs_2tutorials_2nats-integration.html#autotoc_md1466", null ]
    ] ],
    [ "Document an API with OpenAPI and Swagger UI", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html", [
      [ "1. Annotate the routes", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html#autotoc_md1468", [
        [ "Annotation tags", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html#autotoc_md1469", null ]
      ] ],
      [ "2. Generate openapi.json", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html#autotoc_md1470", null ],
      [ "3. Serve the UI", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html#autotoc_md1471", null ]
    ] ],
    [ "Build a WebTransport server with CWIST", "d2/dcb/md_docs_2tutorials_2webtransport-server.html", [
      [ "Build", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1473", null ],
      [ "1. Configure HTTP/3 and a session handler", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1474", null ],
      [ "2. Design the session protocol", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1475", [
        [ "Raw datagrams next to WebTransport", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1476", null ]
      ] ],
      [ "3. Operate safely", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1477", null ]
    ] ],
    [ "Release Codename Sequencing Specification", "d0/db4/md_docs_2versioning.html", [
      [ "1. Principles", "d0/db4/md_docs_2versioning.html#autotoc_md1479", null ],
      [ "2. Two-letter sequence (default)", "d0/db4/md_docs_2versioning.html#autotoc_md1480", null ],
      [ "3. Three-letter extension", "d0/db4/md_docs_2versioning.html#autotoc_md1481", null ],
      [ "4. Notation", "d0/db4/md_docs_2versioning.html#autotoc_md1482", null ],
      [ "5. API stability gate (from the v4 LTS)", "d0/db4/md_docs_2versioning.html#autotoc_md1483", null ],
      [ "6. First ascent of a major version", "d0/db4/md_docs_2versioning.html#autotoc_md1484", null ]
    ] ],
    [ "Web Server Benchmark Methodology", "d6/d42/md_docs_2webserver-benchmark.html", [
      [ "Load profile", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1486", [
        [ "Interpreting the context-switch column", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1487", null ],
        [ "Tuned low-latency run", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1488", null ]
      ] ],
      [ "CWIST", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1489", null ],
      [ "Actix", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1490", null ],
      [ "Axum", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1491", null ],
      [ "Gin (Go)", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1492", null ],
      [ "Spring Boot (JVM fairness configuration)", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1493", null ],
      [ "Recorded metadata", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1494", null ],
      [ "Latency distribution chart", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1495", null ],
      [ "Known limitations", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1496", null ]
    ] ],
    [ "Deprecated List", "da/d58/deprecated.html", null ],
    [ "Classes", "annotated.html", [
      [ "Class List", "annotated.html", "annotated_dup" ],
      [ "Class Index", "classes.html", null ],
      [ "Class Members", "functions.html", [
        [ "All", "functions.html", "functions_dup" ],
        [ "Functions", "functions_func.html", null ],
        [ "Variables", "functions_vars.html", "functions_vars" ]
      ] ]
    ] ],
    [ "Files", "files.html", [
      [ "File List", "files.html", "files_dup" ],
      [ "File Members", "globals.html", [
        [ "All", "globals.html", "globals_dup" ],
        [ "Functions", "globals_func.html", "globals_func" ],
        [ "Variables", "globals_vars.html", null ],
        [ "Typedefs", "globals_type.html", "globals_type" ],
        [ "Enumerations", "globals_enum.html", null ],
        [ "Enumerator", "globals_eval.html", "globals_eval" ],
        [ "Macros", "globals_defs.html", "globals_defs" ]
      ] ]
    ] ]
  ] ]
];

var NAVTREEINDEX =
[
"annotated.html",
"d0/d77/sys_2app_2app_8h.html#aaba8ab795d2a1c18e1982e6b5845abd8",
"d0/de5/structcwist__pb__field.html#a4a938eeaad71a9d57a17f26011303aa3",
"d1/d92/structcwist__http2__flow__control.html#aa80fa25ec4ec05b094e90ba0bfcca214",
"d2/d8b/seq_8c.html#a7df762fada017289f83eb725ac0b5f59",
"d2/db5/db_8c.html#a92762ac589b199e85fadb7553d6fc71d",
"d3/d4c/grpc__channel_8h.html#af3256f43633b0a8ef770f648fb1d0588a4d7b2648003f1fd54fdee610ab0b257a",
"d3/db2/shutdown_8c.html#a46320ca3cf98c46468dd97ac4fe9dc18",
"d4/d59/sql_8h.html",
"d4/de6/websocket_8c.html#a18256caac0eeb21e3a572f941e2c4857",
"d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md964",
"d6/d22/file__confine_8h_source.html",
"d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md1402",
"d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md755",
"d7/de9/http2__flow__control_8h.html#a49890c40ec1693b92c29616c7bd3c183",
"d8/d83/structcwist__orm__result.html#a2d0ef29ba2572fa8507de883945959b3",
"d9/daa/structcwist__webrtc__conn.html#af44ab88514da6b306da18e2bf9038ba3",
"d9/dae/structcwist__http3__context.html#af572da6a333ba4cef3b2e6c5eded9ef1",
"da/d39/shutdown_8h.html#a9e44ec783c17f0fcb3de8a424aaa3606",
"da/dc3/md_docs_2ko_2api_2app.html#autotoc_md657",
"db/d2e/backend__mbedtls_8c.html#a1fa992089b0fcc9d4af6fd8efce0f05d",
"db/d95/structcwist__https__connection.html#a6ef4a66de39769c51cf22994f2a200a9",
"dc/d6e/zod_8h.html#ad98b0b5700360eee85097c3323cd7e29",
"dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md943",
"dd/d43/http_8c.html#a0d582b995b805e28d989c8a27b9eec2b",
"dd/d56/http_8h.html#ad4f205483fdf9bae9a40d62840abbfd7",
"dd/dff/http3_8h.html#afcb37b5d853d39a6a2af74c1291ac89a",
"de/daf/http3_8c.html#a48b148a623a57a569bbf3b6601e4407a",
"df/d58/net_2http_2sse_8h.html#a144359ec2805ddd170fc3d38d7d2e491",
"df/d7f/app_8c.html#ada2ceef06e1dc4f04c2377d6c1066a86",
"dir_3e4f699f83dcde97f65e79459162e415.html"
];

var SYNCONMSG = 'click to disable panel synchronisation';
var SYNCOFFMSG = 'click to enable panel synchronisation';