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
      ] ]
    ] ],
    [ "CWIST API Documentation", "d7/d15/md_docs_2API.html", [
      [ "Modules", "d7/d15/md_docs_2API.html#autotoc_md51", null ],
      [ "See also", "d7/d15/md_docs_2API.html#autotoc_md52", null ]
    ] ],
    [ "Framework & App API", "de/d19/md_docs_2api_2app.html", [
      [ "Routing", "de/d19/md_docs_2api_2app.html#autotoc_md59", [
        [ "cwist_app_create", "de/d19/md_docs_2api_2app.html#autotoc_md54", null ],
        [ "cwist_app_use_https", "de/d19/md_docs_2api_2app.html#autotoc_md55", null ],
        [ "cwist_app_use_https2 / cwist_use_https2", "de/d19/md_docs_2api_2app.html#autotoc_md56", null ],
        [ "cwist_app_use_pqc_layer", "de/d19/md_docs_2api_2app.html#autotoc_md57", null ],
        [ "cwist_app_use_db", "de/d19/md_docs_2api_2app.html#autotoc_md58", null ],
        [ "cwist_app_get / cwist_app_post", "de/d19/md_docs_2api_2app.html#autotoc_md60", null ],
        [ "cwist_app_get_ex / _post_ex / _put_ex / _delete_ex / _patch_ex", "de/d19/md_docs_2api_2app.html#autotoc_md61", null ],
        [ "cwist_app_route_ex", "de/d19/md_docs_2api_2app.html#autotoc_md62", null ],
        [ "cwist_app_dispatch_memory", "de/d19/md_docs_2api_2app.html#autotoc_md63", null ],
        [ "cwist_app_ws", "de/d19/md_docs_2api_2app.html#autotoc_md64", null ],
        [ "cwist_app_ws_ex / cwist_app_ws_opt_ex", "de/d19/md_docs_2api_2app.html#autotoc_md65", null ],
        [ "cwist_app_ws_allow_origins", "de/d19/md_docs_2api_2app.html#autotoc_md66", null ],
        [ "cwist_app_ws_set_deflate", "de/d19/md_docs_2api_2app.html#autotoc_md67", null ],
        [ "cwist_endpoint_opt_t", "de/d19/md_docs_2api_2app.html#autotoc_md68", null ]
      ] ],
      [ "Static Assets", "de/d19/md_docs_2api_2app.html#autotoc_md69", [
        [ "cwist_app_static", "de/d19/md_docs_2api_2app.html#autotoc_md70", null ]
      ] ],
      [ "Error Handling", "de/d19/md_docs_2api_2app.html#autotoc_md71", [
        [ "cwist_app_set_error_handler", "de/d19/md_docs_2api_2app.html#autotoc_md72", null ],
        [ "cwist_app_set_error_handler_ex / cwist_app_register_error_handler_ex", "de/d19/md_docs_2api_2app.html#autotoc_md73", null ],
        [ "Unused Variables", "de/d19/md_docs_2api_2app.html#autotoc_md74", null ]
      ] ],
      [ "Health Probes", "de/d19/md_docs_2api_2app.html#autotoc_md75", [
        [ "cwist_healthz_register_ex", "de/d19/md_docs_2api_2app.html#autotoc_md76", null ]
      ] ],
      [ "gRPC Methods", "de/d19/md_docs_2api_2app.html#autotoc_md77", [
        [ "cwist_app_grpc_unary_ex / cwist_app_grpc_stream_ex", "de/d19/md_docs_2api_2app.html#autotoc_md78", null ]
      ] ],
      [ "Concurrency & Thread-Safety", "de/d19/md_docs_2api_2app.html#autotoc_md79", null ],
      [ "Memory Ownership Rules", "de/d19/md_docs_2api_2app.html#autotoc_md80", [
        [ "cwist_app_listen", "de/d19/md_docs_2api_2app.html#autotoc_md81", null ]
      ] ],
      [ "In-Memory Test Client", "de/d19/md_docs_2api_2app.html#autotoc_md82", [
        [ "cwist_test_client_create / cwist_test_client_destroy", "de/d19/md_docs_2api_2app.html#autotoc_md83", null ],
        [ "Request helpers", "de/d19/md_docs_2api_2app.html#autotoc_md84", null ],
        [ "Cookie jar", "de/d19/md_docs_2api_2app.html#autotoc_md85", null ],
        [ "Test assertion macros", "de/d19/md_docs_2api_2app.html#autotoc_md86", null ]
      ] ]
    ] ],
    [ "Cookie API", "dc/d80/md_docs_2api_2cookie.html", [
      [ "Reading cookies", "dc/d80/md_docs_2api_2cookie.html#autotoc_md88", [
        [ "cwist_cookie_parse", "dc/d80/md_docs_2api_2cookie.html#autotoc_md89", null ],
        [ "cwist_cookie_get", "dc/d80/md_docs_2api_2cookie.html#autotoc_md90", null ]
      ] ],
      [ "Writing cookies", "dc/d80/md_docs_2api_2cookie.html#autotoc_md91", [
        [ "cwist_cookie_options", "dc/d80/md_docs_2api_2cookie.html#autotoc_md92", null ],
        [ "cwist_cookie_set", "dc/d80/md_docs_2api_2cookie.html#autotoc_md93", null ],
        [ "cwist_cookie_delete", "dc/d80/md_docs_2api_2cookie.html#autotoc_md94", null ],
        [ "cwist_cookie_delete_ex", "dc/d80/md_docs_2api_2cookie.html#autotoc_md95", null ]
      ] ],
      [ "Encoding", "dc/d80/md_docs_2api_2cookie.html#autotoc_md96", [
        [ "cwist_cookie_encode", "dc/d80/md_docs_2api_2cookie.html#autotoc_md97", null ],
        [ "cwist_cookie_decode", "dc/d80/md_docs_2api_2cookie.html#autotoc_md98", null ]
      ] ],
      [ "Example", "dc/d80/md_docs_2api_2cookie.html#autotoc_md99", null ]
    ] ],
    [ "Database Drivers, Pool, Migrations, Sync, and Encryption API", "df/db7/md_docs_2api_2db-drivers.html", [
      [ "SQLite Connection Pool", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md101", [
        [ "cwist_db_pool_t", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md102", null ],
        [ "cwist_db_pool_create", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md103", null ],
        [ "cwist_db_pool_destroy", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md104", null ],
        [ "cwist_db_pool_destroy_timeout", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md105", null ],
        [ "cwist_db_pool_acquire / cwist_db_pool_acquire_timeout", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md106", null ],
        [ "cwist_db_pool_release / cwist_db_pool_in_use", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md107", null ],
        [ "cwist_db_pool_exec / cwist_db_pool_query", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md108", null ]
      ] ],
      [ "PostgreSQL Client Driver", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md109", [
        [ "cwist_pg_t", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md110", null ],
        [ "cwist_pg_connect / cwist_pg_disconnect / cwist_pg_is_connected", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md111", null ],
        [ "cwist_pg_exec / cwist_pg_exec_params", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md112", null ],
        [ "cwist_pg_begin / cwist_pg_commit / cwist_pg_rollback / cwist_pg_last_error", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md113", null ]
      ] ],
      [ "MySQL / MariaDB Client Driver", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md114", [
        [ "cwist_mysql_t", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md115", null ],
        [ "cwist_mysql_connect / cwist_mysql_disconnect / cwist_mysql_is_connected", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md116", null ],
        [ "cwist_mysql_exec / cwist_mysql_exec_params", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md117", null ],
        [ "cwist_mysql_begin / cwist_mysql_commit / cwist_mysql_rollback / cwist_mysql_last_error", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md118", null ]
      ] ],
      [ "Schema Migrations", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md119", [
        [ "Return Codes", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md120", null ],
        [ "cwist_migration_t", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md121", null ],
        [ "cwist_migrate_up / cwist_migrate_down / cwist_migrate_version", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md122", null ]
      ] ],
      [ "NukeDB Persistent Mirror", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md123", [
        [ "Return Codes", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md124", null ],
        [ "cwist_nuke_db_t", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md125", null ],
        [ "Lifecycle and Sync Functions", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md126", null ],
        [ "cwist_nuke_serialize / cwist_nuke_deserialize", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md127", null ]
      ] ],
      [ "Database Blob Encryption", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md128", [
        [ "Constants", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md129", null ],
        [ "cwist_db_crypt_ctx_t", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md130", null ],
        [ "cwist_db_crypt_seal / cwist_db_crypt_open / cwist_db_crypt_open_legacy", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md131", null ]
      ] ],
      [ "Server-to-Server Database Sync", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md132", [
        [ "Constants", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md133", null ],
        [ "cwist_db_sync_serve / cwist_db_sync_pull", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md134", null ]
      ] ],
      [ "Example", "df/db7/md_docs_2api_2db-drivers.html#autotoc_md135", null ]
    ] ],
    [ "GraphQL and Subscriptions API", "d5/d9b/md_docs_2api_2graphql.html", [
      [ "Queries and Mutations", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md137", [
        [ "Limits and Types", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md138", null ],
        [ "Schema and Execution Functions", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md139", null ]
      ] ],
      [ "Subscriptions (graphql-transport-ws)", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md140", [
        [ "Constants and Types", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md141", null ],
        [ "Endpoint Lifecycle and Registration", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md142", null ],
        [ "Low-Level Upgrade and Reactor Attach", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md143", null ],
        [ "Event Sources and Broker Publishing", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md144", null ]
      ] ],
      [ "Example", "d5/d9b/md_docs_2api_2graphql.html#autotoc_md145", null ]
    ] ],
    [ "gRPC and Protobuf API", "da/dc5/md_docs_2api_2grpc.html", [
      [ "Server and Framing", "da/dc5/md_docs_2api_2grpc.html#autotoc_md147", [
        [ "cwist_grpc_status_t", "da/dc5/md_docs_2api_2grpc.html#autotoc_md148", null ],
        [ "Core Types and Callbacks", "da/dc5/md_docs_2api_2grpc.html#autotoc_md149", null ],
        [ "Message Encoding, Decoding, and Responses", "da/dc5/md_docs_2api_2grpc.html#autotoc_md150", null ],
        [ "Stream Operations and Metadata", "da/dc5/md_docs_2api_2grpc.html#autotoc_md151", null ],
        [ "App Registration, Built-in Services, and HTTP/2 Hooks", "da/dc5/md_docs_2api_2grpc.html#autotoc_md152", null ]
      ] ],
      [ "gRPC Client", "da/dc5/md_docs_2api_2grpc.html#autotoc_md153", [
        [ "cwist_grpc_client_options", "da/dc5/md_docs_2api_2grpc.html#autotoc_md154", null ],
        [ "Client and Call Functions", "da/dc5/md_docs_2api_2grpc.html#autotoc_md155", null ]
      ] ],
      [ "gRPC Client Channel", "da/dc5/md_docs_2api_2grpc.html#autotoc_md156", [
        [ "Policies, State, and Options", "da/dc5/md_docs_2api_2grpc.html#autotoc_md157", null ],
        [ "Channel Functions", "da/dc5/md_docs_2api_2grpc.html#autotoc_md158", null ]
      ] ],
      [ "Protobuf Wire Helpers", "da/dc5/md_docs_2api_2grpc.html#autotoc_md159", [
        [ "Types and Constants", "da/dc5/md_docs_2api_2grpc.html#autotoc_md160", null ],
        [ "Writer Functions", "da/dc5/md_docs_2api_2grpc.html#autotoc_md161", null ],
        [ "Reader, Bit-Loading, and ZigZag Helpers", "da/dc5/md_docs_2api_2grpc.html#autotoc_md162", null ]
      ] ],
      [ "Example", "da/dc5/md_docs_2api_2grpc.html#autotoc_md163", null ]
    ] ],
    [ "HTML Components, Scoped CSS, Fragments and Assets", "d8/d83/md_docs_2api_2html.html", [
      [ "Components", "d8/d83/md_docs_2api_2html.html#autotoc_md165", [
        [ "cwist_html_component_create / cwist_html_component_destroy", "d8/d83/md_docs_2api_2html.html#autotoc_md166", null ],
        [ "cwist_html_component_instantiate", "d8/d83/md_docs_2api_2html.html#autotoc_md167", null ]
      ] ],
      [ "Scoped CSS", "d8/d83/md_docs_2api_2html.html#autotoc_md168", [
        [ "cwist_css_scope_init / cwist_css_scope_destroy", "d8/d83/md_docs_2api_2html.html#autotoc_md169", null ],
        [ "cwist_css_scope_class", "d8/d83/md_docs_2api_2html.html#autotoc_md170", null ],
        [ "cwist_css_scope_add_rule", "d8/d83/md_docs_2api_2html.html#autotoc_md171", null ],
        [ "cwist_css_scope_generate_stylesheet", "d8/d83/md_docs_2api_2html.html#autotoc_md172", null ]
      ] ],
      [ "HTML over the wire", "d8/d83/md_docs_2api_2html.html#autotoc_md173", [
        [ "cwist_http_request_wants_fragment / cwist_http_request_fragment_target", "d8/d83/md_docs_2api_2html.html#autotoc_md174", null ],
        [ "cwist_http_response_set_view", "d8/d83/md_docs_2api_2html.html#autotoc_md175", null ],
        [ "cwist_http_response_set_html", "d8/d83/md_docs_2api_2html.html#autotoc_md176", null ],
        [ "cwist_http_response_add_oob", "d8/d83/md_docs_2api_2html.html#autotoc_md177", null ],
        [ "cwist_http_response_html_redirect", "d8/d83/md_docs_2api_2html.html#autotoc_md178", null ],
        [ "Handler example", "d8/d83/md_docs_2api_2html.html#autotoc_md179", null ]
      ] ],
      [ "Asset pipeline", "d8/d83/md_docs_2api_2html.html#autotoc_md180", [
        [ "cwist_css_minify / cwist_css_bundle", "d8/d83/md_docs_2api_2html.html#autotoc_md181", null ],
        [ "cwist_app_asset_add / cwist_app_asset_add_file / cwist_app_asset_url", "d8/d83/md_docs_2api_2html.html#autotoc_md182", null ],
        [ "Putting it together", "d8/d83/md_docs_2api_2html.html#autotoc_md183", null ]
      ] ],
      [ "Rendering the same views in WASM", "d8/d83/md_docs_2api_2html.html#autotoc_md184", null ],
      [ "Example", "d8/d83/md_docs_2api_2html.html#autotoc_md185", null ]
    ] ],
    [ "HTTP Core API", "d2/d9e/md_docs_2api_2http.html", [
      [ "Constants", "d2/d9e/md_docs_2api_2http.html#autotoc_md187", [
        [ "cwist_http_request_create", "d2/d9e/md_docs_2api_2http.html#autotoc_md188", null ],
        [ "cwist_http_parse_request", "d2/d9e/md_docs_2api_2http.html#autotoc_md189", null ],
        [ "cwist_http_receive_request", "d2/d9e/md_docs_2api_2http.html#autotoc_md190", null ],
        [ "cwist_http_response_create", "d2/d9e/md_docs_2api_2http.html#autotoc_md191", null ],
        [ "cwist_http_response_send_file", "d2/d9e/md_docs_2api_2http.html#autotoc_md192", null ],
        [ "cwist_http_header_add", "d2/d9e/md_docs_2api_2http.html#autotoc_md193", null ],
        [ "cwist_http_response_header_add", "d2/d9e/md_docs_2api_2http.html#autotoc_md194", null ],
        [ "cwist_http_header_get", "d2/d9e/md_docs_2api_2http.html#autotoc_md195", null ],
        [ "Request and response field accessors", "d2/d9e/md_docs_2api_2http.html#autotoc_md196", null ],
        [ "cwist_mux_handle_ex / cwist_mux_group_handle_ex", "d2/d9e/md_docs_2api_2http.html#autotoc_md197", null ]
      ] ],
      [ "Sessions", "d2/d9e/md_docs_2api_2http.html#autotoc_md198", [
        [ "cwist_session_detach", "d2/d9e/md_docs_2api_2http.html#autotoc_md199", null ]
      ] ],
      [ "Server Core", "d2/d9e/md_docs_2api_2http.html#autotoc_md200", [
        [ "Keep-alive handling", "d2/d9e/md_docs_2api_2http.html#autotoc_md201", null ],
        [ "Regression testing", "d2/d9e/md_docs_2api_2http.html#autotoc_md202", null ],
        [ "cwist_http_server_loop", "d2/d9e/md_docs_2api_2http.html#autotoc_md203", null ],
        [ "cwist_accept_socket", "d2/d9e/md_docs_2api_2http.html#autotoc_md204", null ],
        [ "cwist_http_continuation_shed_count", "d2/d9e/md_docs_2api_2http.html#autotoc_md205", null ]
      ] ],
      [ "Security Headers", "d2/d9e/md_docs_2api_2http.html#autotoc_md206", [
        [ "cwist_http_response_add_security_headers", "d2/d9e/md_docs_2api_2http.html#autotoc_md207", null ],
        [ "cwist_http_response_add_hsts", "d2/d9e/md_docs_2api_2http.html#autotoc_md208", null ]
      ] ]
    ] ],
    [ "HTTP/3 Server, HTTP/3 Client, and HTTP Client API", "d8/dbc/md_docs_2api_2http3-client.html", [
      [ "HTTP/3 Client", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md210", [
        [ "Types", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md211", null ],
        [ "Lifecycle and Configuration", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md212", null ],
        [ "Request Execution and Datagrams", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md213", null ],
        [ "WebTransport Client", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md214", null ]
      ] ],
      [ "HTTP/3 Server", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md215", [
        [ "Constants, Callbacks, and Context", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md216", null ],
        [ "Lifecycle, Reload, and Event Loop", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md217", null ],
        [ "0-RTT, Push, and Stream Priority", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md218", null ],
        [ "Server Datagrams", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md219", null ],
        [ "Server WebTransport", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md220", null ],
        [ "Diagnostics and Resilience Timeouts", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md221", null ]
      ] ],
      [ "Unified HTTP/1.1 and HTTP/2 Client", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md222", [
        [ "Functions", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md223", null ]
      ] ],
      [ "Example", "d8/dbc/md_docs_2api_2http3-client.html#autotoc_md224", null ]
    ] ],
    [ "HTTPS API", "d4/d45/md_docs_2api_2https.html", [
      [ "HTTP/3 from an application", "d4/d45/md_docs_2api_2https.html#autotoc_md232", [
        [ "cwist_https_init_context", "d4/d45/md_docs_2api_2https.html#autotoc_md226", null ],
        [ "cwist_https_init_context_with_options", "d4/d45/md_docs_2api_2https.html#autotoc_md227", null ],
        [ "cwist_https_accept", "d4/d45/md_docs_2api_2https.html#autotoc_md228", null ],
        [ "cwist_https_send_response", "d4/d45/md_docs_2api_2https.html#autotoc_md229", null ],
        [ "cwist_https_connection_uses_http2", "d4/d45/md_docs_2api_2https.html#autotoc_md230", null ],
        [ "cwist_http2_serve_connection", "d4/d45/md_docs_2api_2https.html#autotoc_md231", null ],
        [ "cwist_app_http3_context", "d4/d45/md_docs_2api_2https.html#autotoc_md233", null ],
        [ "cwist_http3_request_conn", "d4/d45/md_docs_2api_2https.html#autotoc_md234", null ]
      ] ]
    ] ],
    [ "Jobs, Async I/O, io_uring SQPOLL, and lwIP Port API", "db/d42/md_docs_2api_2jobs-and-io.html", [
      [ "Durable Job Queue", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md236", [
        [ "Types and Options", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md237", null ],
        [ "Queue Lifecycle and Job Operations", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md238", null ]
      ] ],
      [ "Background Scheduler", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md239", [
        [ "Types and Functions", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md240", null ]
      ] ],
      [ "Platform-Agnostic Async I/O Queue", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md241", [
        [ "Types and Functions", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md242", null ]
      ] ],
      [ "Linux io_uring SQPOLL Engine", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md243", [
        [ "Types and Functions", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md244", null ]
      ] ],
      [ "lwIP Raw TCP Adapter", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md245", [
        [ "Configuration, State, and Statistics Types", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md246", null ],
        [ "Listener and TLS Functions", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md247", null ]
      ] ],
      [ "Example", "db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md248", null ]
    ] ],
    [ "JSON Builder API", "d8/deb/md_docs_2api_2json.html", [
      [ "Keys", "d8/deb/md_docs_2api_2json.html#autotoc_md250", null ],
      [ "Functions", "d8/deb/md_docs_2api_2json.html#autotoc_md251", [
        [ "cwist_json_builder_create", "d8/deb/md_docs_2api_2json.html#autotoc_md252", null ],
        [ "cwist_json_begin_object / cwist_json_end_object", "d8/deb/md_docs_2api_2json.html#autotoc_md253", null ],
        [ "cwist_json_begin_object_key", "d8/deb/md_docs_2api_2json.html#autotoc_md254", null ],
        [ "cwist_json_add_string", "d8/deb/md_docs_2api_2json.html#autotoc_md255", null ],
        [ "cwist_json_add_int", "d8/deb/md_docs_2api_2json.html#autotoc_md256", null ],
        [ "cwist_json_add_bool", "d8/deb/md_docs_2api_2json.html#autotoc_md257", null ],
        [ "cwist_json_add_null", "d8/deb/md_docs_2api_2json.html#autotoc_md258", null ],
        [ "cwist_json_begin_array / cwist_json_end_array", "d8/deb/md_docs_2api_2json.html#autotoc_md259", null ],
        [ "cwist_json_get_raw", "d8/deb/md_docs_2api_2json.html#autotoc_md260", null ],
        [ "cwist_json_builder_destroy", "d8/deb/md_docs_2api_2json.html#autotoc_md261", null ]
      ] ],
      [ "Example", "d8/deb/md_docs_2api_2json.html#autotoc_md262", null ]
    ] ],
    [ "Live message runtime (experimental)", "db/dbb/md_docs_2api_2livemsg.html", [
      [ "Minimal server", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md264", null ],
      [ "Configuration", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md265", null ],
      [ "Message and result ownership", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md266", null ],
      [ "Replies, push, and backpressure", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md267", null ],
      [ "External signaling and embedding", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md268", null ],
      [ "Validation", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md269", null ]
    ] ],
    [ "Middleware API", "da/dbc/md_docs_2api_2middleware.html", [
      [ "Functions", "da/dbc/md_docs_2api_2middleware.html#autotoc_md271", [
        [ "cwist_app_use", "da/dbc/md_docs_2api_2middleware.html#autotoc_md272", null ]
      ] ],
      [ "Built-in Middlewares", "da/dbc/md_docs_2api_2middleware.html#autotoc_md273", [
        [ "Request ID Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md274", null ],
        [ "Access Log Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md275", [
          [ "Async log output", "da/dbc/md_docs_2api_2middleware.html#autotoc_md276", null ]
        ] ],
        [ "Rate Limiter Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md277", null ],
        [ "Redis-backed shared rate limiter", "da/dbc/md_docs_2api_2middleware.html#autotoc_md278", null ],
        [ "Session Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md279", null ],
        [ "CORS Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md280", null ],
        [ "Prometheus Metrics Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md281", null ],
        [ "JWT Auth Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md282", null ],
        [ "Compression Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md283", null ]
      ] ],
      [ "Creating Custom Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md284", null ]
    ] ],
    [ "ORM API", "da/df8/md_docs_2api_2orm.html", [
      [ "Types and Enums", "da/df8/md_docs_2api_2orm.html#autotoc_md286", [
        [ "cwist_orm_t", "da/df8/md_docs_2api_2orm.html#autotoc_md287", null ],
        [ "cwist_orm_dialect_t", "da/df8/md_docs_2api_2orm.html#autotoc_md288", null ],
        [ "cwist_orm_value_type_t", "da/df8/md_docs_2api_2orm.html#autotoc_md289", null ],
        [ "cwist_orm_value_t", "da/df8/md_docs_2api_2orm.html#autotoc_md290", null ],
        [ "cwist_orm_result_t", "da/df8/md_docs_2api_2orm.html#autotoc_md291", null ]
      ] ],
      [ "Socket Transport", "da/df8/md_docs_2api_2orm.html#autotoc_md292", [
        [ "cwist_db_transfer_sqlite_to_socket", "da/df8/md_docs_2api_2orm.html#autotoc_md293", null ],
        [ "cwist_orm_socketpair_cloexec", "da/df8/md_docs_2api_2orm.html#autotoc_md294", null ]
      ] ],
      [ "Lifecycle and Transactions", "da/df8/md_docs_2api_2orm.html#autotoc_md295", [
        [ "cwist_orm_open_socket", "da/df8/md_docs_2api_2orm.html#autotoc_md296", null ],
        [ "cwist_orm_close_socket", "da/df8/md_docs_2api_2orm.html#autotoc_md297", null ],
        [ "cwist_orm_immediate_commit", "da/df8/md_docs_2api_2orm.html#autotoc_md298", null ],
        [ "cwist_orm_use_dialect", "da/df8/md_docs_2api_2orm.html#autotoc_md299", null ],
        [ "cwist_orm_commit", "da/df8/md_docs_2api_2orm.html#autotoc_md300", null ],
        [ "cwist_orm_rollback", "da/df8/md_docs_2api_2orm.html#autotoc_md301", null ]
      ] ],
      [ "Low-Level SQL", "da/df8/md_docs_2api_2orm.html#autotoc_md302", [
        [ "cwist_orm_exec", "da/df8/md_docs_2api_2orm.html#autotoc_md303", null ],
        [ "cwist_orm_query", "da/df8/md_docs_2api_2orm.html#autotoc_md304", null ]
      ] ],
      [ "High-Level CRUD Helpers", "da/df8/md_docs_2api_2orm.html#autotoc_md305", [
        [ "cwist_orm_insert", "da/df8/md_docs_2api_2orm.html#autotoc_md306", null ],
        [ "cwist_orm_update", "da/df8/md_docs_2api_2orm.html#autotoc_md307", null ],
        [ "cwist_orm_delete", "da/df8/md_docs_2api_2orm.html#autotoc_md308", null ],
        [ "cwist_orm_select", "da/df8/md_docs_2api_2orm.html#autotoc_md309", null ]
      ] ],
      [ "INSERT with RETURNING", "da/df8/md_docs_2api_2orm.html#autotoc_md310", [
        [ "cwist_orm_insert_r", "da/df8/md_docs_2api_2orm.html#autotoc_md311", null ],
        [ "Typed RETURNING Functions", "da/df8/md_docs_2api_2orm.html#autotoc_md312", null ]
      ] ],
      [ "Single-Scalar SELECT", "da/df8/md_docs_2api_2orm.html#autotoc_md313", [
        [ "cwist_orm_select_one", "da/df8/md_docs_2api_2orm.html#autotoc_md314", null ],
        [ "Typed Single-Scalar Functions", "da/df8/md_docs_2api_2orm.html#autotoc_md315", null ]
      ] ],
      [ "Column-Typed Result Sets", "da/df8/md_docs_2api_2orm.html#autotoc_md316", [
        [ "cwist_orm_query_typed", "da/df8/md_docs_2api_2orm.html#autotoc_md317", null ],
        [ "cwist_orm_result_free", "da/df8/md_docs_2api_2orm.html#autotoc_md318", null ],
        [ "cwist_orm_result_column_index", "da/df8/md_docs_2api_2orm.html#autotoc_md319", null ],
        [ "cwist_orm_result_cell", "da/df8/md_docs_2api_2orm.html#autotoc_md320", null ]
      ] ],
      [ "Example", "da/df8/md_docs_2api_2orm.html#autotoc_md321", null ]
    ] ],
    [ "Query & URI API", "dc/d49/md_docs_2api_2query.html", null ],
    [ "Realtime Messaging, WebRTC, and Reverse Proxy API", "d7/dd0/md_docs_2api_2realtime-messaging.html", [
      [ "Redis Client (RESP2)", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md326", [
        [ "Types and Callbacks", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md327", null ],
        [ "Single-Connection API", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md328", null ],
        [ "Pooled Redis API", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md329", null ]
      ] ],
      [ "NATS Client", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md330", [
        [ "Types and Functions", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md331", null ]
      ] ],
      [ "WebRTC DataChannel Server", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md332", [
        [ "Types and Callbacks", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md333", null ],
        [ "Context and Connection Functions", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md334", null ]
      ] ],
      [ "Reverse Proxy", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md335", [
        [ "Global Configuration", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md336", null ],
        [ "Rule Registration and Lifecycle", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md337", null ]
      ] ],
      [ "Example", "d7/dd0/md_docs_2api_2realtime-messaging.html#autotoc_md338", null ]
    ] ],
    [ "Security, Caching, Configuration, OpenAPI, Sequencing, and Arena API", "da/d54/md_docs_2api_2security-and-ops.html", [
      [ "JWT Authentication", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md340", [
        [ "Types and Constants", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md341", null ],
        [ "Signing, Verification, and Claims Access", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md342", null ],
        [ "Sequenced JWT Chunks", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md343", null ]
      ] ],
      [ "WAF-Lite and Output Sanitization", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md344", null ],
      [ "CSRF Protection", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md345", null ],
      [ "Configuration Management", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md346", null ],
      [ "Big Dumb Reply (BDR) Response Cache", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md347", [
        [ "Types", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md348", null ],
        [ "Functions", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md349", null ]
      ] ],
      [ "OpenAPI 3.1 Generation", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md350", null ],
      [ "Sequenced Fragmentation and Authenticated Envelopes", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md351", [
        [ "Constants and Types", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md352", null ],
        [ "Sequencing and Auth Envelope Functions", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md353", null ]
      ] ],
      [ "Request-Scoped Arena Allocator", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md354", null ],
      [ "Example", "da/d54/md_docs_2api_2security-and-ops.html#autotoc_md355", null ]
    ] ],
    [ "Database API", "d5/d11/md_docs_2api_2sql.html", [
      [ "Schema Migrations", "d5/d11/md_docs_2api_2sql.html#autotoc_md362", [
        [ "cwist_db_open", "d5/d11/md_docs_2api_2sql.html#autotoc_md357", null ],
        [ "cwist_db_open_memory", "d5/d11/md_docs_2api_2sql.html#autotoc_md358", null ],
        [ "cwist_db_serialize", "d5/d11/md_docs_2api_2sql.html#autotoc_md359", null ],
        [ "cwist_db_exec", "d5/d11/md_docs_2api_2sql.html#autotoc_md360", null ],
        [ "cwist_db_query", "d5/d11/md_docs_2api_2sql.html#autotoc_md361", null ],
        [ "Return codes", "d5/d11/md_docs_2api_2sql.html#autotoc_md363", null ],
        [ "cwist_migration_t", "d5/d11/md_docs_2api_2sql.html#autotoc_md364", null ],
        [ "cwist_migrate_up", "d5/d11/md_docs_2api_2sql.html#autotoc_md365", null ],
        [ "cwist_migrate_down", "d5/d11/md_docs_2api_2sql.html#autotoc_md366", null ],
        [ "cwist_migrate_version", "d5/d11/md_docs_2api_2sql.html#autotoc_md367", null ]
      ] ]
    ] ],
    [ "Server-Sent Events API", "d0/d89/md_docs_2api_2sse.html", [
      [ "Types", "d0/d89/md_docs_2api_2sse.html#autotoc_md369", [
        [ "cwist_sse_event_t", "d0/d89/md_docs_2api_2sse.html#autotoc_md370", null ],
        [ "cwist_sse_stream_t", "d0/d89/md_docs_2api_2sse.html#autotoc_md371", null ]
      ] ],
      [ "Response mode", "d0/d89/md_docs_2api_2sse.html#autotoc_md372", [
        [ "cwist_sse_response_init", "d0/d89/md_docs_2api_2sse.html#autotoc_md373", null ],
        [ "cwist_sse_response_event", "d0/d89/md_docs_2api_2sse.html#autotoc_md374", null ],
        [ "cwist_sse_response_write", "d0/d89/md_docs_2api_2sse.html#autotoc_md375", null ],
        [ "cwist_sse_response_comment", "d0/d89/md_docs_2api_2sse.html#autotoc_md376", null ]
      ] ],
      [ "Stream mode", "d0/d89/md_docs_2api_2sse.html#autotoc_md377", [
        [ "cwist_sse_stream_open", "d0/d89/md_docs_2api_2sse.html#autotoc_md378", null ],
        [ "cwist_sse_stream_send", "d0/d89/md_docs_2api_2sse.html#autotoc_md379", null ],
        [ "cwist_sse_stream_write", "d0/d89/md_docs_2api_2sse.html#autotoc_md380", null ],
        [ "cwist_sse_stream_comment", "d0/d89/md_docs_2api_2sse.html#autotoc_md381", null ],
        [ "cwist_sse_stream_close", "d0/d89/md_docs_2api_2sse.html#autotoc_md382", null ]
      ] ],
      [ "Convenience macros", "d0/d89/md_docs_2api_2sse.html#autotoc_md383", null ],
      [ "Example", "d0/d89/md_docs_2api_2sse.html#autotoc_md384", null ]
    ] ],
    [ "SString API", "db/d14/md_docs_2api_2sstring.html", null ],
    [ "Validation, Templates, JSON Recovery, and Multipart API", "de/dfb/md_docs_2api_2validation-and-templates.html", [
      [ "Declarative Request Binding", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md396", [
        [ "Rule and Field Types", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md397", null ],
        [ "Error Result Types and Macros", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md398", null ],
        [ "Binding Functions", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md399", null ]
      ] ],
      [ "Template Engine", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md400", [
        [ "Diagnostics Types", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md401", null ],
        [ "Render Functions", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md402", null ]
      ] ],
      [ "Strict JSON Validation (Zod)", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md403", [
        [ "Result Types and Functions", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md404", null ]
      ] ],
      [ "Self-Healing JSON Recovery", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md405", [
        [ "Schema, Configuration, and Result Types", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md406", null ],
        [ "Recovery Functions", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md407", null ]
      ] ],
      [ "Multipart Form-Data Parser", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md408", [
        [ "Types and Functions", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md409", null ]
      ] ],
      [ "Example", "de/dfb/md_docs_2api_2validation-and-templates.html#autotoc_md410", null ]
    ] ],
    [ "WASI targets", "d6/d26/md_docs_2api_2wasi.html", [
      [ "Flavour detection", "d6/d26/md_docs_2api_2wasi.html#autotoc_md412", null ],
      [ "WASI 0.2 socket server", "d6/d26/md_docs_2api_2wasi.html#autotoc_md413", null ],
      [ "WASI preview1 (retired)", "d6/d26/md_docs_2api_2wasi.html#autotoc_md414", [
        [ "What the preview1 build did differently", "d6/d26/md_docs_2api_2wasi.html#autotoc_md415", null ],
        [ "Verification (historical)", "d6/d26/md_docs_2api_2wasi.html#autotoc_md416", null ]
      ] ]
    ] ],
    [ "CWIST on the WASM component model", "d8/d77/md_docs_2api_2wasm-component.html", [
      [ "Why", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md418", null ],
      [ "The boundary", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md419", null ],
      [ "Toolchain status (measured 2026-09-21)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md420", null ],
      [ "Evaluated: preview3-shim (2026-09-23)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md421", null ],
      [ "Landed: native async for streaming/SSE (2026-09-23)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md422", null ],
      [ "Resolved: socket request path under wasip3 (audited 2026-09-22)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md423", null ],
      [ "Stages", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md424", null ],
      [ "Browser runtime gate (WASI 0.2)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md425", null ],
      [ "Measured while building stage 2", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md426", null ],
      [ "Non-goals", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md427", null ]
    ] ],
    [ "CWIST on WebAssembly (WASI Component Pipeline)", "d5/d0e/md_docs_2api_2wasm.html", [
      [ "Building", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md429", null ],
      [ "What is in the WASM build", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md430", null ],
      [ "Request dispatch from JS", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md431", null ],
      [ "Databases under WASM", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md432", null ],
      [ "Sessions and cookies", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md433", null ],
      [ "Streaming through the boundary", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md434", null ],
      [ "Runnable example: Service Worker app", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md435", null ],
      [ "Streaming producer (handlers generate the body chunk-by-chunk)", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md436", null ]
    ] ],
    [ "WebSocket API", "db/dc5/md_docs_2api_2websocket.html", [
      [ "Functions", "db/dc5/md_docs_2api_2websocket.html#autotoc_md438", [
        [ "cwist_websocket_upgrade", "db/dc5/md_docs_2api_2websocket.html#autotoc_md439", null ],
        [ "cwist_websocket_upgrade_ex", "db/dc5/md_docs_2api_2websocket.html#autotoc_md440", null ],
        [ "Origin policy", "db/dc5/md_docs_2api_2websocket.html#autotoc_md441", null ],
        [ "cwist_websocket_request", "db/dc5/md_docs_2api_2websocket.html#autotoc_md442", null ],
        [ "cwist_websocket_receive", "db/dc5/md_docs_2api_2websocket.html#autotoc_md443", null ],
        [ "cwist_websocket_send", "db/dc5/md_docs_2api_2websocket.html#autotoc_md444", null ]
      ] ],
      [ "Opcode Types", "db/dc5/md_docs_2api_2websocket.html#autotoc_md445", null ],
      [ "Integration with cwist_app", "db/dc5/md_docs_2api_2websocket.html#autotoc_md446", null ],
      [ "Async (C1M) WebSocket API", "db/dc5/md_docs_2api_2websocket.html#autotoc_md447", [
        [ "cwist_app_ws_async", "db/dc5/md_docs_2api_2websocket.html#autotoc_md448", null ],
        [ "cwist_app_ws_async_ex", "db/dc5/md_docs_2api_2websocket.html#autotoc_md449", null ],
        [ "cwist_ws_on_message_t", "db/dc5/md_docs_2api_2websocket.html#autotoc_md450", null ],
        [ "cwist_websocket_async_send", "db/dc5/md_docs_2api_2websocket.html#autotoc_md451", null ],
        [ "cwist_websocket_async_close", "db/dc5/md_docs_2api_2websocket.html#autotoc_md452", null ]
      ] ],
      [ "GraphQL subscriptions (graphql-ws)", "db/dc5/md_docs_2api_2websocket.html#autotoc_md453", [
        [ "cwist_app_graphql_ws", "db/dc5/md_docs_2api_2websocket.html#autotoc_md454", null ]
      ] ],
      [ "Running your own reactor", "db/dc5/md_docs_2api_2websocket.html#autotoc_md455", [
        [ "cwist_reactor_ignore_global_shutdown", "db/dc5/md_docs_2api_2websocket.html#autotoc_md456", null ],
        [ "Teardown order", "db/dc5/md_docs_2api_2websocket.html#autotoc_md457", null ]
      ] ]
    ] ],
    [ "Deferred HTTP ownership under full GC", "df/dc5/md_docs_2async-gc-ownership.html", [
      [ "Handoff sequence", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md459", null ],
      [ "Ownership inventory", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md460", [
        [ "Borrowed and external state", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md461", null ]
      ] ],
      [ "HTTP/2 queue ownership", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md462", null ],
      [ "Verification and limits", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md463", null ],
      [ "Scheduler and IO queue ownership", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md464", null ]
    ] ],
    [ "Compile-time build options", "d5/d9e/md_docs_2build-options.html", null ],
    [ "C1M file limits", "db/d4d/md_docs_2c1m-file-limits.html", [
      [ "Cause", "db/d4d/md_docs_2c1m-file-limits.html#autotoc_md467", null ],
      [ "Change", "db/d4d/md_docs_2c1m-file-limits.html#autotoc_md468", null ],
      [ "Tuning", "db/d4d/md_docs_2c1m-file-limits.html#autotoc_md469", null ],
      [ "Checks", "db/d4d/md_docs_2c1m-file-limits.html#autotoc_md470", null ]
    ] ],
    [ "Classic pool burst starvation (#25 follow-up)", "d9/d56/md_docs_2classic-pool-starvation.html", [
      [ "Cause and change", "d9/d56/md_docs_2classic-pool-starvation.html#autotoc_md472", null ],
      [ "Deterministic regression", "d9/d56/md_docs_2classic-pool-starvation.html#autotoc_md473", null ],
      [ "Validation status", "d9/d56/md_docs_2classic-pool-starvation.html#autotoc_md474", null ],
      [ "HTTP measurements and limits", "d9/d56/md_docs_2classic-pool-starvation.html#autotoc_md475", null ]
    ] ],
    [ "RFC conformance audit", "dc/dd8/md_docs_2conformance_2rfc-audit.html", [
      [ "HTTP semantics and HTTP/1.1 (RFC 9110, 9111, 9112)", "dc/dd8/md_docs_2conformance_2rfc-audit.html#autotoc_md477", null ],
      [ "HTTP/2 (RFC 9113) and HPACK (RFC 7541)", "dc/dd8/md_docs_2conformance_2rfc-audit.html#autotoc_md478", null ],
      [ "HTTP/3 (RFC 9114), QPACK (RFC 9204), QUIC (RFC 9000, 9001, 9368)", "dc/dd8/md_docs_2conformance_2rfc-audit.html#autotoc_md479", null ],
      [ "WebSocket (RFC 6455)", "dc/dd8/md_docs_2conformance_2rfc-audit.html#autotoc_md480", null ]
    ] ],
    [ "Cooperative queuing in the C1M reactor's batch drain (issue #25)", "d1/ddd/md_docs_2cooperative-queuing.html", [
      [ "Background", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md482", null ],
      [ "The gap", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md483", null ],
      [ "The fix", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md484", null ],
      [ "Measured effect", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md485", null ],
      [ "What this does not fix", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md486", null ],
      [ "Tuning", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md487", null ]
    ] ],
    [ "ADR-0001: Restore HTTP response caching through an explicit public FIXED contract", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html", [
      [ "Context", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md489", null ],
      [ "Decision", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md490", [
        [ "1. One parsed eligibility boundary", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md491", null ],
        [ "2. Cache representations, not wire responses", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md492", null ],
        [ "3. Isolate ownership, provenance and capacity", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md493", null ],
        [ "4. Make the compatibility change explicit", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md494", null ]
      ] ],
      [ "Alternatives considered", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md495", null ],
      [ "Consequences", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md496", null ],
      [ "Implementation and release gates", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md497", null ],
      [ "Evidence and source anchors", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md498", null ]
    ] ],
    [ "ADR-0002: TLS certificate hot reload keeps the session-ticket key (STEK) unchanged", "d1/dd3/md_docs_2decisions_20002-tls-hot-reload-stek.html", [
      [ "Context", "d1/dd3/md_docs_2decisions_20002-tls-hot-reload-stek.html#autotoc_md500", null ],
      [ "Decision", "d1/dd3/md_docs_2decisions_20002-tls-hot-reload-stek.html#autotoc_md501", null ],
      [ "Consequences", "d1/dd3/md_docs_2decisions_20002-tls-hot-reload-stek.html#autotoc_md502", null ]
    ] ],
    [ "Prebuilt release assets", "d1/da3/md_docs_2deployment_2release-assets.html", [
      [ "Release branch policy", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md505", null ],
      [ "Platform coverage in release notes", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md506", null ],
      [ "Using a fat bundle", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md507", null ],
      [ "Using the amalgamation", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md508", null ],
      [ "Re-running", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md509", null ]
    ] ],
    [ "Deploy the WASI 0.2 example with Wasmtime", "db/de3/md_docs_2deployment_2wasmtime-appliance.html", [
      [ "Scope and safety", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md511", null ],
      [ "1. Build a known revision", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md512", null ],
      [ "2. Separate the artifact from state", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md513", null ],
      [ "3. Start and verify", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md514", null ],
      [ "4. Restart, back up, and restore", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md515", null ],
      [ "Before adapting this for production", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md516", null ]
    ] ],
    [ "Zero-downtime restart via socket handoff", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html", [
      [ "Requirements", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md518", null ],
      [ "Handoff sequence", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md519", null ],
      [ "systemd integration", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md520", null ],
      [ "UDP and HTTP/3", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md521", null ],
      [ "Verifying a deploy", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md522", null ]
    ] ],
    [ "Durable queue required gate", "d3/dd5/md_docs_2durable-queue-gate.html", [
      [ "Local runs", "d3/dd5/md_docs_2durable-queue-gate.html#autotoc_md524", null ],
      [ "Isolated integration gate", "d3/dd5/md_docs_2durable-queue-gate.html#autotoc_md525", null ],
      [ "CI", "d3/dd5/md_docs_2durable-queue-gate.html#autotoc_md526", null ]
    ] ],
    [ "Bare-metal STM32 with CWIST", "de/d87/md_docs_2embedded_2stm32.html", [
      [ "Supported targets and validation", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md528", null ],
      [ "Build the firmware inputs", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md529", null ],
      [ "Port hooks and runtime contract", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md530", null ],
      [ "HTTP over raw lwIP", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md531", null ],
      [ "Memory sizing", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md532", [
        [ "Request arenas", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md533", null ],
        [ "Connections and responses", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md534", null ],
        [ "lwIP pools", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md535", null ]
      ] ],
      [ "HTTPS", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md536", null ],
      [ "Limitations", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md537", null ]
    ] ],
    [ "FIXED endpoint caching: current behavior", "d3/ddd/md_docs_2fixed-cache-status.html", [
      [ "What the runtime actually does today", "d3/ddd/md_docs_2fixed-cache-status.html#autotoc_md539", null ],
      [ "Evidence", "d3/ddd/md_docs_2fixed-cache-status.html#autotoc_md540", null ],
      [ "Why the learning block is not simply moved", "d3/ddd/md_docs_2fixed-cache-status.html#autotoc_md541", null ],
      [ "Recommended handling", "d3/ddd/md_docs_2fixed-cache-status.html#autotoc_md542", null ]
    ] ],
    [ "Full GC: Automatic Resource Reclamation in CWIST", "d9/dd1/md_docs_2GC.html", [
      [ "Motivation", "d9/dd1/md_docs_2GC.html#autotoc_md544", null ],
      [ "Design", "d9/dd1/md_docs_2GC.html#autotoc_md545", [
        [ "1. cwist_full_gc(bool) - the global toggle", "d9/dd1/md_docs_2GC.html#autotoc_md546", null ],
        [ "2. Reclamation engine: libttak epoch GC", "d9/dd1/md_docs_2GC.html#autotoc_md547", null ],
        [ "3. Thread/process exit sweeps", "d9/dd1/md_docs_2GC.html#autotoc_md548", null ],
        [ "4. Pseudo-RAII for handle-like locals", "d9/dd1/md_docs_2GC.html#autotoc_md549", null ],
        [ "5. Transparent malloc interception", "d9/dd1/md_docs_2GC.html#autotoc_md550", null ],
        [ "6. cwist_alloc internals", "d9/dd1/md_docs_2GC.html#autotoc_md551", null ],
        [ "7. Explicit flushes and reclamation", "d9/dd1/md_docs_2GC.html#autotoc_md552", null ]
      ] ],
      [ "Semantics summary", "d9/dd1/md_docs_2GC.html#autotoc_md553", null ],
      [ "Non-goals and notes", "d9/dd1/md_docs_2GC.html#autotoc_md554", null ],
      [ "Known performance caveat", "d9/dd1/md_docs_2GC.html#autotoc_md555", null ]
    ] ],
    [ "HTTP/1.1 pipeline fairness and framing", "d2/dc2/md_docs_2http-reactor-fairness.html", [
      [ "Scope", "d2/dc2/md_docs_2http-reactor-fairness.html#autotoc_md557", null ],
      [ "Behavioral regression tests", "d2/dc2/md_docs_2http-reactor-fairness.html#autotoc_md558", null ],
      [ "Performance claim boundary", "d2/dc2/md_docs_2http-reactor-fairness.html#autotoc_md559", null ],
      [ "Internal API compatibility", "d2/dc2/md_docs_2http-reactor-fairness.html#autotoc_md560", null ]
    ] ],
    [ "HTTP/3 connection migration", "d8/d64/md_docs_2http3-migration.html", [
      [ "Result for issue #407", "d8/d64/md_docs_2http3-migration.html#autotoc_md562", null ],
      [ "Run the test", "d8/d64/md_docs_2http3-migration.html#autotoc_md563", null ],
      [ "Test coverage", "d8/d64/md_docs_2http3-migration.html#autotoc_md564", null ],
      [ "Limits", "d8/d64/md_docs_2http3-migration.html#autotoc_md565", null ]
    ] ],
    [ "CWIST API 레퍼런스", "d3/d38/md_docs_2ko_2api-quickref.html", [
      [ "에러 처리", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md567", [
        [ "make_error", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md568", null ],
        [ "cwist_error_is_ok / cwist_error_is_ok_extern", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md569", null ],
        [ "그 밖에 export한 inline 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md570", null ]
      ] ],
      [ "SString (cwist_sstring)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md571", [
        [ "라이프사이클", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md572", null ],
        [ "핵심 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md573", null ],
        [ "트림", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md574", null ],
        [ "덧붙이기와 복사", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md575", null ],
        [ "비교와 조회", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md576", null ]
      ] ],
      [ "HTTP", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md577", [
        [ "요청 라이프사이클", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md578", null ],
        [ "응답 라이프사이클", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md579", null ],
        [ "헤더 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md580", null ],
        [ "메서드 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md581", null ],
        [ "소켓 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md582", null ]
      ] ],
      [ "세션 매니저", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md583", [
        [ "아레나", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md584", null ],
        [ "공유 세션 (침습형 참조 카운트)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md585", null ],
        [ "매니저", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md586", null ]
      ] ]
    ] ],
    [ "CWIST API 문서", "dc/d79/md_docs_2ko_2API.html", [
      [ "모듈", "dc/d79/md_docs_2ko_2API.html#autotoc_md588", null ],
      [ "함께 보기", "dc/d79/md_docs_2ko_2API.html#autotoc_md589", null ]
    ] ],
    [ "프레임워크와 앱 API", "da/dc3/md_docs_2ko_2api_2app.html", [
      [ "라우팅", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md596", [
        [ "cwist_app_create", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md591", null ],
        [ "cwist_app_use_https", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md592", null ],
        [ "cwist_app_use_https2 / cwist_use_https2", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md593", null ],
        [ "cwist_app_use_pqc_layer", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md594", null ],
        [ "cwist_app_use_db", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md595", null ],
        [ "cwist_app_get / cwist_app_post", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md597", null ],
        [ "cwist_app_get_ex / _post_ex / _put_ex / _delete_ex / _patch_ex", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md598", null ],
        [ "cwist_app_route_ex", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md599", null ],
        [ "cwist_app_dispatch_memory", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md600", null ],
        [ "cwist_app_ws", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md601", null ],
        [ "cwist_app_ws_ex / cwist_app_ws_opt_ex", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md602", null ],
        [ "cwist_app_ws_allow_origins", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md603", null ],
        [ "cwist_app_ws_set_deflate", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md604", null ],
        [ "cwist_endpoint_opt_t", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md605", null ]
      ] ],
      [ "정적 에셋", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md606", [
        [ "cwist_app_static", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md607", null ]
      ] ],
      [ "에러 처리", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md608", [
        [ "cwist_app_set_error_handler", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md609", null ],
        [ "cwist_app_set_error_handler_ex / cwist_app_register_error_handler_ex", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md610", null ],
        [ "사용하지 않는 변수", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md611", null ]
      ] ],
      [ "헬스 프로브", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md612", [
        [ "cwist_healthz_register_ex", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md613", null ]
      ] ],
      [ "gRPC 메서드", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md614", [
        [ "cwist_app_grpc_unary_ex / cwist_app_grpc_stream_ex", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md615", null ]
      ] ],
      [ "동시성과 스레드 안전성", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md616", null ],
      [ "메모리 소유권 규칙", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md617", [
        [ "cwist_app_listen", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md618", null ]
      ] ],
      [ "인메모리 테스트 클라이언트", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md619", [
        [ "cwist_test_client_create / cwist_test_client_destroy", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md620", null ],
        [ "요청 헬퍼", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md621", null ],
        [ "쿠키 저장소", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md622", null ],
        [ "테스트 단언 매크로", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md623", null ]
      ] ]
    ] ],
    [ "쿠키 API", "db/d04/md_docs_2ko_2api_2cookie.html", [
      [ "쿠키 읽기", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md625", [
        [ "cwist_cookie_parse", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md626", null ],
        [ "cwist_cookie_get", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md627", null ]
      ] ],
      [ "쿠키 쓰기", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md628", [
        [ "cwist_cookie_options", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md629", null ],
        [ "cwist_cookie_set", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md630", null ],
        [ "cwist_cookie_delete", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md631", null ],
        [ "cwist_cookie_delete_ex", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md632", null ]
      ] ],
      [ "인코딩", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md633", [
        [ "cwist_cookie_encode", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md634", null ],
        [ "cwist_cookie_decode", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md635", null ]
      ] ],
      [ "예제", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md636", null ]
    ] ],
    [ "데이터베이스 드라이버, 풀, 마이그레이션, 동기화 및 암호화 API", "d7/d31/md_docs_2ko_2api_2db-drivers.html", [
      [ "SQLite 커넥션 풀", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md638", [
        [ "cwist_db_pool_t", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md639", null ],
        [ "cwist_db_pool_create", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md640", null ],
        [ "cwist_db_pool_destroy", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md641", null ],
        [ "cwist_db_pool_destroy_timeout", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md642", null ],
        [ "cwist_db_pool_acquire / cwist_db_pool_acquire_timeout", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md643", null ],
        [ "cwist_db_pool_release / cwist_db_pool_in_use", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md644", null ],
        [ "cwist_db_pool_exec / cwist_db_pool_query", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md645", null ]
      ] ],
      [ "PostgreSQL 클라이언트 드라이버", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md646", [
        [ "cwist_pg_t", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md647", null ],
        [ "cwist_pg_connect / cwist_pg_disconnect / cwist_pg_is_connected", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md648", null ],
        [ "cwist_pg_exec / cwist_pg_exec_params", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md649", null ],
        [ "cwist_pg_begin / cwist_pg_commit / cwist_pg_rollback / cwist_pg_last_error", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md650", null ]
      ] ],
      [ "MySQL / MariaDB 클라이언트 드라이버", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md651", [
        [ "cwist_mysql_t", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md652", null ],
        [ "cwist_mysql_connect / cwist_mysql_disconnect / cwist_mysql_is_connected", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md653", null ],
        [ "cwist_mysql_exec / cwist_mysql_exec_params", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md654", null ],
        [ "cwist_mysql_begin / cwist_mysql_commit / cwist_mysql_rollback / cwist_mysql_last_error", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md655", null ]
      ] ],
      [ "스키마 마이그레이션", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md656", [
        [ "반환 코드", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md657", null ],
        [ "cwist_migration_t", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md658", null ],
        [ "cwist_migrate_up / cwist_migrate_down / cwist_migrate_version", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md659", null ]
      ] ],
      [ "NukeDB 영속 미러", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md660", [
        [ "반환 코드", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md661", null ],
        [ "cwist_nuke_db_t", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md662", null ],
        [ "생명주기 및 동기화 함수", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md663", null ],
        [ "cwist_nuke_serialize / cwist_nuke_deserialize", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md664", null ]
      ] ],
      [ "데이터베이스 블롭 암호화", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md665", [
        [ "상수", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md666", null ],
        [ "cwist_db_crypt_ctx_t", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md667", null ],
        [ "cwist_db_crypt_seal / cwist_db_crypt_open / cwist_db_crypt_open_legacy", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md668", null ]
      ] ],
      [ "서버 간 데이터베이스 동기화", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md669", [
        [ "상수", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md670", null ],
        [ "cwist_db_sync_serve / cwist_db_sync_pull", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md671", null ]
      ] ],
      [ "예제", "d7/d31/md_docs_2ko_2api_2db-drivers.html#autotoc_md672", null ]
    ] ],
    [ "GraphQL 및 구독 API", "d9/d3a/md_docs_2ko_2api_2graphql.html", [
      [ "쿼리 및 뮤테이션", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md674", [
        [ "제한 상수 및 타입", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md675", null ],
        [ "스키마 및 실행 함수", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md676", null ]
      ] ],
      [ "구독 (graphql-transport-ws)", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md677", [
        [ "상수 및 타입", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md678", null ],
        [ "엔드포인트 생명주기 및 등록", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md679", null ],
        [ "저수준 업그레이드 및 리액터 연결", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md680", null ],
        [ "이벤트 소스와 브로커 발행", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md681", null ]
      ] ],
      [ "예제", "d9/d3a/md_docs_2ko_2api_2graphql.html#autotoc_md682", null ]
    ] ],
    [ "gRPC 및 Protobuf API", "d7/d3b/md_docs_2ko_2api_2grpc.html", [
      [ "서버 및 프레이밍", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md684", [
        [ "cwist_grpc_status_t", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md685", null ],
        [ "핵심 타입 및 콜백", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md686", null ],
        [ "메시지 인코딩, 디코딩 및 응답", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md687", null ],
        [ "스트림 조작 및 메타데이터", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md688", null ],
        [ "앱 등록, 내장 서비스 및 HTTP/2 훅", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md689", null ]
      ] ],
      [ "gRPC 클라이언트", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md690", [
        [ "cwist_grpc_client_options", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md691", null ],
        [ "클라이언트 및 호출 함수", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md692", null ]
      ] ],
      [ "gRPC 클라이언트 채널", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md693", [
        [ "정책, 상태 및 옵션", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md694", null ],
        [ "채널 함수", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md695", null ]
      ] ],
      [ "Protobuf 와이어 헬퍼", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md696", [
        [ "타입 및 상수", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md697", null ],
        [ "라이터 함수", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md698", null ],
        [ "리더, 비트 로드 및 ZigZag 헬퍼", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md699", null ]
      ] ],
      [ "예제", "d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md700", null ]
    ] ],
    [ "HTML 컴포넌트, 스코프 CSS, 프래그먼트, 에셋", "d1/df9/md_docs_2ko_2api_2html.html", [
      [ "컴포넌트", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md702", [
        [ "cwist_html_component_create / cwist_html_component_destroy", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md703", null ],
        [ "cwist_html_component_instantiate", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md704", null ]
      ] ],
      [ "스코프 CSS", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md705", [
        [ "cwist_css_scope_init / cwist_css_scope_destroy", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md706", null ],
        [ "cwist_css_scope_class", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md707", null ],
        [ "cwist_css_scope_add_rule", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md708", null ],
        [ "cwist_css_scope_generate_stylesheet", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md709", null ]
      ] ],
      [ "HTML over the wire", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md710", [
        [ "cwist_http_request_wants_fragment / cwist_http_request_fragment_target", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md711", null ],
        [ "cwist_http_response_set_view", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md712", null ],
        [ "cwist_http_response_set_html", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md713", null ],
        [ "cwist_http_response_add_oob", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md714", null ],
        [ "cwist_http_response_html_redirect", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md715", null ],
        [ "핸들러 예제", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md716", null ]
      ] ],
      [ "에셋 파이프라인", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md717", [
        [ "cwist_css_minify / cwist_css_bundle", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md718", null ],
        [ "cwist_app_asset_add / cwist_app_asset_add_file / cwist_app_asset_url", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md719", null ],
        [ "한데 묶기", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md720", null ]
      ] ],
      [ "WASM에서 같은 뷰 렌더링하기", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md721", null ],
      [ "예제", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md722", null ]
    ] ],
    [ "HTTP 코어 API", "db/ddd/md_docs_2ko_2api_2http.html", [
      [ "상수", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md724", [
        [ "cwist_http_request_create", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md725", null ],
        [ "cwist_http_parse_request", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md726", null ],
        [ "cwist_http_receive_request", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md727", null ],
        [ "cwist_http_response_create", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md728", null ],
        [ "cwist_http_response_send_file", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md729", null ],
        [ "cwist_http_header_add", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md730", null ],
        [ "cwist_http_response_header_add", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md731", null ],
        [ "cwist_http_header_get", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md732", null ],
        [ "요청과 응답 필드 접근 함수", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md733", null ],
        [ "cwist_mux_handle_ex / cwist_mux_group_handle_ex", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md734", null ]
      ] ],
      [ "세션", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md735", [
        [ "cwist_session_detach", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md736", null ]
      ] ],
      [ "서버 코어", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md737", [
        [ "Keep-alive 처리", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md738", null ],
        [ "회귀 테스트", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md739", null ],
        [ "cwist_http_server_loop", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md740", null ],
        [ "cwist_accept_socket", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md741", null ],
        [ "cwist_http_continuation_shed_count", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md742", null ]
      ] ],
      [ "보안 헤더", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md743", [
        [ "cwist_http_response_add_security_headers", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md744", null ],
        [ "cwist_http_response_add_hsts", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md745", null ]
      ] ]
    ] ],
    [ "HTTP/3 서버, HTTP/3 클라이언트 및 HTTP 클라이언트 API", "d0/d31/md_docs_2ko_2api_2http3-client.html", [
      [ "HTTP/3 클라이언트", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md747", [
        [ "타입", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md748", null ],
        [ "생명주기 및 설정", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md749", null ],
        [ "요청 실행 및 데이터그램", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md750", null ],
        [ "WebTransport 클라이언트", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md751", null ]
      ] ],
      [ "HTTP/3 서버", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md752", [
        [ "상수, 콜백 및 컨텍스트", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md753", null ],
        [ "생명주기, 핫 리로드 및 이벤트 루프", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md754", null ],
        [ "0-RTT, 푸시 및 스트림 우선순위", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md755", null ],
        [ "서버 데이터그램", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md756", null ],
        [ "서버 WebTransport", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md757", null ],
        [ "진단 및 네트워크 복원력 타임아웃", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md758", null ]
      ] ],
      [ "통합 HTTP/1.1 및 HTTP/2 클라이언트", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md759", [
        [ "함수", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md760", null ]
      ] ],
      [ "예제", "d0/d31/md_docs_2ko_2api_2http3-client.html#autotoc_md761", null ]
    ] ],
    [ "HTTPS API", "d2/d2f/md_docs_2ko_2api_2https.html", [
      [ "애플리케이션에서 HTTP/3 사용하기", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md769", [
        [ "cwist_https_init_context", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md763", null ],
        [ "cwist_https_init_context_with_options", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md764", null ],
        [ "cwist_https_accept", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md765", null ],
        [ "cwist_https_send_response", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md766", null ],
        [ "cwist_https_connection_uses_http2", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md767", null ],
        [ "cwist_http2_serve_connection", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md768", null ],
        [ "cwist_app_http3_context", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md770", null ],
        [ "cwist_http3_request_conn", "d2/d2f/md_docs_2ko_2api_2https.html#autotoc_md771", null ]
      ] ]
    ] ],
    [ "작업 큐, 비동기 I/O, io_uring SQPOLL 및 lwIP 포트 API", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html", [
      [ "영속 작업 큐", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md773", [
        [ "타입 및 옵션", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md774", null ],
        [ "큐 생명주기 및 작업 조작", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md775", null ]
      ] ],
      [ "백그라운드 스케줄러", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md776", [
        [ "타입 및 함수", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md777", null ]
      ] ],
      [ "플랫폼 독립 비동기 I/O 큐", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md778", [
        [ "타입 및 함수", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md779", null ]
      ] ],
      [ "Linux io_uring SQPOLL 엔진", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md780", [
        [ "타입 및 함수", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md781", null ]
      ] ],
      [ "lwIP 원시 TCP 어댑터", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md782", [
        [ "설정, 상태 및 통계 타입", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md783", null ],
        [ "리스너 및 TLS 함수", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md784", null ]
      ] ],
      [ "예제", "dd/dee/md_docs_2ko_2api_2jobs-and-io.html#autotoc_md785", null ]
    ] ],
    [ "JSON 빌더 API", "d8/d3f/md_docs_2ko_2api_2json.html", [
      [ "키", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md787", null ],
      [ "함수", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md788", [
        [ "cwist_json_builder_create", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md789", null ],
        [ "cwist_json_begin_object / cwist_json_end_object", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md790", null ],
        [ "cwist_json_begin_object_key", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md791", null ],
        [ "cwist_json_add_string", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md792", null ],
        [ "cwist_json_add_int", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md793", null ],
        [ "cwist_json_add_bool", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md794", null ],
        [ "cwist_json_add_null", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md795", null ],
        [ "cwist_json_begin_array / cwist_json_end_array", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md796", null ],
        [ "cwist_json_get_raw", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md797", null ],
        [ "cwist_json_builder_destroy", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md798", null ]
      ] ],
      [ "예제", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md799", null ]
    ] ],
    [ "라이브 메시지 런타임(실험적)", "d2/daa/md_docs_2ko_2api_2livemsg.html", [
      [ "최소 서버", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md801", null ],
      [ "설정", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md802", null ],
      [ "메시지와 결과의 소유권", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md803", null ],
      [ "응답, 푸시, 백프레셔", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md804", null ],
      [ "외부 시그널링과 임베딩", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md805", null ],
      [ "검증", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md806", null ]
    ] ],
    [ "미들웨어 API", "d5/d3e/md_docs_2ko_2api_2middleware.html", [
      [ "함수", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md808", [
        [ "cwist_app_use", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md809", null ]
      ] ],
      [ "내장 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md810", [
        [ "Request ID 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md811", null ],
        [ "액세스 로그 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md812", [
          [ "비동기 로그 출력", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md813", null ]
        ] ],
        [ "속도 제한 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md814", null ],
        [ "Redis 기반 공유 속도 제한", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md815", null ],
        [ "세션 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md816", null ],
        [ "CORS 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md817", null ],
        [ "Prometheus 메트릭 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md818", null ],
        [ "JWT 인증 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md819", null ],
        [ "압축 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md820", null ]
      ] ],
      [ "커스텀 미들웨어 만들기", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md821", null ]
    ] ],
    [ "ORM API", "dd/d0e/md_docs_2ko_2api_2orm.html", [
      [ "타입 및 열거형", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md823", [
        [ "cwist_orm_t", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md824", null ],
        [ "cwist_orm_dialect_t", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md825", null ],
        [ "cwist_orm_value_type_t", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md826", null ],
        [ "cwist_orm_value_t", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md827", null ],
        [ "cwist_orm_result_t", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md828", null ]
      ] ],
      [ "소켓 전송", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md829", [
        [ "cwist_db_transfer_sqlite_to_socket", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md830", null ],
        [ "cwist_orm_socketpair_cloexec", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md831", null ]
      ] ],
      [ "생명주기 및 트랜잭션", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md832", [
        [ "cwist_orm_open_socket", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md833", null ],
        [ "cwist_orm_close_socket", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md834", null ],
        [ "cwist_orm_immediate_commit", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md835", null ],
        [ "cwist_orm_use_dialect", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md836", null ],
        [ "cwist_orm_commit", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md837", null ],
        [ "cwist_orm_rollback", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md838", null ]
      ] ],
      [ "저수준 SQL", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md839", [
        [ "cwist_orm_exec", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md840", null ],
        [ "cwist_orm_query", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md841", null ]
      ] ],
      [ "고수준 CRUD 헬퍼", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md842", [
        [ "cwist_orm_insert", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md843", null ],
        [ "cwist_orm_update", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md844", null ],
        [ "cwist_orm_delete", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md845", null ],
        [ "cwist_orm_select", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md846", null ]
      ] ],
      [ "RETURNING 포함 INSERT", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md847", [
        [ "cwist_orm_insert_r", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md848", null ],
        [ "타입별 RETURNING 함수", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md849", null ]
      ] ],
      [ "단일 스칼라 SELECT", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md850", [
        [ "cwist_orm_select_one", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md851", null ],
        [ "타입별 단일 스칼라 함수", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md852", null ]
      ] ],
      [ "컬럼 타입 보존 결과 집합", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md853", [
        [ "cwist_orm_query_typed", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md854", null ],
        [ "cwist_orm_result_free", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md855", null ],
        [ "cwist_orm_result_column_index", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md856", null ],
        [ "cwist_orm_result_cell", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md857", null ]
      ] ],
      [ "예제", "dd/d0e/md_docs_2ko_2api_2orm.html#autotoc_md858", null ]
    ] ],
    [ "쿼리와 URI API", "dd/da8/md_docs_2ko_2api_2query.html", null ],
    [ "실시간 메시징, WebRTC 및 리버스 프록시 API", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html", [
      [ "Redis 클라이언트 (RESP2)", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md863", [
        [ "타입 및 콜백", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md864", null ],
        [ "단일 연결 API", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md865", null ],
        [ "커넥션 풀 Redis API", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md866", null ]
      ] ],
      [ "NATS 클라이언트", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md867", [
        [ "타입 및 함수", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md868", null ]
      ] ],
      [ "WebRTC DataChannel 서버", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md869", [
        [ "타입 및 콜백", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md870", null ],
        [ "컨텍스트 및 연결 함수", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md871", null ]
      ] ],
      [ "리버스 프록시", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md872", [
        [ "전역 설정", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md873", null ],
        [ "규칙 등록 및 생명주기", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md874", null ]
      ] ],
      [ "예제", "d2/db0/md_docs_2ko_2api_2realtime-messaging.html#autotoc_md875", null ]
    ] ],
    [ "보안, 캐싱, 설정, OpenAPI, 시퀀싱 및 아레나 API", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html", [
      [ "JWT 인증", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md877", [
        [ "타입 및 상수", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md878", null ],
        [ "서명, 검증 및 클레임 조회", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md879", null ],
        [ "시퀀스 기반 JWT 청크", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md880", null ]
      ] ],
      [ "WAF-Lite 및 출력 새니타이징", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md881", null ],
      [ "CSRF 보호", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md882", null ],
      [ "설정 관리", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md883", null ],
      [ "Big Dumb Reply (BDR) 응답 캐시", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md884", [
        [ "타입", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md885", null ],
        [ "함수", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md886", null ]
      ] ],
      [ "OpenAPI 3.1 생성", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md887", null ],
      [ "시퀀스 분할 및 인증 봉투", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md888", [
        [ "상수 및 타입", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md889", null ],
        [ "시퀀싱 및 인증 봉투 함수", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md890", null ]
      ] ],
      [ "요청 단위 아레나 할당기", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md891", null ],
      [ "예제", "dc/dc8/md_docs_2ko_2api_2security-and-ops.html#autotoc_md892", null ]
    ] ],
    [ "데이터베이스 API", "d5/d75/md_docs_2ko_2api_2sql.html", [
      [ "스키마 마이그레이션", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md899", [
        [ "cwist_db_open", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md894", null ],
        [ "cwist_db_open_memory", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md895", null ],
        [ "cwist_db_serialize", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md896", null ],
        [ "cwist_db_exec", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md897", null ],
        [ "cwist_db_query", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md898", null ],
        [ "반환 코드", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md900", null ],
        [ "cwist_migration_t", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md901", null ],
        [ "cwist_migrate_up", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md902", null ],
        [ "cwist_migrate_down", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md903", null ],
        [ "cwist_migrate_version", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md904", null ]
      ] ]
    ] ],
    [ "Server-Sent Events API", "d3/df7/md_docs_2ko_2api_2sse.html", [
      [ "타입", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md906", [
        [ "cwist_sse_event_t", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md907", null ],
        [ "cwist_sse_stream_t", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md908", null ]
      ] ],
      [ "응답 모드", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md909", [
        [ "cwist_sse_response_init", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md910", null ],
        [ "cwist_sse_response_event", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md911", null ],
        [ "cwist_sse_response_write", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md912", null ],
        [ "cwist_sse_response_comment", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md913", null ]
      ] ],
      [ "스트림 모드", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md914", [
        [ "cwist_sse_stream_open", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md915", null ],
        [ "cwist_sse_stream_send", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md916", null ],
        [ "cwist_sse_stream_write", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md917", null ],
        [ "cwist_sse_stream_comment", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md918", null ],
        [ "cwist_sse_stream_close", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md919", null ]
      ] ],
      [ "편의 매크로", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md920", null ],
      [ "예제", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md921", null ]
    ] ],
    [ "SString API", "d6/d66/md_docs_2ko_2api_2sstring.html", null ],
    [ "검증, 템플릿, JSON 복구 및 멀티파트 API", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html", [
      [ "선언적 요청 바인딩", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md933", [
        [ "규칙 및 필드 타입", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md934", null ],
        [ "오류 결과 타입 및 매크로", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md935", null ],
        [ "바인딩 함수", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md936", null ]
      ] ],
      [ "템플릿 엔진", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md937", [
        [ "진단 타입", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md938", null ],
        [ "렌더링 함수", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md939", null ]
      ] ],
      [ "엄격한 JSON 검증 (Zod)", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md940", [
        [ "결과 타입 및 함수", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md941", null ]
      ] ],
      [ "자가 복구 JSON 계층", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md942", [
        [ "스키마, 설정 및 결과 타입", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md943", null ],
        [ "복구 함수", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md944", null ]
      ] ],
      [ "멀티파트 폼 데이터 파서", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md945", [
        [ "타입 및 함수", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md946", null ]
      ] ],
      [ "예제", "d4/d6a/md_docs_2ko_2api_2validation-and-templates.html#autotoc_md947", null ]
    ] ],
    [ "WASI 타깃", "d0/d3c/md_docs_2ko_2api_2wasi.html", [
      [ "종류 감지", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md949", null ],
      [ "WASI 0.2 소켓 서버", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md950", null ],
      [ "WASI preview1 (지원 종료)", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md951", [
        [ "preview1 빌드에서 달랐던 점", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md952", null ],
        [ "검증 (과거 기록)", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md953", null ]
      ] ]
    ] ],
    [ "WASM 컴포넌트 모델에서 동작하는 CWIST", "dd/d41/md_docs_2ko_2api_2wasm-component.html", [
      [ "배경", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md955", null ],
      [ "경계", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md956", null ],
      [ "툴체인 현황 (2026-09-21 측정)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md957", null ],
      [ "평가 완료: preview3-shim (2026-09-23)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md958", null ],
      [ "반영 완료: 스트리밍과 SSE용 네이티브 async (2026-09-23)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md959", null ],
      [ "해결됨: wasip3의 소켓 요청 경로 (2026-09-22 조사)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md960", null ],
      [ "단계", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md961", null ],
      [ "브라우저 런타임 게이트 (WASI 0.2)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md962", null ],
      [ "2단계를 구현하며 확인한 사실", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md963", null ],
      [ "비목표", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md964", null ]
    ] ],
    [ "WebAssembly에서 동작하는 CWIST (WASI 컴포넌트 파이프라인)", "d2/d56/md_docs_2ko_2api_2wasm.html", [
      [ "빌드", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md966", null ],
      [ "WASM 빌드에 들어가는 것", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md967", null ],
      [ "JS에서 요청 디스패치하기", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md968", null ],
      [ "WASM에서의 데이터베이스", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md969", null ],
      [ "세션과 쿠키", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md970", null ],
      [ "경계를 넘나드는 스트리밍", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md971", null ],
      [ "실행 가능한 예제: Service Worker 앱", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md972", null ],
      [ "스트리밍 프로듀서 (핸들러가 본문을 청크 단위로 생성)", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md973", null ]
    ] ],
    [ "WebSocket API", "d7/dec/md_docs_2ko_2api_2websocket.html", [
      [ "함수", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md975", [
        [ "cwist_websocket_upgrade", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md976", null ],
        [ "cwist_websocket_upgrade_ex", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md977", null ],
        [ "Origin 정책", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md978", null ],
        [ "cwist_websocket_request", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md979", null ],
        [ "cwist_websocket_receive", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md980", null ],
        [ "cwist_websocket_send", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md981", null ]
      ] ],
      [ "Opcode 종류", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md982", null ],
      [ "cwist_app과의 연동", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md983", null ],
      [ "비동기 (C1M) WebSocket API", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md984", [
        [ "cwist_app_ws_async", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md985", null ],
        [ "cwist_app_ws_async_ex", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md986", null ],
        [ "cwist_ws_on_message_t", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md987", null ],
        [ "cwist_websocket_async_send", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md988", null ],
        [ "cwist_websocket_async_close", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md989", null ]
      ] ],
      [ "GraphQL 구독 (graphql-ws)", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md990", [
        [ "cwist_app_graphql_ws", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md991", null ]
      ] ],
      [ "리액터를 직접 실행할 때", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md992", [
        [ "cwist_reactor_ignore_global_shutdown", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md993", null ],
        [ "해제 순서", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md994", null ]
      ] ]
    ] ],
    [ "full GC에서 deferred HTTP의 소유권", "d3/dcc/md_docs_2ko_2async-gc-ownership.html", [
      [ "핸드오프 순서", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md996", null ],
      [ "소유권 목록", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md997", [
        [ "빌린 상태와 외부 상태", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md998", null ]
      ] ],
      [ "HTTP/2 큐 소유권", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md999", null ],
      [ "검증과 한계", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md1000", null ],
      [ "스케줄러와 IO 큐 소유권", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md1001", null ]
    ] ],
    [ "컴파일 타임 빌드 옵션", "dc/d17/md_docs_2ko_2build-options.html", null ],
    [ "C1M 파일 한도", "db/dc4/md_docs_2ko_2c1m-file-limits.html", [
      [ "원인", "db/dc4/md_docs_2ko_2c1m-file-limits.html#autotoc_md1004", null ],
      [ "변경", "db/dc4/md_docs_2ko_2c1m-file-limits.html#autotoc_md1005", null ],
      [ "튜닝", "db/dc4/md_docs_2ko_2c1m-file-limits.html#autotoc_md1006", null ],
      [ "검사", "db/dc4/md_docs_2ko_2c1m-file-limits.html#autotoc_md1007", null ]
    ] ],
    [ "Classic 풀의 버스트 기아 상태 (#25 후속)", "da/d07/md_docs_2ko_2classic-pool-starvation.html", [
      [ "원인과 변경", "da/d07/md_docs_2ko_2classic-pool-starvation.html#autotoc_md1009", null ],
      [ "결정적 회귀 테스트", "da/d07/md_docs_2ko_2classic-pool-starvation.html#autotoc_md1010", null ],
      [ "검증 상태", "da/d07/md_docs_2ko_2classic-pool-starvation.html#autotoc_md1011", null ],
      [ "HTTP 측정과 한계", "da/d07/md_docs_2ko_2classic-pool-starvation.html#autotoc_md1012", null ]
    ] ],
    [ "RFC 적합성 감사", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html", [
      [ "HTTP 시맨틱과 HTTP/1.1 (RFC 9110, 9111, 9112)", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html#autotoc_md1014", null ],
      [ "HTTP/2 (RFC 9113)와 HPACK (RFC 7541)", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html#autotoc_md1015", null ],
      [ "HTTP/3 (RFC 9114), QPACK (RFC 9204), QUIC (RFC 9000, 9001, 9368)", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html#autotoc_md1016", null ],
      [ "WebSocket (RFC 6455)", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html#autotoc_md1017", null ]
    ] ],
    [ "C1M 리액터 배치 드레인의 협력적 큐잉 (이슈 #25)", "da/d90/md_docs_2ko_2cooperative-queuing.html", [
      [ "배경", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md1019", null ],
      [ "빈틈", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md1020", null ],
      [ "수정", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md1021", null ],
      [ "측정한 효과", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md1022", null ],
      [ "이 수정으로 해결되지 않는 것", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md1023", null ],
      [ "튜닝", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md1024", null ]
    ] ],
    [ "ADR-0001: 명시적인 공개 FIXED 계약으로 HTTP 응답 캐싱 복원하기", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html", [
      [ "배경", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1026", null ],
      [ "결정", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1027", [
        [ "1. 파싱을 거친 단일 자격 경계", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1028", null ],
        [ "2. 와이어 응답이 아니라 표현을 캐시하기", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1029", null ],
        [ "3. 소유권, 출처, 용량 격리하기", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1030", null ],
        [ "4. 호환성 변경을 명시하기", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1031", null ]
      ] ],
      [ "검토한 대안", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1032", null ],
      [ "결과", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1033", null ],
      [ "구현과 릴리스 게이트", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1034", null ],
      [ "근거와 소스 위치", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md1035", null ]
    ] ],
    [ "ADR-0002: TLS 인증서 핫 리로드는 세션 티켓 키(STEK)를 바꾸지 않는다", "d1/d8f/md_docs_2ko_2decisions_20002-tls-hot-reload-stek.html", [
      [ "배경", "d1/d8f/md_docs_2ko_2decisions_20002-tls-hot-reload-stek.html#autotoc_md1037", null ],
      [ "결정", "d1/d8f/md_docs_2ko_2decisions_20002-tls-hot-reload-stek.html#autotoc_md1038", null ],
      [ "결과", "d1/d8f/md_docs_2ko_2decisions_20002-tls-hot-reload-stek.html#autotoc_md1039", null ]
    ] ],
    [ "사전 빌드 릴리스 에셋", "da/dcd/md_docs_2ko_2deployment_2release-assets.html", [
      [ "릴리스 브랜치 정책", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md1042", null ],
      [ "릴리스 노트의 플랫폼 지원 범위", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md1043", null ],
      [ "fat 번들 사용하기", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md1044", null ],
      [ "amalgamation 사용하기", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md1045", null ],
      [ "다시 실행하기", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md1046", null ]
    ] ],
    [ "Wasmtime으로 WASI 0.2 예제 배포하기", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html", [
      [ "범위와 안전 수칙", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md1048", null ],
      [ "1. 확인된 리비전 빌드하기", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md1049", null ],
      [ "2. 아티팩트와 상태 분리하기", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md1050", null ],
      [ "3. 시작하고 검증하기", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md1051", null ],
      [ "4. 재시작, 백업, 복원", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md1052", null ],
      [ "프로덕션용으로 바꾸기 전에", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md1053", null ]
    ] ],
    [ "소켓 핸드오프로 무중단 재시작하기", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html", [
      [ "요구 사항", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md1055", null ],
      [ "핸드오프 순서", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md1056", null ],
      [ "systemd 통합", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md1057", null ],
      [ "UDP와 HTTP/3", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md1058", null ],
      [ "배포 검증", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md1059", null ]
    ] ],
    [ "durable 큐 필수 게이트", "dd/dd4/md_docs_2ko_2durable-queue-gate.html", [
      [ "로컬 실행", "dd/dd4/md_docs_2ko_2durable-queue-gate.html#autotoc_md1061", null ],
      [ "격리된 통합 게이트", "dd/dd4/md_docs_2ko_2durable-queue-gate.html#autotoc_md1062", null ],
      [ "CI", "dd/dd4/md_docs_2ko_2durable-queue-gate.html#autotoc_md1063", null ]
    ] ],
    [ "CWIST로 베어메탈 STM32 개발하기", "d4/dc9/md_docs_2ko_2embedded_2stm32.html", [
      [ "지원 타깃과 검증", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1065", null ],
      [ "펌웨어 입력 빌드하기", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1066", null ],
      [ "포트 훅과 런타임 계약", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1067", null ],
      [ "raw lwIP 위의 HTTP", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1068", null ],
      [ "메모리 크기 산정", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1069", [
        [ "요청 아레나", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1070", null ],
        [ "연결과 응답", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1071", null ],
        [ "lwIP 풀", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1072", null ]
      ] ],
      [ "HTTPS", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1073", null ],
      [ "제한 사항", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md1074", null ]
    ] ],
    [ "FIXED 엔드포인트 캐싱: 현재 동작", "d7/dab/md_docs_2ko_2fixed-cache-status.html", [
      [ "지금 런타임이 실제로 하는 일", "d7/dab/md_docs_2ko_2fixed-cache-status.html#autotoc_md1076", null ],
      [ "근거", "d7/dab/md_docs_2ko_2fixed-cache-status.html#autotoc_md1077", null ],
      [ "학습 블록을 단순히 옮기지 않는 이유", "d7/dab/md_docs_2ko_2fixed-cache-status.html#autotoc_md1078", null ],
      [ "권장 처리 방법", "d7/dab/md_docs_2ko_2fixed-cache-status.html#autotoc_md1079", null ]
    ] ],
    [ "Full GC: CWIST의 자동 리소스 회수", "d1/dde/md_docs_2ko_2GC.html", [
      [ "동기", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1081", null ],
      [ "설계", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1082", [
        [ "1. cwist_full_gc(bool): 전역 스위치", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1083", null ],
        [ "2. 회수 엔진: libttak 에포크 GC", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1084", null ],
        [ "3. 스레드와 프로세스 종료 스윕", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1085", null ],
        [ "4. 핸들 성격의 지역 변수에 쓰는 의사 RAII", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1086", null ],
        [ "5. 투명한 malloc 가로채기", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1087", null ],
        [ "6. cwist_alloc 내부", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1088", null ],
        [ "7. 명시적 플러시와 회수", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1089", null ]
      ] ],
      [ "동작 요약", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1090", null ],
      [ "목표가 아닌 것과 참고 사항", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1091", null ],
      [ "알려진 성능 주의 사항", "d1/dde/md_docs_2ko_2GC.html#autotoc_md1092", null ]
    ] ],
    [ "HTTP/1.1 파이프라인 공정성과 프레이밍", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html", [
      [ "범위", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html#autotoc_md1094", null ],
      [ "동작 회귀 테스트", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html#autotoc_md1095", null ],
      [ "성능 주장의 범위", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html#autotoc_md1096", null ],
      [ "내부 API 호환성", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html#autotoc_md1097", null ]
    ] ],
    [ "HTTP/3 연결 마이그레이션", "d3/d83/md_docs_2ko_2http3-migration.html", [
      [ "이슈 #407의 결과", "d3/d83/md_docs_2ko_2http3-migration.html#autotoc_md1099", null ],
      [ "테스트 실행", "d3/d83/md_docs_2ko_2http3-migration.html#autotoc_md1100", null ],
      [ "테스트 범위", "d3/d83/md_docs_2ko_2http3-migration.html#autotoc_md1101", null ],
      [ "한계", "d3/d83/md_docs_2ko_2http3-migration.html#autotoc_md1102", null ]
    ] ],
    [ "메인테이너 정책", "d4/df1/md_docs_2ko_2maintaining.html", [
      [ "릴리스 범위", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1104", null ],
      [ "의존성", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1105", [
        [ "main과 LTS는 공식 업스트림 릴리스를 따릅니다", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1106", null ],
        [ "긴급 수정은 patches/에 둡니다", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1107", null ],
        [ "고정 버전 변경은 반드시 알립니다", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1108", null ],
        [ "dev에는 실험적인 포크를 둘 수 있습니다", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1109", null ]
      ] ],
      [ "WebTransport", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1110", null ],
      [ "릴리스 절차", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1111", [
        [ "dev에서 main으로", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1112", null ],
        [ "main 릴리스 태그 만들기", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1113", null ],
        [ "LTS 패치 릴리스", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1114", null ],
        [ "Homebrew 탭", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1115", null ]
      ] ],
      [ "문서 언어", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md1116", null ]
    ] ],
    [ "HTTPS C100k 게이트", "dc/d25/md_docs_2ko_2performance_2https-c100k.html", [
      [ "실행 내용", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1118", null ],
      [ "루프백 포트 공간", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1119", null ],
      [ "결과 (2026-10-17, dev)", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1120", null ],
      [ "결과 (2026-10-18, dev): TLS 위의 C1M", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1121", null ],
      [ "결과 (2026-10-11, dev)", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1122", [
        [ "메모리가 쓰이는 곳", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1123", null ]
      ] ],
      [ "단일 호스트에서 게이트 너머로 확장하기", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1124", null ],
      [ "실행 방법", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md1125", null ]
    ] ],
    [ "HTTPS 풀 작업 큐: 정적 링과 확장 가능한 링 비교", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html", [
      [ "바뀐 점", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1127", null ],
      [ "환경", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1128", null ],
      [ "1. https_pool_init()만의 RSS", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1129", null ],
      [ "2. 워커 4개, 정상 부하와 churn 부하 (3라운드 교차 실행)", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1130", null ],
      [ "3. 링 확장 강제하기: 워커 1개, 풀 스레드 2개, 동시 연결 6000개", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1131", null ],
      [ "4. 확장 중의 순서와 유실: tests/test_https_pool_queue.c", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1132", null ],
      [ "하지 않은 일과 남은 과제", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md1133", null ]
    ] ],
    [ "이슈 #297 시스템 호출 절감 감사 (로컬, 12코어 Ryzen 5600X)", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html", [
      [ "기준 시스템 호출 프로파일", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1135", null ],
      [ "항목별 결과", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1136", [
        [ "1.1 io_uring multishot accept: 부정적 (되돌림)", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1137", null ],
        [ "1.2 더 큰 SQE 배치와 io_uring_enter 줄이기: 이미 구현됨, 나머지는 보류", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1138", null ],
        [ "1.3 accept마다 하는 setsockopt 제거: 부정적 (되돌림)", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1139", null ],
        [ "1.4 시간 캐싱: 이미 구현됨", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1140", null ]
      ] ],
      [ "프로파일이 대신 권하는 작업 (우선순위순)", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1141", null ],
      [ "측정 방법 메모", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md1142", null ]
    ] ],
    [ "교체 가능한 TLS 백엔드 (CWIST_TLS)", "d4/dda/md_docs_2ko_2performance_2tls-backends.html", [
      [ "경계 계층(seam)", "d4/dda/md_docs_2ko_2performance_2tls-backends.html#autotoc_md1144", null ],
      [ "CWIST_TLS=mbedtls에서 강제로 꺼지는 기능", "d4/dda/md_docs_2ko_2performance_2tls-backends.html#autotoc_md1145", null ],
      [ "CWIST_TLS=mbedtls에서 제한되는 기능", "d4/dda/md_docs_2ko_2performance_2tls-backends.html#autotoc_md1146", null ],
      [ "임베디드 번들", "d4/dda/md_docs_2ko_2performance_2tls-backends.html#autotoc_md1147", null ]
    ] ],
    [ "옵트인 방식의 wrk 원시 및 보정 지연 시간 히스토그램", "d2/de4/md_docs_2ko_2performance_2wrk-dual-histogram.html", [
      [ "버려도 되는 wrk 체크아웃에서 빌드하기", "d2/de4/md_docs_2ko_2performance_2wrk-dual-histogram.html#autotoc_md1149", null ],
      [ "출력과 해석", "d2/de4/md_docs_2ko_2performance_2wrk-dual-histogram.html#autotoc_md1150", null ],
      [ "검증", "d2/de4/md_docs_2ko_2performance_2wrk-dual-histogram.html#autotoc_md1151", null ]
    ] ],
    [ "io_uring post 작업 웨이크업 회귀 (#25)", "dc/dd4/md_docs_2ko_2reactor-wakeup-regression.html", [
      [ "범위와 원인", "dc/dd4/md_docs_2ko_2reactor-wakeup-regression.html#autotoc_md1153", null ],
      [ "회귀 테스트", "dc/dd4/md_docs_2ko_2reactor-wakeup-regression.html#autotoc_md1154", null ],
      [ "컴포넌트 측정 (2026-09-12)", "dc/dd4/md_docs_2ko_2reactor-wakeup-regression.html#autotoc_md1155", null ]
    ] ],
    [ "CWIST 라이브러리 레퍼런스", "d3/d19/md_docs_2ko_2REFERENCE.html", [
      [ "모듈", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1164", [
        [ "1. SString (스마트 문자열)", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1165", null ],
        [ "2. HTTP 서버", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1166", null ],
        [ "3. HTTPS 지원", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1167", null ],
        [ "4. 쿼리 파싱", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1168", null ],
        [ "5. 데이터베이스 (SQL)", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1169", null ],
        [ "6. SipHash", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1170", null ],
        [ "7. 에러 처리", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1171", null ],
        [ "8. Big Dumb Reply (BDR)", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1172", null ]
      ] ],
      [ "LibTTAK 메모리 기능", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1173", null ],
      [ "예제: Othello Web", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1174", null ],
      [ "의존성", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1175", null ],
      [ "빌드", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md1176", null ]
    ] ],
    [ "라틴방진 참고 문헌", "da/d05/md_docs_2ko_2references_2latin__square__references.html", [
      [ "1. 정의", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1178", null ],
      [ "2. 코드에서 쓰는 구성법", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1179", [
        [ "2.1 유한체(소수 거듭제곱)", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1180", null ],
        [ "2.2 홀수 소수 거듭제곱 p^e, e >= 2", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1181", null ],
        [ "2.3 합성수 차수: MacNeish 곱", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1182", null ],
        [ "2.4 코드가 만들지 않는 것", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1183", null ]
      ] ],
      [ "3. 역사적 표: Gusuryak의 차수 9 쌍", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1184", null ],
      [ "4. CWIST에서의 쓰임: 테스트에서 런타임 설정값 쌍 커버하기", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md1185", null ]
    ] ],
    [ "Mux 알고리즘 참고 문헌", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html", [
      [ "1. 낙서 마방진(Lo Shu, 洛書)", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md1187", null ],
      [ "2. 직교 라틴방진 순열", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md1188", null ],
      [ "3. 계수 행렬과 연립일차방정식 솔버", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md1189", null ],
      [ "4. 반복법으로 크기 값 다듬기", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md1190", null ],
      [ "5. 한 단계 선형 외삽", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md1191", null ],
      [ "이름을 이렇게 지은 이유", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md1192", null ]
    ] ],
    [ "런타임 설정", "d5/d08/md_docs_2ko_2runtime-config.html", [
      [ "상태", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1194", null ],
      [ "프로세스와 서버 모드", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1195", null ],
      [ "Classic 스레드 풀", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1196", null ],
      [ "HTTP/1.1", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1197", null ],
      [ "HTTPS", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1198", null ],
      [ "HTTP/2", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1199", null ],
      [ "HTTP/3", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1200", null ],
      [ "WebSocket", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1201", null ],
      [ "리액터", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1202", null ],
      [ "애플리케이션", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1203", null ],
      [ "Redis", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1204", null ],
      [ "진단", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md1205", null ]
    ] ],
    [ "soak 테스트", "db/d9c/md_docs_2ko_2soak-testing.html", [
      [ "환경", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md1207", null ],
      [ "벤치 서버와 부하 구성", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md1208", null ],
      [ "측정 항목", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md1209", null ],
      [ "PASS와 FAIL 기준", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md1210", null ],
      [ "실패 해석", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md1211", null ]
    ] ],
    [ "CWIST로 CRUD 블로그 만들기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html", [
      [ "1. 애플리케이션 만들기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html#autotoc_md1213", null ],
      [ "2. 라우트 정의하기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html#autotoc_md1214", null ],
      [ "3. JSON을 검증하고 HTTP 의미에 맞게 응답하기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html#autotoc_md1215", null ],
      [ "4. API 테스트하기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html#autotoc_md1216", null ]
    ] ],
    [ "CWIST와 NATS 연동하기", "dd/d38/md_docs_2ko_2tutorials_2nats-integration.html", [
      [ "1. 요청과 워커의 책임 나누기", "dd/d38/md_docs_2ko_2tutorials_2nats-integration.html#autotoc_md1218", null ],
      [ "2. 라우트에서 발행하기", "dd/d38/md_docs_2ko_2tutorials_2nats-integration.html#autotoc_md1219", null ],
      [ "3. 신뢰성 체크리스트", "dd/d38/md_docs_2ko_2tutorials_2nats-integration.html#autotoc_md1220", null ]
    ] ],
    [ "OpenAPI와 Swagger UI로 API 문서화하기", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html", [
      [ "1. 라우트에 어노테이션 달기", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html#autotoc_md1222", [
        [ "어노테이션 태그", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html#autotoc_md1223", null ]
      ] ],
      [ "2. openapi.json 생성하기", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html#autotoc_md1224", null ],
      [ "3. UI 제공하기", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html#autotoc_md1225", null ]
    ] ],
    [ "CWIST로 WebTransport 서버 만들기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html", [
      [ "빌드", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md1227", null ],
      [ "1. HTTP/3과 세션 핸들러 설정하기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md1228", null ],
      [ "2. 세션 프로토콜 설계하기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md1229", [
        [ "WebTransport와 raw 데이터그램 함께 쓰기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md1230", null ]
      ] ],
      [ "3. 안전하게 운영하기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md1231", null ]
    ] ],
    [ "릴리스 코드네임 순서 규격", "d6/de8/md_docs_2ko_2versioning.html", [
      [ "1. 원칙", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md1233", null ],
      [ "2. 두 글자 순서(기본)", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md1234", null ],
      [ "3. 세 글자 확장", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md1235", null ],
      [ "4. 표기", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md1236", null ],
      [ "5. API 안정성 게이트(v4 LTS부터)", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md1237", null ],
      [ "6. 메이저 버전의 첫 번호 매기기", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md1238", null ]
    ] ],
    [ "웹 서버 벤치마크 방법론", "d8/d7e/md_docs_2ko_2webserver-benchmark.html", [
      [ "부하 프로파일", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1240", [
        [ "컨텍스트 스위치 열 해석하기", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1241", null ],
        [ "튜닝한 저지연 실행", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1242", null ]
      ] ],
      [ "CWIST", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1243", null ],
      [ "Actix", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1244", null ],
      [ "Axum", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1245", null ],
      [ "Gin(Go)", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1246", null ],
      [ "Spring Boot(JVM 공정성 설정)", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1247", null ],
      [ "기록하는 메타데이터", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1248", null ],
      [ "지연 시간 분포 차트", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1249", null ],
      [ "알려진 제한 사항", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md1250", null ]
    ] ],
    [ "Maintainer Policies", "da/ddf/md_docs_2maintaining.html", [
      [ "Release scope", "da/ddf/md_docs_2maintaining.html#autotoc_md1252", null ],
      [ "Dependencies", "da/ddf/md_docs_2maintaining.html#autotoc_md1253", [
        [ "main and LTS track official upstream releases", "da/ddf/md_docs_2maintaining.html#autotoc_md1254", null ],
        [ "Urgent fixes live in patches/", "da/ddf/md_docs_2maintaining.html#autotoc_md1255", null ],
        [ "Pin changes are called out", "da/ddf/md_docs_2maintaining.html#autotoc_md1256", null ],
        [ "dev may carry an experimental fork", "da/ddf/md_docs_2maintaining.html#autotoc_md1257", null ]
      ] ],
      [ "WebTransport", "da/ddf/md_docs_2maintaining.html#autotoc_md1258", null ],
      [ "Release process", "da/ddf/md_docs_2maintaining.html#autotoc_md1259", [
        [ "From dev to main", "da/ddf/md_docs_2maintaining.html#autotoc_md1260", null ],
        [ "Tagging a main release", "da/ddf/md_docs_2maintaining.html#autotoc_md1261", null ],
        [ "LTS patch releases", "da/ddf/md_docs_2maintaining.html#autotoc_md1262", null ],
        [ "Homebrew tap", "da/ddf/md_docs_2maintaining.html#autotoc_md1263", null ]
      ] ],
      [ "Docs language", "da/ddf/md_docs_2maintaining.html#autotoc_md1264", null ]
    ] ],
    [ "HTTPS C100k gate", "d0/d49/md_docs_2performance_2https-c100k.html", [
      [ "What runs", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1266", null ],
      [ "Loopback port space", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1267", null ],
      [ "Results (2026-10-17, dev)", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1268", null ],
      [ "Results (2026-10-18, dev): C1M over TLS", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1269", null ],
      [ "Results (2026-10-11, dev)", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1270", [
        [ "Where the memory goes", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1271", null ]
      ] ],
      [ "Scaling past the gate on a single host", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1272", null ],
      [ "Running it", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md1273", null ]
    ] ],
    [ "HTTPS pool task queue: static ring vs growable ring", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html", [
      [ "What changed", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1275", null ],
      [ "Setup", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1276", null ],
      [ "1. RSS of https_pool_init() alone", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1277", null ],
      [ "2. 4 workers, steady and churn load (3 alternating rounds)", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1278", null ],
      [ "3. Forcing the ring to grow: 1 worker, 2 pool threads, 6000 simultaneous connections", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1279", null ],
      [ "4. Order and loss under growth: tests/test_https_pool_queue.c", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1280", null ],
      [ "Not done / open", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md1281", null ]
    ] ],
    [ "Issue #297 syscall-reduction audit (local, 12-core Ryzen 5600X)", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html", [
      [ "Baseline syscall profile", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1283", null ],
      [ "Item results", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1284", [
        [ "1.1 io_uring multishot accept - NEGATIVE (reverted)", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1285", null ],
        [ "1.2 Larger SQE batches / fewer io_uring_enter - ALREADY IMPLEMENTED / BLOCKED", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1286", null ],
        [ "1.3 Per-accept setsockopt removal - NEGATIVE (reverted)", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1287", null ],
        [ "1.4 Time caching - ALREADY IMPLEMENTED", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1288", null ]
      ] ],
      [ "What the profile says to do instead (ranked)", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1289", null ],
      [ "Method notes", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md1290", null ]
    ] ],
    [ "Pluggable TLS backend (CWIST_TLS)", "d9/dda/md_docs_2performance_2tls-backends.html", [
      [ "The seam", "d9/dda/md_docs_2performance_2tls-backends.html#autotoc_md1292", null ],
      [ "Forced-off features under CWIST_TLS=mbedtls", "d9/dda/md_docs_2performance_2tls-backends.html#autotoc_md1293", null ],
      [ "Degraded features under CWIST_TLS=mbedtls", "d9/dda/md_docs_2performance_2tls-backends.html#autotoc_md1294", null ],
      [ "Embedded bundle", "d9/dda/md_docs_2performance_2tls-backends.html#autotoc_md1295", null ]
    ] ],
    [ "Opt-in wrk raw/corrected latency histograms", "d1/dfd/md_docs_2performance_2wrk-dual-histogram.html", [
      [ "Build in a disposable wrk checkout", "d1/dfd/md_docs_2performance_2wrk-dual-histogram.html#autotoc_md1297", null ],
      [ "Output and interpretation", "d1/dfd/md_docs_2performance_2wrk-dual-histogram.html#autotoc_md1298", null ],
      [ "Verification", "d1/dfd/md_docs_2performance_2wrk-dual-histogram.html#autotoc_md1299", null ]
    ] ],
    [ "io_uring posted-work wake-up regression (#25)", "dd/d56/md_docs_2reactor-wakeup-regression.html", [
      [ "Scope and cause", "dd/d56/md_docs_2reactor-wakeup-regression.html#autotoc_md1301", null ],
      [ "Regression test", "dd/d56/md_docs_2reactor-wakeup-regression.html#autotoc_md1302", null ],
      [ "Component measurement (2026-09-12)", "dd/d56/md_docs_2reactor-wakeup-regression.html#autotoc_md1303", null ]
    ] ],
    [ "CWIST Library Reference", "da/dca/md_docs_2REFERENCE.html", [
      [ "Modules", "da/dca/md_docs_2REFERENCE.html#autotoc_md1312", [
        [ "1. SString (Smart String)", "da/dca/md_docs_2REFERENCE.html#autotoc_md1313", null ],
        [ "2. HTTP Server", "da/dca/md_docs_2REFERENCE.html#autotoc_md1314", null ],
        [ "3. HTTPS Support", "da/dca/md_docs_2REFERENCE.html#autotoc_md1315", null ],
        [ "4. Query Parsing", "da/dca/md_docs_2REFERENCE.html#autotoc_md1316", null ],
        [ "5. Database (SQL)", "da/dca/md_docs_2REFERENCE.html#autotoc_md1317", null ],
        [ "6. SipHash", "da/dca/md_docs_2REFERENCE.html#autotoc_md1318", null ],
        [ "7. Error Handling", "da/dca/md_docs_2REFERENCE.html#autotoc_md1319", null ],
        [ "8. Big Dumb Reply (BDR)", "da/dca/md_docs_2REFERENCE.html#autotoc_md1320", null ]
      ] ],
      [ "LibTTAK Memory Features", "da/dca/md_docs_2REFERENCE.html#autotoc_md1321", null ],
      [ "Example: Othello Web", "da/dca/md_docs_2REFERENCE.html#autotoc_md1322", null ],
      [ "Dependencies", "da/dca/md_docs_2REFERENCE.html#autotoc_md1323", null ],
      [ "Build", "da/dca/md_docs_2REFERENCE.html#autotoc_md1324", null ]
    ] ],
    [ "Latin Square References", "df/d22/md_docs_2references_2latin__square__references.html", [
      [ "1. Definitions", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1326", null ],
      [ "2. Constructions used in the code", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1327", [
        [ "2.1 Finite fields (prime powers)", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1328", null ],
        [ "2.2 Odd prime powers p^e, e >= 2", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1329", null ],
        [ "2.3 Composite orders: MacNeish's product", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1330", null ],
        [ "2.4 What the code does not construct", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1331", null ]
      ] ],
      [ "3. Historical table: the Gusuryak order-9 pair", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1332", null ],
      [ "4. Use in CWIST: covering runtime knob pairs in tests", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md1333", null ]
    ] ],
    [ "Mux Algorithm References", "d6/d9f/md_docs_2references_2mux__algorithm__references.html", [
      [ "1. Lo Shu Magic Square (Naak-seo / 洛書)", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md1335", null ],
      [ "2. Orthogonal Latin-Square Permutation", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md1336", null ],
      [ "3. Coefficient Matrix & Linear System Solver", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md1337", null ],
      [ "4. Iterative Magnitude Refinement", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md1338", null ],
      [ "5. Single-Step Linear Extrapolation", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md1339", null ],
      [ "Naming Rationale", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md1340", null ]
    ] ],
    [ "Runtime configuration", "d9/dfa/md_docs_2runtime-config.html", [
      [ "Status", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1342", null ],
      [ "Processes and server mode", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1343", null ],
      [ "Classic thread pool", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1344", null ],
      [ "HTTP/1.1", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1345", null ],
      [ "HTTPS", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1346", null ],
      [ "HTTP/2", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1347", null ],
      [ "HTTP/3", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1348", null ],
      [ "WebSocket", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1349", null ],
      [ "Reactor", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1350", null ],
      [ "Application", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1351", null ],
      [ "Redis", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1352", null ],
      [ "Diagnostics", "d9/dfa/md_docs_2runtime-config.html#autotoc_md1353", null ]
    ] ],
    [ "Soak testing", "db/d05/md_docs_2soak-testing.html", [
      [ "Environment", "db/d05/md_docs_2soak-testing.html#autotoc_md1355", null ],
      [ "Bench server and workload mix", "db/d05/md_docs_2soak-testing.html#autotoc_md1356", null ],
      [ "Measurement points", "db/d05/md_docs_2soak-testing.html#autotoc_md1357", null ],
      [ "PASS/FAIL criteria", "db/d05/md_docs_2soak-testing.html#autotoc_md1358", null ],
      [ "Interpreting a failure", "db/d05/md_docs_2soak-testing.html#autotoc_md1359", null ]
    ] ],
    [ "CWIST Web Development Tutorial (A to Z)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html", [
      [ "Table of Contents", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1361", null ],
      [ "1. Hello World: Starting Your First Server", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1362", null ],
      [ "2. Routing and Handlers (Mux Router)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1363", null ],
      [ "3. JSON Parsing and Zod Schema Validation", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1364", null ],
      [ "4. Middleware (CORS, Logging)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1365", null ],
      [ "5. Databases and Migrations (SQLite)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1366", null ],
      [ "6. Authentication (JWT and DB Encryption)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1367", null ],
      [ "7. PQC TLS (Post-Quantum Hybrid Key Exchange)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1368", [
        [ "Security Policy Summary", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1369", null ]
      ] ],
      [ "8. WebSocket Integration (Real-Time Bidirectional Communication)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1370", null ],
      [ "9. Template Engine and Static File Serving", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1371", null ],
      [ "10. Dynamic CSS Composer (WASM and SSR)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1372", [
        [ "Approach A: 100% Server-Side Rendering (SSR)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1373", null ],
        [ "Approach B: Client-Side Composition with React + WebAssembly (WASM)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1374", null ],
        [ "Wrapping Up", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md1375", null ]
      ] ]
    ] ],
    [ "CWIST 웹 개발 튜토리얼 (A to Z)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html", [
      [ "목차", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1377", null ],
      [ "1. Hello World: 첫 서버 띄우기", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1378", null ],
      [ "2. 라우팅과 핸들러 (Mux Router)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1379", null ],
      [ "3. JSON 파싱과 Zod 스키마 검증", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1380", null ],
      [ "4. 미들웨어 (CORS, 로깅)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1381", null ],
      [ "5. 데이터베이스와 마이그레이션 (SQLite)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1382", null ],
      [ "6. 인증 (JWT와 DB 암호화)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1383", null ],
      [ "7. PQC TLS (양자 내성 하이브리드 키 교환)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1384", [
        [ "보안 정책 요약", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1385", null ]
      ] ],
      [ "8. WebSocket 연동 (실시간 양방향 통신)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1386", null ],
      [ "9. 템플릿 엔진과 정적 파일 제공", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1387", null ],
      [ "10. 동적 CSS Composer (WASM과 SSR)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1388", [
        [ "방법 A: 100% 서버 사이드 렌더링 (SSR)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1389", null ],
        [ "방법 B: React + WebAssembly (WASM)로 클라이언트 사이드 합성", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1390", null ],
        [ "마치며", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1391", null ]
      ] ]
    ] ],
    [ "Build a CRUD blog with CWIST", "d4/db0/md_docs_2tutorials_2blog-crud.html", [
      [ "1. Create the application", "d4/db0/md_docs_2tutorials_2blog-crud.html#autotoc_md1393", null ],
      [ "2. Define the routes", "d4/db0/md_docs_2tutorials_2blog-crud.html#autotoc_md1394", null ],
      [ "3. Validate JSON and return HTTP semantics", "d4/db0/md_docs_2tutorials_2blog-crud.html#autotoc_md1395", null ],
      [ "4. Test the API", "d4/db0/md_docs_2tutorials_2blog-crud.html#autotoc_md1396", null ]
    ] ],
    [ "Integrate NATS with CWIST", "da/d48/md_docs_2tutorials_2nats-integration.html", [
      [ "1. Separate request and worker responsibilities", "da/d48/md_docs_2tutorials_2nats-integration.html#autotoc_md1398", null ],
      [ "2. Publish from a route", "da/d48/md_docs_2tutorials_2nats-integration.html#autotoc_md1399", null ],
      [ "3. Reliability checklist", "da/d48/md_docs_2tutorials_2nats-integration.html#autotoc_md1400", null ]
    ] ],
    [ "Document an API with OpenAPI and Swagger UI", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html", [
      [ "1. Annotate the routes", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html#autotoc_md1402", [
        [ "Annotation tags", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html#autotoc_md1403", null ]
      ] ],
      [ "2. Generate openapi.json", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html#autotoc_md1404", null ],
      [ "3. Serve the UI", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html#autotoc_md1405", null ]
    ] ],
    [ "Build a WebTransport server with CWIST", "d2/dcb/md_docs_2tutorials_2webtransport-server.html", [
      [ "Build", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1407", null ],
      [ "1. Configure HTTP/3 and a session handler", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1408", null ],
      [ "2. Design the session protocol", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1409", [
        [ "Raw datagrams next to WebTransport", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1410", null ]
      ] ],
      [ "3. Operate safely", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1411", null ]
    ] ],
    [ "Release Codename Sequencing Specification", "d0/db4/md_docs_2versioning.html", [
      [ "1. Principles", "d0/db4/md_docs_2versioning.html#autotoc_md1413", null ],
      [ "2. Two-letter sequence (default)", "d0/db4/md_docs_2versioning.html#autotoc_md1414", null ],
      [ "3. Three-letter extension", "d0/db4/md_docs_2versioning.html#autotoc_md1415", null ],
      [ "4. Notation", "d0/db4/md_docs_2versioning.html#autotoc_md1416", null ],
      [ "5. API stability gate (from the v4 LTS)", "d0/db4/md_docs_2versioning.html#autotoc_md1417", null ],
      [ "6. First ascent of a major version", "d0/db4/md_docs_2versioning.html#autotoc_md1418", null ]
    ] ],
    [ "Web Server Benchmark Methodology", "d6/d42/md_docs_2webserver-benchmark.html", [
      [ "Load profile", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1420", [
        [ "Interpreting the context-switch column", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1421", null ],
        [ "Tuned low-latency run", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1422", null ]
      ] ],
      [ "CWIST", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1423", null ],
      [ "Actix", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1424", null ],
      [ "Axum", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1425", null ],
      [ "Gin (Go)", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1426", null ],
      [ "Spring Boot (JVM fairness configuration)", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1427", null ],
      [ "Recorded metadata", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1428", null ],
      [ "Latency distribution chart", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1429", null ],
      [ "Known limitations", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1430", null ]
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
"d0/d77/sys_2app_2app_8h.html#abc44353c9e6025295dbf4f51936b246b",
"d1/d34/sstring_8h.html#a03c9abb424e867cd0433ad37f6bab154a163552c9f86472fa7524dc8c46c4d34b",
"d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md483",
"d2/db0/http2_8c.html#a581214700eccde9517ea6661e9d5fdf0",
"d2/dfe/alloc_8h.html#acf0a2673b8792bf9a1b3267c17ca0385",
"d3/d95/config_8c.html#af4552dc20003534467f967eff6529c05",
"d4/d50/routes__internal_8h_source.html",
"d4/dca/cwist__redis_8c.html",
"d5/d63/sys_2session_2session__manager_8h.html#ace62b9475e52a9b0ffd9a43c68b5613d",
"d6/d06/template_8c.html#a31afc414cf217dbfbb0278dda4c379b1a194550530af839a150095b018dd02c95",
"d6/d9b/orm_8h.html#afc4f1bb4cfaca73817351fd9b85e82e2",
"d7/d3b/md_docs_2ko_2api_2grpc.html#autotoc_md696",
"d7/de9/http2__flow__control_8h.html#a947d19fa7e2aca3e99de73b0f95e7df6",
"d8/dbc/md_docs_2api_2http3-client.html#autotoc_md221",
"d9/dab/net_2http_2http_8h.html#a3377a3dcb14626b4161179a67b33319e",
"d9/dba/grpc_8c.html#aa68fea4d36d92057acc3aa012faf3875",
"da/d65/structcwist__grpc__client__options.html#ae02fcdf9f37ba1fce035d2e7699a8512",
"da/dca/md_docs_2REFERENCE.html#autotoc_md1322",
"db/d42/md_docs_2api_2jobs-and-io.html#autotoc_md246",
"db/dd3/json__heal_8h.html",
"dc/d91/structcwist__mux__route.html#a3add9ff9767ecfe98261338f0b1d2e36",
"dd/d22/structcwist__http__response.html#a128a2953a2f58e9d2dd9901a4d899e92",
"dd/d43/http_8c.html#aebc61ae2aa3ddd445bdae4ad7dca3a15",
"dd/dd4/md_docs_2ko_2durable-queue-gate.html#autotoc_md1062",
"de/d67/session_8c.html#ad1675f04454ddeb6f84896c7efbb2653",
"df/d34/metrics_8h.html#a4b994f8e8094a926156bcc218559ffe5a1892fad67896641bb6203cf2f3b34a2d",
"df/d7f/app_8c.html#a369266c24eacffb87046522897a570d5",
"df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md1391",
"globals_w.html"
];

var SYNCONMSG = 'click to disable panel synchronisation';
var SYNCOFFMSG = 'click to enable panel synchronisation';