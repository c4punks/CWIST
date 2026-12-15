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
        [ "cwist_app_dispatch_memory", "de/d19/md_docs_2api_2app.html#autotoc_md62", null ],
        [ "cwist_app_ws", "de/d19/md_docs_2api_2app.html#autotoc_md63", null ],
        [ "cwist_app_ws_allow_origins", "de/d19/md_docs_2api_2app.html#autotoc_md64", null ],
        [ "cwist_app_ws_set_deflate", "de/d19/md_docs_2api_2app.html#autotoc_md65", null ],
        [ "cwist_endpoint_opt_t", "de/d19/md_docs_2api_2app.html#autotoc_md66", null ]
      ] ],
      [ "Static Assets", "de/d19/md_docs_2api_2app.html#autotoc_md67", [
        [ "cwist_app_static", "de/d19/md_docs_2api_2app.html#autotoc_md68", null ]
      ] ],
      [ "Error Handling", "de/d19/md_docs_2api_2app.html#autotoc_md69", [
        [ "cwist_app_set_error_handler", "de/d19/md_docs_2api_2app.html#autotoc_md70", null ],
        [ "Unused Variables", "de/d19/md_docs_2api_2app.html#autotoc_md71", null ]
      ] ],
      [ "Concurrency & Thread-Safety", "de/d19/md_docs_2api_2app.html#autotoc_md72", null ],
      [ "Memory Ownership Rules", "de/d19/md_docs_2api_2app.html#autotoc_md73", [
        [ "cwist_app_listen", "de/d19/md_docs_2api_2app.html#autotoc_md74", null ]
      ] ],
      [ "In-Memory Test Client", "de/d19/md_docs_2api_2app.html#autotoc_md75", [
        [ "cwist_test_client_create / cwist_test_client_destroy", "de/d19/md_docs_2api_2app.html#autotoc_md76", null ],
        [ "Request helpers", "de/d19/md_docs_2api_2app.html#autotoc_md77", null ],
        [ "Cookie jar", "de/d19/md_docs_2api_2app.html#autotoc_md78", null ],
        [ "Test assertion macros", "de/d19/md_docs_2api_2app.html#autotoc_md79", null ]
      ] ]
    ] ],
    [ "Cookie API", "dc/d80/md_docs_2api_2cookie.html", [
      [ "Reading cookies", "dc/d80/md_docs_2api_2cookie.html#autotoc_md81", [
        [ "cwist_cookie_parse", "dc/d80/md_docs_2api_2cookie.html#autotoc_md82", null ],
        [ "cwist_cookie_get", "dc/d80/md_docs_2api_2cookie.html#autotoc_md83", null ]
      ] ],
      [ "Writing cookies", "dc/d80/md_docs_2api_2cookie.html#autotoc_md84", [
        [ "cwist_cookie_options", "dc/d80/md_docs_2api_2cookie.html#autotoc_md85", null ],
        [ "cwist_cookie_set", "dc/d80/md_docs_2api_2cookie.html#autotoc_md86", null ],
        [ "cwist_cookie_delete", "dc/d80/md_docs_2api_2cookie.html#autotoc_md87", null ],
        [ "cwist_cookie_delete_ex", "dc/d80/md_docs_2api_2cookie.html#autotoc_md88", null ]
      ] ],
      [ "Encoding", "dc/d80/md_docs_2api_2cookie.html#autotoc_md89", [
        [ "cwist_cookie_encode", "dc/d80/md_docs_2api_2cookie.html#autotoc_md90", null ],
        [ "cwist_cookie_decode", "dc/d80/md_docs_2api_2cookie.html#autotoc_md91", null ]
      ] ],
      [ "Example", "dc/d80/md_docs_2api_2cookie.html#autotoc_md92", null ]
    ] ],
    [ "HTML Components, Scoped CSS, Fragments and Assets", "d8/d83/md_docs_2api_2html.html", [
      [ "Components", "d8/d83/md_docs_2api_2html.html#autotoc_md94", [
        [ "cwist_html_component_create / cwist_html_component_destroy", "d8/d83/md_docs_2api_2html.html#autotoc_md95", null ],
        [ "cwist_html_component_instantiate", "d8/d83/md_docs_2api_2html.html#autotoc_md96", null ]
      ] ],
      [ "Scoped CSS", "d8/d83/md_docs_2api_2html.html#autotoc_md97", [
        [ "cwist_css_scope_init / cwist_css_scope_destroy", "d8/d83/md_docs_2api_2html.html#autotoc_md98", null ],
        [ "cwist_css_scope_class", "d8/d83/md_docs_2api_2html.html#autotoc_md99", null ],
        [ "cwist_css_scope_add_rule", "d8/d83/md_docs_2api_2html.html#autotoc_md100", null ],
        [ "cwist_css_scope_generate_stylesheet", "d8/d83/md_docs_2api_2html.html#autotoc_md101", null ]
      ] ],
      [ "HTML over the wire", "d8/d83/md_docs_2api_2html.html#autotoc_md102", [
        [ "cwist_http_request_wants_fragment / cwist_http_request_fragment_target", "d8/d83/md_docs_2api_2html.html#autotoc_md103", null ],
        [ "cwist_http_response_set_view", "d8/d83/md_docs_2api_2html.html#autotoc_md104", null ],
        [ "cwist_http_response_set_html", "d8/d83/md_docs_2api_2html.html#autotoc_md105", null ],
        [ "cwist_http_response_add_oob", "d8/d83/md_docs_2api_2html.html#autotoc_md106", null ],
        [ "cwist_http_response_html_redirect", "d8/d83/md_docs_2api_2html.html#autotoc_md107", null ],
        [ "Handler example", "d8/d83/md_docs_2api_2html.html#autotoc_md108", null ]
      ] ],
      [ "Asset pipeline", "d8/d83/md_docs_2api_2html.html#autotoc_md109", [
        [ "cwist_css_minify / cwist_css_bundle", "d8/d83/md_docs_2api_2html.html#autotoc_md110", null ],
        [ "cwist_app_asset_add / cwist_app_asset_add_file / cwist_app_asset_url", "d8/d83/md_docs_2api_2html.html#autotoc_md111", null ],
        [ "Putting it together", "d8/d83/md_docs_2api_2html.html#autotoc_md112", null ]
      ] ],
      [ "Rendering the same views in WASM", "d8/d83/md_docs_2api_2html.html#autotoc_md113", null ],
      [ "Example", "d8/d83/md_docs_2api_2html.html#autotoc_md114", null ]
    ] ],
    [ "HTTP Core API", "d2/d9e/md_docs_2api_2http.html", [
      [ "Constants", "d2/d9e/md_docs_2api_2http.html#autotoc_md116", [
        [ "cwist_http_request_create", "d2/d9e/md_docs_2api_2http.html#autotoc_md117", null ],
        [ "cwist_http_parse_request", "d2/d9e/md_docs_2api_2http.html#autotoc_md118", null ],
        [ "cwist_http_receive_request", "d2/d9e/md_docs_2api_2http.html#autotoc_md119", null ],
        [ "cwist_http_response_create", "d2/d9e/md_docs_2api_2http.html#autotoc_md120", null ],
        [ "cwist_http_response_send_file", "d2/d9e/md_docs_2api_2http.html#autotoc_md121", null ],
        [ "cwist_http_header_add", "d2/d9e/md_docs_2api_2http.html#autotoc_md122", null ],
        [ "cwist_http_response_header_add", "d2/d9e/md_docs_2api_2http.html#autotoc_md123", null ],
        [ "cwist_http_header_get", "d2/d9e/md_docs_2api_2http.html#autotoc_md124", null ]
      ] ],
      [ "Server Core", "d2/d9e/md_docs_2api_2http.html#autotoc_md125", [
        [ "Keep-alive handling", "d2/d9e/md_docs_2api_2http.html#autotoc_md126", null ],
        [ "Regression testing", "d2/d9e/md_docs_2api_2http.html#autotoc_md127", null ],
        [ "cwist_http_server_loop", "d2/d9e/md_docs_2api_2http.html#autotoc_md128", null ],
        [ "cwist_accept_socket", "d2/d9e/md_docs_2api_2http.html#autotoc_md129", null ],
        [ "cwist_http_continuation_shed_count", "d2/d9e/md_docs_2api_2http.html#autotoc_md130", null ]
      ] ],
      [ "Security Headers", "d2/d9e/md_docs_2api_2http.html#autotoc_md131", [
        [ "cwist_http_response_add_security_headers", "d2/d9e/md_docs_2api_2http.html#autotoc_md132", null ],
        [ "cwist_http_response_add_hsts", "d2/d9e/md_docs_2api_2http.html#autotoc_md133", null ]
      ] ]
    ] ],
    [ "HTTPS API", "d4/d45/md_docs_2api_2https.html", null ],
    [ "JSON Builder API", "d8/deb/md_docs_2api_2json.html", [
      [ "Functions", "d8/deb/md_docs_2api_2json.html#autotoc_md142", [
        [ "cwist_json_builder_create", "d8/deb/md_docs_2api_2json.html#autotoc_md143", null ],
        [ "cwist_json_begin_object / cwist_json_end_object", "d8/deb/md_docs_2api_2json.html#autotoc_md144", null ],
        [ "cwist_json_begin_object_key", "d8/deb/md_docs_2api_2json.html#autotoc_md145", null ],
        [ "cwist_json_add_string", "d8/deb/md_docs_2api_2json.html#autotoc_md146", null ],
        [ "cwist_json_add_int", "d8/deb/md_docs_2api_2json.html#autotoc_md147", null ],
        [ "cwist_json_add_bool", "d8/deb/md_docs_2api_2json.html#autotoc_md148", null ],
        [ "cwist_json_add_null", "d8/deb/md_docs_2api_2json.html#autotoc_md149", null ],
        [ "cwist_json_begin_array / cwist_json_end_array", "d8/deb/md_docs_2api_2json.html#autotoc_md150", null ],
        [ "cwist_json_get_raw", "d8/deb/md_docs_2api_2json.html#autotoc_md151", null ],
        [ "cwist_json_builder_destroy", "d8/deb/md_docs_2api_2json.html#autotoc_md152", null ]
      ] ],
      [ "Example", "d8/deb/md_docs_2api_2json.html#autotoc_md153", null ]
    ] ],
    [ "Live message runtime (experimental)", "db/dbb/md_docs_2api_2livemsg.html", [
      [ "Minimal server", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md155", null ],
      [ "Configuration", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md156", null ],
      [ "Message and result ownership", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md157", null ],
      [ "Replies, push, and backpressure", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md158", null ],
      [ "External signaling and embedding", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md159", null ],
      [ "Validation", "db/dbb/md_docs_2api_2livemsg.html#autotoc_md160", null ]
    ] ],
    [ "Middleware API", "da/dbc/md_docs_2api_2middleware.html", [
      [ "Functions", "da/dbc/md_docs_2api_2middleware.html#autotoc_md162", [
        [ "cwist_app_use", "da/dbc/md_docs_2api_2middleware.html#autotoc_md163", null ]
      ] ],
      [ "Built-in Middlewares", "da/dbc/md_docs_2api_2middleware.html#autotoc_md164", [
        [ "Request ID Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md165", null ],
        [ "Access Log Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md166", [
          [ "Async log output", "da/dbc/md_docs_2api_2middleware.html#autotoc_md167", null ]
        ] ],
        [ "Rate Limiter Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md168", null ],
        [ "Redis-backed shared rate limiter", "da/dbc/md_docs_2api_2middleware.html#autotoc_md169", null ],
        [ "CORS Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md170", null ],
        [ "Prometheus Metrics Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md171", null ],
        [ "JWT Auth Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md172", null ],
        [ "Compression Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md173", null ]
      ] ],
      [ "Creating Custom Middleware", "da/dbc/md_docs_2api_2middleware.html#autotoc_md174", null ]
    ] ],
    [ "Query & URI API", "dc/d49/md_docs_2api_2query.html", null ],
    [ "Database API", "d5/d11/md_docs_2api_2sql.html", [
      [ "Schema Migrations", "d5/d11/md_docs_2api_2sql.html#autotoc_md184", [
        [ "cwist_db_open", "d5/d11/md_docs_2api_2sql.html#autotoc_md179", null ],
        [ "cwist_db_open_memory", "d5/d11/md_docs_2api_2sql.html#autotoc_md180", null ],
        [ "cwist_db_serialize", "d5/d11/md_docs_2api_2sql.html#autotoc_md181", null ],
        [ "cwist_db_exec", "d5/d11/md_docs_2api_2sql.html#autotoc_md182", null ],
        [ "cwist_db_query", "d5/d11/md_docs_2api_2sql.html#autotoc_md183", null ],
        [ "Return codes", "d5/d11/md_docs_2api_2sql.html#autotoc_md185", null ],
        [ "cwist_migration_t", "d5/d11/md_docs_2api_2sql.html#autotoc_md186", null ],
        [ "cwist_migrate_up", "d5/d11/md_docs_2api_2sql.html#autotoc_md187", null ],
        [ "cwist_migrate_down", "d5/d11/md_docs_2api_2sql.html#autotoc_md188", null ],
        [ "cwist_migrate_version", "d5/d11/md_docs_2api_2sql.html#autotoc_md189", null ]
      ] ]
    ] ],
    [ "Server-Sent Events API", "d0/d89/md_docs_2api_2sse.html", [
      [ "Types", "d0/d89/md_docs_2api_2sse.html#autotoc_md191", [
        [ "cwist_sse_event_t", "d0/d89/md_docs_2api_2sse.html#autotoc_md192", null ],
        [ "cwist_sse_stream_t", "d0/d89/md_docs_2api_2sse.html#autotoc_md193", null ]
      ] ],
      [ "Response mode", "d0/d89/md_docs_2api_2sse.html#autotoc_md194", [
        [ "cwist_sse_response_init", "d0/d89/md_docs_2api_2sse.html#autotoc_md195", null ],
        [ "cwist_sse_response_event", "d0/d89/md_docs_2api_2sse.html#autotoc_md196", null ],
        [ "cwist_sse_response_write", "d0/d89/md_docs_2api_2sse.html#autotoc_md197", null ],
        [ "cwist_sse_response_comment", "d0/d89/md_docs_2api_2sse.html#autotoc_md198", null ]
      ] ],
      [ "Stream mode", "d0/d89/md_docs_2api_2sse.html#autotoc_md199", [
        [ "cwist_sse_stream_open", "d0/d89/md_docs_2api_2sse.html#autotoc_md200", null ],
        [ "cwist_sse_stream_send", "d0/d89/md_docs_2api_2sse.html#autotoc_md201", null ],
        [ "cwist_sse_stream_write", "d0/d89/md_docs_2api_2sse.html#autotoc_md202", null ],
        [ "cwist_sse_stream_comment", "d0/d89/md_docs_2api_2sse.html#autotoc_md203", null ],
        [ "cwist_sse_stream_close", "d0/d89/md_docs_2api_2sse.html#autotoc_md204", null ]
      ] ],
      [ "Convenience macros", "d0/d89/md_docs_2api_2sse.html#autotoc_md205", null ],
      [ "Example", "d0/d89/md_docs_2api_2sse.html#autotoc_md206", null ]
    ] ],
    [ "SString API", "db/d14/md_docs_2api_2sstring.html", null ],
    [ "WASI targets", "d6/d26/md_docs_2api_2wasi.html", [
      [ "Flavour detection", "d6/d26/md_docs_2api_2wasi.html#autotoc_md217", null ],
      [ "WASI 0.2 socket server", "d6/d26/md_docs_2api_2wasi.html#autotoc_md218", null ],
      [ "WASI preview1 (retired)", "d6/d26/md_docs_2api_2wasi.html#autotoc_md219", [
        [ "What the preview1 build did differently", "d6/d26/md_docs_2api_2wasi.html#autotoc_md220", null ],
        [ "Verification (historical)", "d6/d26/md_docs_2api_2wasi.html#autotoc_md221", null ]
      ] ]
    ] ],
    [ "CWIST on the WASM component model", "d8/d77/md_docs_2api_2wasm-component.html", [
      [ "Why", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md223", null ],
      [ "The boundary", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md224", null ],
      [ "Toolchain status (measured 2026-09-21)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md225", null ],
      [ "Evaluated: preview3-shim (2026-09-23)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md226", null ],
      [ "Landed: native async for streaming/SSE (2026-09-23)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md227", null ],
      [ "Resolved: socket request path under wasip3 (audited 2026-09-22)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md228", null ],
      [ "Stages", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md229", null ],
      [ "Browser runtime gate (WASI 0.2)", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md230", null ],
      [ "Measured while building stage 2", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md231", null ],
      [ "Non-goals", "d8/d77/md_docs_2api_2wasm-component.html#autotoc_md232", null ]
    ] ],
    [ "CWIST on WASM (Legacy Emscripten)", "d5/d0e/md_docs_2api_2wasm.html", [
      [ "Building", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md234", null ],
      [ "What is in the WASM build", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md235", null ],
      [ "Request dispatch from JS", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md236", null ],
      [ "Zero-copy views: cwist/wasm/typedarray.h", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md237", null ],
      [ "Databases under WASM", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md238", null ],
      [ "Bundle size impact of cwist_db", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md239", null ],
      [ "Sessions and cookies", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md240", null ],
      [ "Streaming through the boundary", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md241", null ],
      [ "Runnable example: Service Worker app", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md242", null ],
      [ "Not covered (yet)", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md243", null ],
      [ "Streaming producer (handlers generate the body chunk-by-chunk)", "d5/d0e/md_docs_2api_2wasm.html#autotoc_md244", null ]
    ] ],
    [ "WebSocket API", "db/dc5/md_docs_2api_2websocket.html", [
      [ "Functions", "db/dc5/md_docs_2api_2websocket.html#autotoc_md246", [
        [ "cwist_websocket_upgrade", "db/dc5/md_docs_2api_2websocket.html#autotoc_md247", null ],
        [ "cwist_websocket_upgrade_ex", "db/dc5/md_docs_2api_2websocket.html#autotoc_md248", null ],
        [ "Origin policy", "db/dc5/md_docs_2api_2websocket.html#autotoc_md249", null ],
        [ "cwist_websocket_request", "db/dc5/md_docs_2api_2websocket.html#autotoc_md250", null ],
        [ "cwist_websocket_receive", "db/dc5/md_docs_2api_2websocket.html#autotoc_md251", null ],
        [ "cwist_websocket_send", "db/dc5/md_docs_2api_2websocket.html#autotoc_md252", null ]
      ] ],
      [ "Opcode Types", "db/dc5/md_docs_2api_2websocket.html#autotoc_md253", null ],
      [ "Integration with cwist_app", "db/dc5/md_docs_2api_2websocket.html#autotoc_md254", null ],
      [ "Async (C1M) WebSocket API", "db/dc5/md_docs_2api_2websocket.html#autotoc_md255", [
        [ "cwist_app_ws_async", "db/dc5/md_docs_2api_2websocket.html#autotoc_md256", null ],
        [ "cwist_ws_on_message_t", "db/dc5/md_docs_2api_2websocket.html#autotoc_md257", null ],
        [ "cwist_websocket_async_send", "db/dc5/md_docs_2api_2websocket.html#autotoc_md258", null ],
        [ "cwist_websocket_async_close", "db/dc5/md_docs_2api_2websocket.html#autotoc_md259", null ]
      ] ],
      [ "GraphQL subscriptions (graphql-ws)", "db/dc5/md_docs_2api_2websocket.html#autotoc_md260", null ]
    ] ],
    [ "Deferred HTTP ownership under full GC", "df/dc5/md_docs_2async-gc-ownership.html", [
      [ "Handoff sequence", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md262", null ],
      [ "Ownership inventory", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md263", [
        [ "Borrowed and external state", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md264", null ]
      ] ],
      [ "HTTP/2 queue ownership", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md265", null ],
      [ "Verification and limits", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md266", null ],
      [ "Scheduler and IO queue ownership", "df/dc5/md_docs_2async-gc-ownership.html#autotoc_md267", null ]
    ] ],
    [ "Compile-time build options", "d5/d9e/md_docs_2build-options.html", null ],
    [ "C1M file limits", "db/d4d/md_docs_2c1m-file-limits.html", [
      [ "Cause", "db/d4d/md_docs_2c1m-file-limits.html#autotoc_md270", null ],
      [ "Change", "db/d4d/md_docs_2c1m-file-limits.html#autotoc_md271", null ],
      [ "Tuning", "db/d4d/md_docs_2c1m-file-limits.html#autotoc_md272", null ],
      [ "Checks", "db/d4d/md_docs_2c1m-file-limits.html#autotoc_md273", null ]
    ] ],
    [ "Classic pool burst starvation (#25 follow-up)", "d9/d56/md_docs_2classic-pool-starvation.html", [
      [ "Cause and change", "d9/d56/md_docs_2classic-pool-starvation.html#autotoc_md275", null ],
      [ "Deterministic regression", "d9/d56/md_docs_2classic-pool-starvation.html#autotoc_md276", null ],
      [ "Validation status", "d9/d56/md_docs_2classic-pool-starvation.html#autotoc_md277", null ],
      [ "HTTP measurements and limits", "d9/d56/md_docs_2classic-pool-starvation.html#autotoc_md278", null ]
    ] ],
    [ "RFC conformance audit", "dc/dd8/md_docs_2conformance_2rfc-audit.html", [
      [ "HTTP semantics and HTTP/1.1 (RFC 9110, 9111, 9112)", "dc/dd8/md_docs_2conformance_2rfc-audit.html#autotoc_md280", null ],
      [ "HTTP/2 (RFC 9113) and HPACK (RFC 7541)", "dc/dd8/md_docs_2conformance_2rfc-audit.html#autotoc_md281", null ],
      [ "HTTP/3 (RFC 9114), QPACK (RFC 9204), QUIC (RFC 9000, 9001, 9368)", "dc/dd8/md_docs_2conformance_2rfc-audit.html#autotoc_md282", null ],
      [ "WebSocket (RFC 6455)", "dc/dd8/md_docs_2conformance_2rfc-audit.html#autotoc_md283", null ]
    ] ],
    [ "Cooperative queuing in the C1M reactor's batch drain (issue #25)", "d1/ddd/md_docs_2cooperative-queuing.html", [
      [ "Background", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md285", null ],
      [ "The gap", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md286", null ],
      [ "The fix", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md287", null ],
      [ "Measured effect", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md288", null ],
      [ "What this does not fix", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md289", null ],
      [ "Tuning", "d1/ddd/md_docs_2cooperative-queuing.html#autotoc_md290", null ]
    ] ],
    [ "ADR-0001: Restore HTTP response caching through an explicit public FIXED contract", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html", [
      [ "Context", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md292", null ],
      [ "Decision", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md293", [
        [ "1. One parsed eligibility boundary", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md294", null ],
        [ "2. Cache representations, not wire responses", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md295", null ],
        [ "3. Isolate ownership, provenance and capacity", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md296", null ],
        [ "4. Make the compatibility change explicit", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md297", null ]
      ] ],
      [ "Alternatives considered", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md298", null ],
      [ "Consequences", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md299", null ],
      [ "Implementation and release gates", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md300", null ],
      [ "Evidence and source anchors", "de/d51/md_docs_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md301", null ]
    ] ],
    [ "ADR-0002: TLS certificate hot reload keeps the session-ticket key (STEK) unchanged", "d1/dd3/md_docs_2decisions_20002-tls-hot-reload-stek.html", [
      [ "Context", "d1/dd3/md_docs_2decisions_20002-tls-hot-reload-stek.html#autotoc_md303", null ],
      [ "Decision", "d1/dd3/md_docs_2decisions_20002-tls-hot-reload-stek.html#autotoc_md304", null ],
      [ "Consequences", "d1/dd3/md_docs_2decisions_20002-tls-hot-reload-stek.html#autotoc_md305", null ]
    ] ],
    [ "Prebuilt release assets", "d1/da3/md_docs_2deployment_2release-assets.html", [
      [ "Release branch policy", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md308", null ],
      [ "Platform coverage in release notes", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md309", null ],
      [ "Using a fat bundle", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md310", null ],
      [ "Using the amalgamation", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md311", null ],
      [ "Re-running", "d1/da3/md_docs_2deployment_2release-assets.html#autotoc_md312", null ]
    ] ],
    [ "Deploy the WASI 0.2 example with Wasmtime", "db/de3/md_docs_2deployment_2wasmtime-appliance.html", [
      [ "Scope and safety", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md314", null ],
      [ "1. Build a known revision", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md315", null ],
      [ "2. Separate the artifact from state", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md316", null ],
      [ "3. Start and verify", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md317", null ],
      [ "4. Restart, back up, and restore", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md318", null ],
      [ "Before adapting this for production", "db/de3/md_docs_2deployment_2wasmtime-appliance.html#autotoc_md319", null ]
    ] ],
    [ "Zero-downtime restart via socket handoff", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html", [
      [ "Requirements", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md321", null ],
      [ "Handoff sequence", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md322", null ],
      [ "systemd integration", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md323", null ],
      [ "UDP and HTTP/3", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md324", null ],
      [ "Verifying a deploy", "d1/d54/md_docs_2deployment_2zero-downtime-restart.html#autotoc_md325", null ]
    ] ],
    [ "Durable queue required gate", "d3/dd5/md_docs_2durable-queue-gate.html", [
      [ "Local runs", "d3/dd5/md_docs_2durable-queue-gate.html#autotoc_md327", null ],
      [ "Isolated integration gate", "d3/dd5/md_docs_2durable-queue-gate.html#autotoc_md328", null ],
      [ "CI", "d3/dd5/md_docs_2durable-queue-gate.html#autotoc_md329", null ]
    ] ],
    [ "Bare-metal STM32 with CWIST", "de/d87/md_docs_2embedded_2stm32.html", [
      [ "Supported targets and validation", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md331", null ],
      [ "Build the firmware inputs", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md332", null ],
      [ "Port hooks and runtime contract", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md333", null ],
      [ "HTTP over raw lwIP", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md334", null ],
      [ "Memory sizing", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md335", [
        [ "Request arenas", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md336", null ],
        [ "Connections and responses", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md337", null ],
        [ "lwIP pools", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md338", null ]
      ] ],
      [ "HTTPS", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md339", null ],
      [ "Limitations", "de/d87/md_docs_2embedded_2stm32.html#autotoc_md340", null ]
    ] ],
    [ "FIXED endpoint caching: current behavior", "d3/ddd/md_docs_2fixed-cache-status.html", [
      [ "What the runtime actually does today", "d3/ddd/md_docs_2fixed-cache-status.html#autotoc_md342", null ],
      [ "Evidence", "d3/ddd/md_docs_2fixed-cache-status.html#autotoc_md343", null ],
      [ "Why the learning block is not simply moved", "d3/ddd/md_docs_2fixed-cache-status.html#autotoc_md344", null ],
      [ "Recommended handling", "d3/ddd/md_docs_2fixed-cache-status.html#autotoc_md345", null ]
    ] ],
    [ "Full GC: Automatic Resource Reclamation in CWIST", "d9/dd1/md_docs_2GC.html", [
      [ "Motivation", "d9/dd1/md_docs_2GC.html#autotoc_md347", null ],
      [ "Design", "d9/dd1/md_docs_2GC.html#autotoc_md348", [
        [ "1. cwist_full_gc(bool) - the global toggle", "d9/dd1/md_docs_2GC.html#autotoc_md349", null ],
        [ "2. Reclamation engine: libttak epoch GC", "d9/dd1/md_docs_2GC.html#autotoc_md350", null ],
        [ "3. Thread/process exit sweeps", "d9/dd1/md_docs_2GC.html#autotoc_md351", null ],
        [ "4. Pseudo-RAII for handle-like locals", "d9/dd1/md_docs_2GC.html#autotoc_md352", null ],
        [ "5. Transparent malloc interception", "d9/dd1/md_docs_2GC.html#autotoc_md353", null ],
        [ "6. cwist_alloc internals", "d9/dd1/md_docs_2GC.html#autotoc_md354", null ],
        [ "7. Explicit flushes and reclamation", "d9/dd1/md_docs_2GC.html#autotoc_md355", null ]
      ] ],
      [ "Semantics summary", "d9/dd1/md_docs_2GC.html#autotoc_md356", null ],
      [ "Non-goals and notes", "d9/dd1/md_docs_2GC.html#autotoc_md357", null ],
      [ "Known performance caveat", "d9/dd1/md_docs_2GC.html#autotoc_md358", null ]
    ] ],
    [ "HTTP/1.1 pipeline fairness and framing", "d2/dc2/md_docs_2http-reactor-fairness.html", [
      [ "Scope", "d2/dc2/md_docs_2http-reactor-fairness.html#autotoc_md360", null ],
      [ "Behavioral regression tests", "d2/dc2/md_docs_2http-reactor-fairness.html#autotoc_md361", null ],
      [ "Performance claim boundary", "d2/dc2/md_docs_2http-reactor-fairness.html#autotoc_md362", null ],
      [ "Internal API compatibility", "d2/dc2/md_docs_2http-reactor-fairness.html#autotoc_md363", null ]
    ] ],
    [ "HTTP/3 connection migration", "d8/d64/md_docs_2http3-migration.html", [
      [ "Result for issue #407", "d8/d64/md_docs_2http3-migration.html#autotoc_md365", null ],
      [ "Run the test", "d8/d64/md_docs_2http3-migration.html#autotoc_md366", null ],
      [ "Test coverage", "d8/d64/md_docs_2http3-migration.html#autotoc_md367", null ],
      [ "Limits", "d8/d64/md_docs_2http3-migration.html#autotoc_md368", null ]
    ] ],
    [ "CWIST API 레퍼런스", "d3/d38/md_docs_2ko_2api-quickref.html", [
      [ "에러 처리", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md370", [
        [ "make_error", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md371", null ],
        [ "cwist_error_is_ok / cwist_error_is_ok_extern", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md372", null ],
        [ "그 밖에 export한 inline 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md373", null ]
      ] ],
      [ "SString (cwist_sstring)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md374", [
        [ "라이프사이클", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md375", null ],
        [ "핵심 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md376", null ],
        [ "트림", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md377", null ],
        [ "덧붙이기와 복사", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md378", null ],
        [ "비교와 조회", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md379", null ]
      ] ],
      [ "HTTP", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md380", [
        [ "요청 라이프사이클", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md381", null ],
        [ "응답 라이프사이클", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md382", null ],
        [ "헤더 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md383", null ],
        [ "메서드 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md384", null ],
        [ "소켓 헬퍼", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md385", null ]
      ] ],
      [ "세션 매니저", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md386", [
        [ "아레나", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md387", null ],
        [ "공유 세션 (침습형 참조 카운트)", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md388", null ],
        [ "매니저", "d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md389", null ]
      ] ]
    ] ],
    [ "CWIST API 문서", "dc/d79/md_docs_2ko_2API.html", [
      [ "모듈", "dc/d79/md_docs_2ko_2API.html#autotoc_md391", null ],
      [ "함께 보기", "dc/d79/md_docs_2ko_2API.html#autotoc_md392", null ]
    ] ],
    [ "프레임워크와 앱 API", "da/dc3/md_docs_2ko_2api_2app.html", [
      [ "라우팅", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md399", [
        [ "cwist_app_create", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md394", null ],
        [ "cwist_app_use_https", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md395", null ],
        [ "cwist_app_use_https2 / cwist_use_https2", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md396", null ],
        [ "cwist_app_use_pqc_layer", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md397", null ],
        [ "cwist_app_use_db", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md398", null ],
        [ "cwist_app_get / cwist_app_post", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md400", null ],
        [ "cwist_app_get_ex / _post_ex / _put_ex / _delete_ex / _patch_ex", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md401", null ],
        [ "cwist_app_dispatch_memory", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md402", null ],
        [ "cwist_app_ws", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md403", null ],
        [ "cwist_app_ws_allow_origins", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md404", null ],
        [ "cwist_app_ws_set_deflate", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md405", null ],
        [ "cwist_endpoint_opt_t", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md406", null ]
      ] ],
      [ "정적 에셋", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md407", [
        [ "cwist_app_static", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md408", null ]
      ] ],
      [ "에러 처리", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md409", [
        [ "cwist_app_set_error_handler", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md410", null ],
        [ "사용하지 않는 변수", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md411", null ]
      ] ],
      [ "동시성과 스레드 안전성", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md412", null ],
      [ "메모리 소유권 규칙", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md413", [
        [ "cwist_app_listen", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md414", null ]
      ] ],
      [ "인메모리 테스트 클라이언트", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md415", [
        [ "cwist_test_client_create / cwist_test_client_destroy", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md416", null ],
        [ "요청 헬퍼", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md417", null ],
        [ "쿠키 저장소", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md418", null ],
        [ "테스트 단언 매크로", "da/dc3/md_docs_2ko_2api_2app.html#autotoc_md419", null ]
      ] ]
    ] ],
    [ "쿠키 API", "db/d04/md_docs_2ko_2api_2cookie.html", [
      [ "쿠키 읽기", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md421", [
        [ "cwist_cookie_parse", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md422", null ],
        [ "cwist_cookie_get", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md423", null ]
      ] ],
      [ "쿠키 쓰기", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md424", [
        [ "cwist_cookie_options", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md425", null ],
        [ "cwist_cookie_set", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md426", null ],
        [ "cwist_cookie_delete", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md427", null ],
        [ "cwist_cookie_delete_ex", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md428", null ]
      ] ],
      [ "인코딩", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md429", [
        [ "cwist_cookie_encode", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md430", null ],
        [ "cwist_cookie_decode", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md431", null ]
      ] ],
      [ "예제", "db/d04/md_docs_2ko_2api_2cookie.html#autotoc_md432", null ]
    ] ],
    [ "HTML 컴포넌트, 스코프 CSS, 프래그먼트, 에셋", "d1/df9/md_docs_2ko_2api_2html.html", [
      [ "컴포넌트", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md434", [
        [ "cwist_html_component_create / cwist_html_component_destroy", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md435", null ],
        [ "cwist_html_component_instantiate", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md436", null ]
      ] ],
      [ "스코프 CSS", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md437", [
        [ "cwist_css_scope_init / cwist_css_scope_destroy", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md438", null ],
        [ "cwist_css_scope_class", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md439", null ],
        [ "cwist_css_scope_add_rule", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md440", null ],
        [ "cwist_css_scope_generate_stylesheet", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md441", null ]
      ] ],
      [ "HTML over the wire", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md442", [
        [ "cwist_http_request_wants_fragment / cwist_http_request_fragment_target", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md443", null ],
        [ "cwist_http_response_set_view", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md444", null ],
        [ "cwist_http_response_set_html", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md445", null ],
        [ "cwist_http_response_add_oob", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md446", null ],
        [ "cwist_http_response_html_redirect", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md447", null ],
        [ "핸들러 예제", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md448", null ]
      ] ],
      [ "에셋 파이프라인", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md449", [
        [ "cwist_css_minify / cwist_css_bundle", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md450", null ],
        [ "cwist_app_asset_add / cwist_app_asset_add_file / cwist_app_asset_url", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md451", null ],
        [ "한데 묶기", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md452", null ]
      ] ],
      [ "WASM에서 같은 뷰 렌더링하기", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md453", null ],
      [ "예제", "d1/df9/md_docs_2ko_2api_2html.html#autotoc_md454", null ]
    ] ],
    [ "HTTP 코어 API", "db/ddd/md_docs_2ko_2api_2http.html", [
      [ "상수", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md456", [
        [ "cwist_http_request_create", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md457", null ],
        [ "cwist_http_parse_request", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md458", null ],
        [ "cwist_http_receive_request", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md459", null ],
        [ "cwist_http_response_create", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md460", null ],
        [ "cwist_http_response_send_file", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md461", null ],
        [ "cwist_http_header_add", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md462", null ],
        [ "cwist_http_response_header_add", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md463", null ],
        [ "cwist_http_header_get", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md464", null ]
      ] ],
      [ "서버 코어", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md465", [
        [ "Keep-alive 처리", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md466", null ],
        [ "회귀 테스트", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md467", null ],
        [ "cwist_http_server_loop", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md468", null ],
        [ "cwist_accept_socket", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md469", null ],
        [ "cwist_http_continuation_shed_count", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md470", null ]
      ] ],
      [ "보안 헤더", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md471", [
        [ "cwist_http_response_add_security_headers", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md472", null ],
        [ "cwist_http_response_add_hsts", "db/ddd/md_docs_2ko_2api_2http.html#autotoc_md473", null ]
      ] ]
    ] ],
    [ "HTTPS API", "d2/d2f/md_docs_2ko_2api_2https.html", null ],
    [ "JSON 빌더 API", "d8/d3f/md_docs_2ko_2api_2json.html", [
      [ "함수", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md482", [
        [ "cwist_json_builder_create", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md483", null ],
        [ "cwist_json_begin_object / cwist_json_end_object", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md484", null ],
        [ "cwist_json_begin_object_key", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md485", null ],
        [ "cwist_json_add_string", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md486", null ],
        [ "cwist_json_add_int", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md487", null ],
        [ "cwist_json_add_bool", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md488", null ],
        [ "cwist_json_add_null", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md489", null ],
        [ "cwist_json_begin_array / cwist_json_end_array", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md490", null ],
        [ "cwist_json_get_raw", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md491", null ],
        [ "cwist_json_builder_destroy", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md492", null ]
      ] ],
      [ "예제", "d8/d3f/md_docs_2ko_2api_2json.html#autotoc_md493", null ]
    ] ],
    [ "라이브 메시지 런타임(실험적)", "d2/daa/md_docs_2ko_2api_2livemsg.html", [
      [ "최소 서버", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md495", null ],
      [ "설정", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md496", null ],
      [ "메시지와 결과의 소유권", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md497", null ],
      [ "응답, 푸시, 백프레셔", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md498", null ],
      [ "외부 시그널링과 임베딩", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md499", null ],
      [ "검증", "d2/daa/md_docs_2ko_2api_2livemsg.html#autotoc_md500", null ]
    ] ],
    [ "미들웨어 API", "d5/d3e/md_docs_2ko_2api_2middleware.html", [
      [ "함수", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md502", [
        [ "cwist_app_use", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md503", null ]
      ] ],
      [ "내장 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md504", [
        [ "Request ID 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md505", null ],
        [ "액세스 로그 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md506", [
          [ "비동기 로그 출력", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md507", null ]
        ] ],
        [ "속도 제한 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md508", null ],
        [ "Redis 기반 공유 속도 제한", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md509", null ],
        [ "CORS 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md510", null ],
        [ "Prometheus 메트릭 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md511", null ],
        [ "JWT 인증 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md512", null ],
        [ "압축 미들웨어", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md513", null ]
      ] ],
      [ "커스텀 미들웨어 만들기", "d5/d3e/md_docs_2ko_2api_2middleware.html#autotoc_md514", null ]
    ] ],
    [ "쿼리와 URI API", "dd/da8/md_docs_2ko_2api_2query.html", null ],
    [ "데이터베이스 API", "d5/d75/md_docs_2ko_2api_2sql.html", [
      [ "스키마 마이그레이션", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md524", [
        [ "cwist_db_open", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md519", null ],
        [ "cwist_db_open_memory", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md520", null ],
        [ "cwist_db_serialize", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md521", null ],
        [ "cwist_db_exec", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md522", null ],
        [ "cwist_db_query", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md523", null ],
        [ "반환 코드", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md525", null ],
        [ "cwist_migration_t", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md526", null ],
        [ "cwist_migrate_up", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md527", null ],
        [ "cwist_migrate_down", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md528", null ],
        [ "cwist_migrate_version", "d5/d75/md_docs_2ko_2api_2sql.html#autotoc_md529", null ]
      ] ]
    ] ],
    [ "Server-Sent Events API", "d3/df7/md_docs_2ko_2api_2sse.html", [
      [ "타입", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md531", [
        [ "cwist_sse_event_t", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md532", null ],
        [ "cwist_sse_stream_t", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md533", null ]
      ] ],
      [ "응답 모드", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md534", [
        [ "cwist_sse_response_init", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md535", null ],
        [ "cwist_sse_response_event", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md536", null ],
        [ "cwist_sse_response_write", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md537", null ],
        [ "cwist_sse_response_comment", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md538", null ]
      ] ],
      [ "스트림 모드", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md539", [
        [ "cwist_sse_stream_open", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md540", null ],
        [ "cwist_sse_stream_send", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md541", null ],
        [ "cwist_sse_stream_write", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md542", null ],
        [ "cwist_sse_stream_comment", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md543", null ],
        [ "cwist_sse_stream_close", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md544", null ]
      ] ],
      [ "편의 매크로", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md545", null ],
      [ "예제", "d3/df7/md_docs_2ko_2api_2sse.html#autotoc_md546", null ]
    ] ],
    [ "SString API", "d6/d66/md_docs_2ko_2api_2sstring.html", null ],
    [ "WASI 타깃", "d0/d3c/md_docs_2ko_2api_2wasi.html", [
      [ "종류 감지", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md557", null ],
      [ "WASI 0.2 소켓 서버", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md558", null ],
      [ "WASI preview1 (지원 종료)", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md559", [
        [ "preview1 빌드에서 달랐던 점", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md560", null ],
        [ "검증 (과거 기록)", "d0/d3c/md_docs_2ko_2api_2wasi.html#autotoc_md561", null ]
      ] ]
    ] ],
    [ "WASM 컴포넌트 모델에서 동작하는 CWIST", "dd/d41/md_docs_2ko_2api_2wasm-component.html", [
      [ "배경", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md563", null ],
      [ "경계", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md564", null ],
      [ "툴체인 현황 (2026-09-21 측정)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md565", null ],
      [ "평가 완료: preview3-shim (2026-09-23)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md566", null ],
      [ "반영 완료: 스트리밍과 SSE용 네이티브 async (2026-09-23)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md567", null ],
      [ "해결됨: wasip3의 소켓 요청 경로 (2026-09-22 조사)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md568", null ],
      [ "단계", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md569", null ],
      [ "브라우저 런타임 게이트 (WASI 0.2)", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md570", null ],
      [ "2단계를 구현하며 확인한 사실", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md571", null ],
      [ "비목표", "dd/d41/md_docs_2ko_2api_2wasm-component.html#autotoc_md572", null ]
    ] ],
    [ "WASM에서 동작하는 CWIST (레거시 Emscripten)", "d2/d56/md_docs_2ko_2api_2wasm.html", [
      [ "빌드", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md574", null ],
      [ "WASM 빌드에 들어가는 것", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md575", null ],
      [ "JS에서 요청 디스패치하기", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md576", null ],
      [ "제로 카피 뷰: cwist/wasm/typedarray.h", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md577", null ],
      [ "WASM에서의 데이터베이스", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md578", null ],
      [ "cwist_db가 번들 크기에 미치는 영향", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md579", null ],
      [ "세션과 쿠키", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md580", null ],
      [ "경계를 넘나드는 스트리밍", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md581", null ],
      [ "실행 가능한 예제: Service Worker 앱", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md582", null ],
      [ "아직 다루지 않는 것", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md583", null ],
      [ "스트리밍 프로듀서 (핸들러가 본문을 청크 단위로 생성)", "d2/d56/md_docs_2ko_2api_2wasm.html#autotoc_md584", null ]
    ] ],
    [ "WebSocket API", "d7/dec/md_docs_2ko_2api_2websocket.html", [
      [ "함수", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md586", [
        [ "cwist_websocket_upgrade", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md587", null ],
        [ "cwist_websocket_upgrade_ex", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md588", null ],
        [ "Origin 정책", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md589", null ],
        [ "cwist_websocket_request", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md590", null ],
        [ "cwist_websocket_receive", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md591", null ],
        [ "cwist_websocket_send", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md592", null ]
      ] ],
      [ "Opcode 종류", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md593", null ],
      [ "cwist_app과의 연동", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md594", null ],
      [ "비동기 (C1M) WebSocket API", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md595", [
        [ "cwist_app_ws_async", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md596", null ],
        [ "cwist_ws_on_message_t", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md597", null ],
        [ "cwist_websocket_async_send", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md598", null ],
        [ "cwist_websocket_async_close", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md599", null ]
      ] ],
      [ "GraphQL 구독 (graphql-ws)", "d7/dec/md_docs_2ko_2api_2websocket.html#autotoc_md600", null ]
    ] ],
    [ "full GC에서 deferred HTTP의 소유권", "d3/dcc/md_docs_2ko_2async-gc-ownership.html", [
      [ "핸드오프 순서", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md602", null ],
      [ "소유권 목록", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md603", [
        [ "빌린 상태와 외부 상태", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md604", null ]
      ] ],
      [ "HTTP/2 큐 소유권", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md605", null ],
      [ "검증과 한계", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md606", null ],
      [ "스케줄러와 IO 큐 소유권", "d3/dcc/md_docs_2ko_2async-gc-ownership.html#autotoc_md607", null ]
    ] ],
    [ "컴파일 타임 빌드 옵션", "dc/d17/md_docs_2ko_2build-options.html", null ],
    [ "C1M 파일 한도", "db/dc4/md_docs_2ko_2c1m-file-limits.html", [
      [ "원인", "db/dc4/md_docs_2ko_2c1m-file-limits.html#autotoc_md610", null ],
      [ "변경", "db/dc4/md_docs_2ko_2c1m-file-limits.html#autotoc_md611", null ],
      [ "튜닝", "db/dc4/md_docs_2ko_2c1m-file-limits.html#autotoc_md612", null ],
      [ "검사", "db/dc4/md_docs_2ko_2c1m-file-limits.html#autotoc_md613", null ]
    ] ],
    [ "Classic 풀의 버스트 기아 상태 (#25 후속)", "da/d07/md_docs_2ko_2classic-pool-starvation.html", [
      [ "원인과 변경", "da/d07/md_docs_2ko_2classic-pool-starvation.html#autotoc_md615", null ],
      [ "결정적 회귀 테스트", "da/d07/md_docs_2ko_2classic-pool-starvation.html#autotoc_md616", null ],
      [ "검증 상태", "da/d07/md_docs_2ko_2classic-pool-starvation.html#autotoc_md617", null ],
      [ "HTTP 측정과 한계", "da/d07/md_docs_2ko_2classic-pool-starvation.html#autotoc_md618", null ]
    ] ],
    [ "RFC 적합성 감사", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html", [
      [ "HTTP 시맨틱과 HTTP/1.1 (RFC 9110, 9111, 9112)", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html#autotoc_md620", null ],
      [ "HTTP/2 (RFC 9113)와 HPACK (RFC 7541)", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html#autotoc_md621", null ],
      [ "HTTP/3 (RFC 9114), QPACK (RFC 9204), QUIC (RFC 9000, 9001, 9368)", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html#autotoc_md622", null ],
      [ "WebSocket (RFC 6455)", "d4/de8/md_docs_2ko_2conformance_2rfc-audit.html#autotoc_md623", null ]
    ] ],
    [ "C1M 리액터 배치 드레인의 협력적 큐잉 (이슈 #25)", "da/d90/md_docs_2ko_2cooperative-queuing.html", [
      [ "배경", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md625", null ],
      [ "빈틈", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md626", null ],
      [ "수정", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md627", null ],
      [ "측정한 효과", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md628", null ],
      [ "이 수정으로 해결되지 않는 것", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md629", null ],
      [ "튜닝", "da/d90/md_docs_2ko_2cooperative-queuing.html#autotoc_md630", null ]
    ] ],
    [ "ADR-0001: 명시적인 공개 FIXED 계약으로 HTTP 응답 캐싱 복원하기", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html", [
      [ "배경", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md632", null ],
      [ "결정", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md633", [
        [ "1. 파싱을 거친 단일 자격 경계", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md634", null ],
        [ "2. 와이어 응답이 아니라 표현을 캐시하기", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md635", null ],
        [ "3. 소유권, 출처, 용량 격리하기", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md636", null ],
        [ "4. 호환성 변경을 명시하기", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md637", null ]
      ] ],
      [ "검토한 대안", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md638", null ],
      [ "결과", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md639", null ],
      [ "구현과 릴리스 게이트", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md640", null ],
      [ "근거와 소스 위치", "d6/dda/md_docs_2ko_2decisions_20001-safe-public-fixed-response-cache.html#autotoc_md641", null ]
    ] ],
    [ "ADR-0002: TLS 인증서 핫 리로드는 세션 티켓 키(STEK)를 바꾸지 않는다", "d1/d8f/md_docs_2ko_2decisions_20002-tls-hot-reload-stek.html", [
      [ "배경", "d1/d8f/md_docs_2ko_2decisions_20002-tls-hot-reload-stek.html#autotoc_md643", null ],
      [ "결정", "d1/d8f/md_docs_2ko_2decisions_20002-tls-hot-reload-stek.html#autotoc_md644", null ],
      [ "결과", "d1/d8f/md_docs_2ko_2decisions_20002-tls-hot-reload-stek.html#autotoc_md645", null ]
    ] ],
    [ "사전 빌드 릴리스 에셋", "da/dcd/md_docs_2ko_2deployment_2release-assets.html", [
      [ "릴리스 브랜치 정책", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md648", null ],
      [ "릴리스 노트의 플랫폼 지원 범위", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md649", null ],
      [ "fat 번들 사용하기", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md650", null ],
      [ "amalgamation 사용하기", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md651", null ],
      [ "다시 실행하기", "da/dcd/md_docs_2ko_2deployment_2release-assets.html#autotoc_md652", null ]
    ] ],
    [ "Wasmtime으로 WASI 0.2 예제 배포하기", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html", [
      [ "범위와 안전 수칙", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md654", null ],
      [ "1. 확인된 리비전 빌드하기", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md655", null ],
      [ "2. 아티팩트와 상태 분리하기", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md656", null ],
      [ "3. 시작하고 검증하기", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md657", null ],
      [ "4. 재시작, 백업, 복원", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md658", null ],
      [ "프로덕션용으로 바꾸기 전에", "d1/dc3/md_docs_2ko_2deployment_2wasmtime-appliance.html#autotoc_md659", null ]
    ] ],
    [ "소켓 핸드오프로 무중단 재시작하기", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html", [
      [ "요구 사항", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md661", null ],
      [ "핸드오프 순서", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md662", null ],
      [ "systemd 통합", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md663", null ],
      [ "UDP와 HTTP/3", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md664", null ],
      [ "배포 검증", "d1/d45/md_docs_2ko_2deployment_2zero-downtime-restart.html#autotoc_md665", null ]
    ] ],
    [ "durable 큐 필수 게이트", "dd/dd4/md_docs_2ko_2durable-queue-gate.html", [
      [ "로컬 실행", "dd/dd4/md_docs_2ko_2durable-queue-gate.html#autotoc_md667", null ],
      [ "격리된 통합 게이트", "dd/dd4/md_docs_2ko_2durable-queue-gate.html#autotoc_md668", null ],
      [ "CI", "dd/dd4/md_docs_2ko_2durable-queue-gate.html#autotoc_md669", null ]
    ] ],
    [ "CWIST로 베어메탈 STM32 개발하기", "d4/dc9/md_docs_2ko_2embedded_2stm32.html", [
      [ "지원 타깃과 검증", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md671", null ],
      [ "펌웨어 입력 빌드하기", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md672", null ],
      [ "포트 훅과 런타임 계약", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md673", null ],
      [ "raw lwIP 위의 HTTP", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md674", null ],
      [ "메모리 크기 산정", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md675", [
        [ "요청 아레나", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md676", null ],
        [ "연결과 응답", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md677", null ],
        [ "lwIP 풀", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md678", null ]
      ] ],
      [ "HTTPS", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md679", null ],
      [ "제한 사항", "d4/dc9/md_docs_2ko_2embedded_2stm32.html#autotoc_md680", null ]
    ] ],
    [ "FIXED 엔드포인트 캐싱: 현재 동작", "d7/dab/md_docs_2ko_2fixed-cache-status.html", [
      [ "지금 런타임이 실제로 하는 일", "d7/dab/md_docs_2ko_2fixed-cache-status.html#autotoc_md682", null ],
      [ "근거", "d7/dab/md_docs_2ko_2fixed-cache-status.html#autotoc_md683", null ],
      [ "학습 블록을 단순히 옮기지 않는 이유", "d7/dab/md_docs_2ko_2fixed-cache-status.html#autotoc_md684", null ],
      [ "권장 처리 방법", "d7/dab/md_docs_2ko_2fixed-cache-status.html#autotoc_md685", null ]
    ] ],
    [ "Full GC: CWIST의 자동 리소스 회수", "d1/dde/md_docs_2ko_2GC.html", [
      [ "동기", "d1/dde/md_docs_2ko_2GC.html#autotoc_md687", null ],
      [ "설계", "d1/dde/md_docs_2ko_2GC.html#autotoc_md688", [
        [ "1. cwist_full_gc(bool): 전역 스위치", "d1/dde/md_docs_2ko_2GC.html#autotoc_md689", null ],
        [ "2. 회수 엔진: libttak 에포크 GC", "d1/dde/md_docs_2ko_2GC.html#autotoc_md690", null ],
        [ "3. 스레드와 프로세스 종료 스윕", "d1/dde/md_docs_2ko_2GC.html#autotoc_md691", null ],
        [ "4. 핸들 성격의 지역 변수에 쓰는 의사 RAII", "d1/dde/md_docs_2ko_2GC.html#autotoc_md692", null ],
        [ "5. 투명한 malloc 가로채기", "d1/dde/md_docs_2ko_2GC.html#autotoc_md693", null ],
        [ "6. cwist_alloc 내부", "d1/dde/md_docs_2ko_2GC.html#autotoc_md694", null ],
        [ "7. 명시적 플러시와 회수", "d1/dde/md_docs_2ko_2GC.html#autotoc_md695", null ]
      ] ],
      [ "동작 요약", "d1/dde/md_docs_2ko_2GC.html#autotoc_md696", null ],
      [ "목표가 아닌 것과 참고 사항", "d1/dde/md_docs_2ko_2GC.html#autotoc_md697", null ],
      [ "알려진 성능 주의 사항", "d1/dde/md_docs_2ko_2GC.html#autotoc_md698", null ]
    ] ],
    [ "HTTP/1.1 파이프라인 공정성과 프레이밍", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html", [
      [ "범위", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html#autotoc_md700", null ],
      [ "동작 회귀 테스트", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html#autotoc_md701", null ],
      [ "성능 주장의 범위", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html#autotoc_md702", null ],
      [ "내부 API 호환성", "d4/dd7/md_docs_2ko_2http-reactor-fairness.html#autotoc_md703", null ]
    ] ],
    [ "HTTP/3 연결 마이그레이션", "d3/d83/md_docs_2ko_2http3-migration.html", [
      [ "이슈 #407의 결과", "d3/d83/md_docs_2ko_2http3-migration.html#autotoc_md705", null ],
      [ "테스트 실행", "d3/d83/md_docs_2ko_2http3-migration.html#autotoc_md706", null ],
      [ "테스트 범위", "d3/d83/md_docs_2ko_2http3-migration.html#autotoc_md707", null ],
      [ "한계", "d3/d83/md_docs_2ko_2http3-migration.html#autotoc_md708", null ]
    ] ],
    [ "메인테이너 정책", "d4/df1/md_docs_2ko_2maintaining.html", [
      [ "릴리스 범위", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md710", null ],
      [ "의존성", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md711", [
        [ "main과 LTS는 공식 업스트림 릴리스를 따릅니다", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md712", null ],
        [ "긴급 수정은 patches/에 둡니다", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md713", null ],
        [ "고정 버전 변경은 반드시 알립니다", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md714", null ],
        [ "dev에는 실험적인 포크를 둘 수 있습니다", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md715", null ]
      ] ],
      [ "WebTransport", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md716", null ],
      [ "릴리스 절차", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md717", [
        [ "dev에서 main으로", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md718", null ],
        [ "main 릴리스 태그 만들기", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md719", null ],
        [ "LTS 패치 릴리스", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md720", null ],
        [ "Homebrew 탭", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md721", null ]
      ] ],
      [ "문서 언어", "d4/df1/md_docs_2ko_2maintaining.html#autotoc_md722", null ]
    ] ],
    [ "HTTPS C100k 게이트", "dc/d25/md_docs_2ko_2performance_2https-c100k.html", [
      [ "실행 내용", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md724", null ],
      [ "루프백 포트 공간", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md725", null ],
      [ "결과 (2026-10-17, dev)", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md726", null ],
      [ "결과 (2026-10-18, dev): TLS 위의 C1M", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md727", null ],
      [ "결과 (2026-10-11, dev)", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md728", [
        [ "메모리가 쓰이는 곳", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md729", null ]
      ] ],
      [ "단일 호스트에서 게이트 너머로 확장하기", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md730", null ],
      [ "실행 방법", "dc/d25/md_docs_2ko_2performance_2https-c100k.html#autotoc_md731", null ]
    ] ],
    [ "HTTPS 풀 작업 큐: 정적 링과 확장 가능한 링 비교", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html", [
      [ "바뀐 점", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md733", null ],
      [ "환경", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md734", null ],
      [ "1. https_pool_init()만의 RSS", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md735", null ],
      [ "2. 워커 4개, 정상 부하와 churn 부하 (3라운드 교차 실행)", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md736", null ],
      [ "3. 링 확장 강제하기: 워커 1개, 풀 스레드 2개, 동시 연결 6000개", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md737", null ],
      [ "4. 확장 중의 순서와 유실: tests/test_https_pool_queue.c", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md738", null ],
      [ "하지 않은 일과 남은 과제", "da/dd2/md_docs_2ko_2performance_2https-pool-dynamic-queue.html#autotoc_md739", null ]
    ] ],
    [ "이슈 #297 시스템 호출 절감 감사 (로컬, 12코어 Ryzen 5600X)", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html", [
      [ "기준 시스템 호출 프로파일", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md741", null ],
      [ "항목별 결과", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md742", [
        [ "1.1 io_uring multishot accept: 부정적 (되돌림)", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md743", null ],
        [ "1.2 더 큰 SQE 배치와 io_uring_enter 줄이기: 이미 구현됨, 나머지는 보류", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md744", null ],
        [ "1.3 accept마다 하는 setsockopt 제거: 부정적 (되돌림)", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md745", null ],
        [ "1.4 시간 캐싱: 이미 구현됨", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md746", null ]
      ] ],
      [ "프로파일이 대신 권하는 작업 (우선순위순)", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md747", null ],
      [ "측정 방법 메모", "dd/d27/md_docs_2ko_2performance_2issue-297-syscall-audit.html#autotoc_md748", null ]
    ] ],
    [ "교체 가능한 TLS 백엔드 (CWIST_TLS)", "d4/dda/md_docs_2ko_2performance_2tls-backends.html", [
      [ "경계 계층(seam)", "d4/dda/md_docs_2ko_2performance_2tls-backends.html#autotoc_md750", null ],
      [ "CWIST_TLS=mbedtls에서 강제로 꺼지는 기능", "d4/dda/md_docs_2ko_2performance_2tls-backends.html#autotoc_md751", null ],
      [ "CWIST_TLS=mbedtls에서 제한되는 기능", "d4/dda/md_docs_2ko_2performance_2tls-backends.html#autotoc_md752", null ],
      [ "임베디드 번들", "d4/dda/md_docs_2ko_2performance_2tls-backends.html#autotoc_md753", null ]
    ] ],
    [ "옵트인 방식의 wrk 원시 및 보정 지연 시간 히스토그램", "d2/de4/md_docs_2ko_2performance_2wrk-dual-histogram.html", [
      [ "버려도 되는 wrk 체크아웃에서 빌드하기", "d2/de4/md_docs_2ko_2performance_2wrk-dual-histogram.html#autotoc_md755", null ],
      [ "출력과 해석", "d2/de4/md_docs_2ko_2performance_2wrk-dual-histogram.html#autotoc_md756", null ],
      [ "검증", "d2/de4/md_docs_2ko_2performance_2wrk-dual-histogram.html#autotoc_md757", null ]
    ] ],
    [ "io_uring post 작업 웨이크업 회귀 (#25)", "dc/dd4/md_docs_2ko_2reactor-wakeup-regression.html", [
      [ "범위와 원인", "dc/dd4/md_docs_2ko_2reactor-wakeup-regression.html#autotoc_md759", null ],
      [ "회귀 테스트", "dc/dd4/md_docs_2ko_2reactor-wakeup-regression.html#autotoc_md760", null ],
      [ "컴포넌트 측정 (2026-09-12)", "dc/dd4/md_docs_2ko_2reactor-wakeup-regression.html#autotoc_md761", null ]
    ] ],
    [ "CWIST 라이브러리 레퍼런스", "d3/d19/md_docs_2ko_2REFERENCE.html", [
      [ "모듈", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md770", [
        [ "1. SString (스마트 문자열)", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md771", null ],
        [ "2. HTTP 서버", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md772", null ],
        [ "3. HTTPS 지원", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md773", null ],
        [ "4. 쿼리 파싱", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md774", null ],
        [ "5. 데이터베이스 (SQL)", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md775", null ],
        [ "6. SipHash", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md776", null ],
        [ "7. 에러 처리", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md777", null ],
        [ "8. Big Dumb Reply (BDR)", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md778", null ]
      ] ],
      [ "LibTTAK 메모리 기능", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md779", null ],
      [ "예제: Othello Web", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md780", null ],
      [ "의존성", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md781", null ],
      [ "빌드", "d3/d19/md_docs_2ko_2REFERENCE.html#autotoc_md782", null ]
    ] ],
    [ "라틴방진 참고 문헌", "da/d05/md_docs_2ko_2references_2latin__square__references.html", [
      [ "1. 정의", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md784", null ],
      [ "2. 코드에서 쓰는 구성법", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md785", [
        [ "2.1 유한체(소수 거듭제곱)", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md786", null ],
        [ "2.2 홀수 소수 거듭제곱 p^e, e >= 2", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md787", null ],
        [ "2.3 합성수 차수: MacNeish 곱", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md788", null ],
        [ "2.4 코드가 만들지 않는 것", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md789", null ]
      ] ],
      [ "3. 역사적 표: Gusuryak의 차수 9 쌍", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md790", null ],
      [ "4. CWIST에서의 쓰임: 테스트에서 런타임 설정값 쌍 커버하기", "da/d05/md_docs_2ko_2references_2latin__square__references.html#autotoc_md791", null ]
    ] ],
    [ "Mux 알고리즘 참고 문헌", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html", [
      [ "1. 낙서 마방진(Lo Shu, 洛書)", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md793", null ],
      [ "2. 직교 라틴방진 순열", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md794", null ],
      [ "3. 계수 행렬과 연립일차방정식 솔버", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md795", null ],
      [ "4. 반복법으로 크기 값 다듬기", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md796", null ],
      [ "5. 한 단계 선형 외삽", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md797", null ],
      [ "이름을 이렇게 지은 이유", "d4/d7c/md_docs_2ko_2references_2mux__algorithm__references.html#autotoc_md798", null ]
    ] ],
    [ "런타임 설정", "d5/d08/md_docs_2ko_2runtime-config.html", [
      [ "상태", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md800", null ],
      [ "프로세스와 서버 모드", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md801", null ],
      [ "Classic 스레드 풀", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md802", null ],
      [ "HTTP/1.1", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md803", null ],
      [ "HTTPS", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md804", null ],
      [ "HTTP/2", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md805", null ],
      [ "HTTP/3", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md806", null ],
      [ "WebSocket", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md807", null ],
      [ "리액터", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md808", null ],
      [ "애플리케이션", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md809", null ],
      [ "Redis", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md810", null ],
      [ "진단", "d5/d08/md_docs_2ko_2runtime-config.html#autotoc_md811", null ]
    ] ],
    [ "soak 테스트", "db/d9c/md_docs_2ko_2soak-testing.html", [
      [ "환경", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md813", null ],
      [ "벤치 서버와 부하 구성", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md814", null ],
      [ "측정 항목", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md815", null ],
      [ "PASS와 FAIL 기준", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md816", null ],
      [ "실패 해석", "db/d9c/md_docs_2ko_2soak-testing.html#autotoc_md817", null ]
    ] ],
    [ "CWIST로 CRUD 블로그 만들기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html", [
      [ "1. 애플리케이션 만들기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html#autotoc_md819", null ],
      [ "2. 라우트 정의하기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html#autotoc_md820", null ],
      [ "3. JSON을 검증하고 HTTP 의미에 맞게 응답하기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html#autotoc_md821", null ],
      [ "4. API 테스트하기", "d6/d25/md_docs_2ko_2tutorials_2blog-crud.html#autotoc_md822", null ]
    ] ],
    [ "CWIST와 NATS 연동하기", "dd/d38/md_docs_2ko_2tutorials_2nats-integration.html", [
      [ "1. 요청과 워커의 책임 나누기", "dd/d38/md_docs_2ko_2tutorials_2nats-integration.html#autotoc_md824", null ],
      [ "2. 라우트에서 발행하기", "dd/d38/md_docs_2ko_2tutorials_2nats-integration.html#autotoc_md825", null ],
      [ "3. 신뢰성 체크리스트", "dd/d38/md_docs_2ko_2tutorials_2nats-integration.html#autotoc_md826", null ]
    ] ],
    [ "OpenAPI와 Swagger UI로 API 문서화하기", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html", [
      [ "1. 라우트에 어노테이션 달기", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html#autotoc_md828", [
        [ "어노테이션 태그", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html#autotoc_md829", null ]
      ] ],
      [ "2. openapi.json 생성하기", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html#autotoc_md830", null ],
      [ "3. UI 제공하기", "dc/dbf/md_docs_2ko_2tutorials_2openapi-swagger.html#autotoc_md831", null ]
    ] ],
    [ "CWIST로 WebTransport 서버 만들기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html", [
      [ "빌드", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md833", null ],
      [ "1. HTTP/3과 세션 핸들러 설정하기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md834", null ],
      [ "2. 세션 프로토콜 설계하기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md835", [
        [ "WebTransport와 raw 데이터그램 함께 쓰기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md836", null ]
      ] ],
      [ "3. 안전하게 운영하기", "df/d10/md_docs_2ko_2tutorials_2webtransport-server.html#autotoc_md837", null ]
    ] ],
    [ "릴리스 코드네임 순서 규격", "d6/de8/md_docs_2ko_2versioning.html", [
      [ "1. 원칙", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md839", null ],
      [ "2. 두 글자 순서(기본)", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md840", null ],
      [ "3. 세 글자 확장", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md841", null ],
      [ "4. 표기", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md842", null ],
      [ "5. API 안정성 게이트(v4 LTS부터)", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md843", null ],
      [ "6. 메이저 버전의 첫 번호 매기기", "d6/de8/md_docs_2ko_2versioning.html#autotoc_md844", null ]
    ] ],
    [ "웹 서버 벤치마크 방법론", "d8/d7e/md_docs_2ko_2webserver-benchmark.html", [
      [ "부하 프로파일", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md846", [
        [ "컨텍스트 스위치 열 해석하기", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md847", null ],
        [ "튜닝한 저지연 실행", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md848", null ]
      ] ],
      [ "CWIST", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md849", null ],
      [ "Actix", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md850", null ],
      [ "Axum", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md851", null ],
      [ "Gin(Go)", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md852", null ],
      [ "Spring Boot(JVM 공정성 설정)", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md853", null ],
      [ "기록하는 메타데이터", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md854", null ],
      [ "지연 시간 분포 차트", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md855", null ],
      [ "알려진 제한 사항", "d8/d7e/md_docs_2ko_2webserver-benchmark.html#autotoc_md856", null ]
    ] ],
    [ "Maintainer Policies", "da/ddf/md_docs_2maintaining.html", [
      [ "Release scope", "da/ddf/md_docs_2maintaining.html#autotoc_md858", null ],
      [ "Dependencies", "da/ddf/md_docs_2maintaining.html#autotoc_md859", [
        [ "main and LTS track official upstream releases", "da/ddf/md_docs_2maintaining.html#autotoc_md860", null ],
        [ "Urgent fixes live in patches/", "da/ddf/md_docs_2maintaining.html#autotoc_md861", null ],
        [ "Pin changes are called out", "da/ddf/md_docs_2maintaining.html#autotoc_md862", null ],
        [ "dev may carry an experimental fork", "da/ddf/md_docs_2maintaining.html#autotoc_md863", null ]
      ] ],
      [ "WebTransport", "da/ddf/md_docs_2maintaining.html#autotoc_md864", null ],
      [ "Release process", "da/ddf/md_docs_2maintaining.html#autotoc_md865", [
        [ "From dev to main", "da/ddf/md_docs_2maintaining.html#autotoc_md866", null ],
        [ "Tagging a main release", "da/ddf/md_docs_2maintaining.html#autotoc_md867", null ],
        [ "LTS patch releases", "da/ddf/md_docs_2maintaining.html#autotoc_md868", null ],
        [ "Homebrew tap", "da/ddf/md_docs_2maintaining.html#autotoc_md869", null ]
      ] ],
      [ "Docs language", "da/ddf/md_docs_2maintaining.html#autotoc_md870", null ]
    ] ],
    [ "HTTPS C100k gate", "d0/d49/md_docs_2performance_2https-c100k.html", [
      [ "What runs", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md872", null ],
      [ "Loopback port space", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md873", null ],
      [ "Results (2026-10-17, dev)", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md874", null ],
      [ "Results (2026-10-18, dev): C1M over TLS", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md875", null ],
      [ "Results (2026-10-11, dev)", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md876", [
        [ "Where the memory goes", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md877", null ]
      ] ],
      [ "Scaling past the gate on a single host", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md878", null ],
      [ "Running it", "d0/d49/md_docs_2performance_2https-c100k.html#autotoc_md879", null ]
    ] ],
    [ "HTTPS pool task queue: static ring vs growable ring", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html", [
      [ "What changed", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md881", null ],
      [ "Setup", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md882", null ],
      [ "1. RSS of https_pool_init() alone", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md883", null ],
      [ "2. 4 workers, steady and churn load (3 alternating rounds)", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md884", null ],
      [ "3. Forcing the ring to grow: 1 worker, 2 pool threads, 6000 simultaneous connections", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md885", null ],
      [ "4. Order and loss under growth: tests/test_https_pool_queue.c", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md886", null ],
      [ "Not done / open", "df/d28/md_docs_2performance_2https-pool-dynamic-queue.html#autotoc_md887", null ]
    ] ],
    [ "Issue #297 syscall-reduction audit (local, 12-core Ryzen 5600X)", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html", [
      [ "Baseline syscall profile", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md889", null ],
      [ "Item results", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md890", [
        [ "1.1 io_uring multishot accept - NEGATIVE (reverted)", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md891", null ],
        [ "1.2 Larger SQE batches / fewer io_uring_enter - ALREADY IMPLEMENTED / BLOCKED", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md892", null ],
        [ "1.3 Per-accept setsockopt removal - NEGATIVE (reverted)", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md893", null ],
        [ "1.4 Time caching - ALREADY IMPLEMENTED", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md894", null ]
      ] ],
      [ "What the profile says to do instead (ranked)", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md895", null ],
      [ "Method notes", "d0/d34/md_docs_2performance_2issue-297-syscall-audit.html#autotoc_md896", null ]
    ] ],
    [ "Pluggable TLS backend (CWIST_TLS)", "d9/dda/md_docs_2performance_2tls-backends.html", [
      [ "The seam", "d9/dda/md_docs_2performance_2tls-backends.html#autotoc_md898", null ],
      [ "Forced-off features under CWIST_TLS=mbedtls", "d9/dda/md_docs_2performance_2tls-backends.html#autotoc_md899", null ],
      [ "Degraded features under CWIST_TLS=mbedtls", "d9/dda/md_docs_2performance_2tls-backends.html#autotoc_md900", null ],
      [ "Embedded bundle", "d9/dda/md_docs_2performance_2tls-backends.html#autotoc_md901", null ]
    ] ],
    [ "Opt-in wrk raw/corrected latency histograms", "d1/dfd/md_docs_2performance_2wrk-dual-histogram.html", [
      [ "Build in a disposable wrk checkout", "d1/dfd/md_docs_2performance_2wrk-dual-histogram.html#autotoc_md903", null ],
      [ "Output and interpretation", "d1/dfd/md_docs_2performance_2wrk-dual-histogram.html#autotoc_md904", null ],
      [ "Verification", "d1/dfd/md_docs_2performance_2wrk-dual-histogram.html#autotoc_md905", null ]
    ] ],
    [ "io_uring posted-work wake-up regression (#25)", "dd/d56/md_docs_2reactor-wakeup-regression.html", [
      [ "Scope and cause", "dd/d56/md_docs_2reactor-wakeup-regression.html#autotoc_md907", null ],
      [ "Regression test", "dd/d56/md_docs_2reactor-wakeup-regression.html#autotoc_md908", null ],
      [ "Component measurement (2026-09-12)", "dd/d56/md_docs_2reactor-wakeup-regression.html#autotoc_md909", null ]
    ] ],
    [ "CWIST Library Reference", "da/dca/md_docs_2REFERENCE.html", [
      [ "Modules", "da/dca/md_docs_2REFERENCE.html#autotoc_md918", [
        [ "1. SString (Smart String)", "da/dca/md_docs_2REFERENCE.html#autotoc_md919", null ],
        [ "2. HTTP Server", "da/dca/md_docs_2REFERENCE.html#autotoc_md920", null ],
        [ "3. HTTPS Support", "da/dca/md_docs_2REFERENCE.html#autotoc_md921", null ],
        [ "4. Query Parsing", "da/dca/md_docs_2REFERENCE.html#autotoc_md922", null ],
        [ "5. Database (SQL)", "da/dca/md_docs_2REFERENCE.html#autotoc_md923", null ],
        [ "6. SipHash", "da/dca/md_docs_2REFERENCE.html#autotoc_md924", null ],
        [ "7. Error Handling", "da/dca/md_docs_2REFERENCE.html#autotoc_md925", null ],
        [ "8. Big Dumb Reply (BDR)", "da/dca/md_docs_2REFERENCE.html#autotoc_md926", null ]
      ] ],
      [ "LibTTAK Memory Features", "da/dca/md_docs_2REFERENCE.html#autotoc_md927", null ],
      [ "Example: Othello Web", "da/dca/md_docs_2REFERENCE.html#autotoc_md928", null ],
      [ "Dependencies", "da/dca/md_docs_2REFERENCE.html#autotoc_md929", null ],
      [ "Build", "da/dca/md_docs_2REFERENCE.html#autotoc_md930", null ]
    ] ],
    [ "Latin Square References", "df/d22/md_docs_2references_2latin__square__references.html", [
      [ "1. Definitions", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md932", null ],
      [ "2. Constructions used in the code", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md933", [
        [ "2.1 Finite fields (prime powers)", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md934", null ],
        [ "2.2 Odd prime powers p^e, e >= 2", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md935", null ],
        [ "2.3 Composite orders: MacNeish's product", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md936", null ],
        [ "2.4 What the code does not construct", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md937", null ]
      ] ],
      [ "3. Historical table: the Gusuryak order-9 pair", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md938", null ],
      [ "4. Use in CWIST: covering runtime knob pairs in tests", "df/d22/md_docs_2references_2latin__square__references.html#autotoc_md939", null ]
    ] ],
    [ "Mux Algorithm References", "d6/d9f/md_docs_2references_2mux__algorithm__references.html", [
      [ "1. Lo Shu Magic Square (Naak-seo / 洛書)", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md941", null ],
      [ "2. Orthogonal Latin-Square Permutation", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md942", null ],
      [ "3. Coefficient Matrix & Linear System Solver", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md943", null ],
      [ "4. Iterative Magnitude Refinement", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md944", null ],
      [ "5. Single-Step Linear Extrapolation", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md945", null ],
      [ "Naming Rationale", "d6/d9f/md_docs_2references_2mux__algorithm__references.html#autotoc_md946", null ]
    ] ],
    [ "Runtime configuration", "d9/dfa/md_docs_2runtime-config.html", [
      [ "Status", "d9/dfa/md_docs_2runtime-config.html#autotoc_md948", null ],
      [ "Processes and server mode", "d9/dfa/md_docs_2runtime-config.html#autotoc_md949", null ],
      [ "Classic thread pool", "d9/dfa/md_docs_2runtime-config.html#autotoc_md950", null ],
      [ "HTTP/1.1", "d9/dfa/md_docs_2runtime-config.html#autotoc_md951", null ],
      [ "HTTPS", "d9/dfa/md_docs_2runtime-config.html#autotoc_md952", null ],
      [ "HTTP/2", "d9/dfa/md_docs_2runtime-config.html#autotoc_md953", null ],
      [ "HTTP/3", "d9/dfa/md_docs_2runtime-config.html#autotoc_md954", null ],
      [ "WebSocket", "d9/dfa/md_docs_2runtime-config.html#autotoc_md955", null ],
      [ "Reactor", "d9/dfa/md_docs_2runtime-config.html#autotoc_md956", null ],
      [ "Application", "d9/dfa/md_docs_2runtime-config.html#autotoc_md957", null ],
      [ "Redis", "d9/dfa/md_docs_2runtime-config.html#autotoc_md958", null ],
      [ "Diagnostics", "d9/dfa/md_docs_2runtime-config.html#autotoc_md959", null ]
    ] ],
    [ "Soak testing", "db/d05/md_docs_2soak-testing.html", [
      [ "Environment", "db/d05/md_docs_2soak-testing.html#autotoc_md961", null ],
      [ "Bench server and workload mix", "db/d05/md_docs_2soak-testing.html#autotoc_md962", null ],
      [ "Measurement points", "db/d05/md_docs_2soak-testing.html#autotoc_md963", null ],
      [ "PASS/FAIL criteria", "db/d05/md_docs_2soak-testing.html#autotoc_md964", null ],
      [ "Interpreting a failure", "db/d05/md_docs_2soak-testing.html#autotoc_md965", null ]
    ] ],
    [ "CWIST Web Development Tutorial (A to Z)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html", [
      [ "Table of Contents", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md967", null ],
      [ "1. Hello World: Starting Your First Server", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md968", null ],
      [ "2. Routing and Handlers (Mux Router)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md969", null ],
      [ "3. JSON Parsing and Zod Schema Validation", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md970", null ],
      [ "4. Middleware (CORS, Logging)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md971", null ],
      [ "5. Databases and Migrations (SQLite)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md972", null ],
      [ "6. Authentication (JWT and DB Encryption)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md973", null ],
      [ "7. PQC TLS (Post-Quantum Hybrid Key Exchange)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md974", [
        [ "Security Policy Summary", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md975", null ]
      ] ],
      [ "8. WebSocket Integration (Real-Time Bidirectional Communication)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md976", null ],
      [ "9. Template Engine and Static File Serving", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md977", null ],
      [ "10. Dynamic CSS Composer (WASM and SSR)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md978", [
        [ "Approach A: 100% Server-Side Rendering (SSR)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md979", null ],
        [ "Approach B: Client-Side Composition with React + WebAssembly (WASM)", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md980", null ],
        [ "Wrapping Up", "dd/d4c/md_docs_2tutorial_2cwist__tutorial.html#autotoc_md981", null ]
      ] ]
    ] ],
    [ "CWIST 웹 개발 튜토리얼 (A to Z)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html", [
      [ "목차", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md983", null ],
      [ "1. Hello World: 첫 서버 띄우기", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md984", null ],
      [ "2. 라우팅과 핸들러 (Mux Router)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md985", null ],
      [ "3. JSON 파싱과 Zod 스키마 검증", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md986", null ],
      [ "4. 미들웨어 (CORS, 로깅)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md987", null ],
      [ "5. 데이터베이스와 마이그레이션 (SQLite)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md988", null ],
      [ "6. 인증 (JWT와 DB 암호화)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md989", null ],
      [ "7. PQC TLS (양자 내성 하이브리드 키 교환)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md990", [
        [ "보안 정책 요약", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md991", null ]
      ] ],
      [ "8. WebSocket 연동 (실시간 양방향 통신)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md992", null ],
      [ "9. 템플릿 엔진과 정적 파일 제공", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md993", null ],
      [ "10. 동적 CSS Composer (WASM과 SSR)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md994", [
        [ "방법 A: 100% 서버 사이드 렌더링 (SSR)", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md995", null ],
        [ "방법 B: React + WebAssembly (WASM)로 클라이언트 사이드 합성", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md996", null ],
        [ "마치며", "df/df1/md_docs_2tutorial_2korean_2cwist__tutorial.html#autotoc_md997", null ]
      ] ]
    ] ],
    [ "Build a CRUD blog with CWIST", "d4/db0/md_docs_2tutorials_2blog-crud.html", [
      [ "1. Create the application", "d4/db0/md_docs_2tutorials_2blog-crud.html#autotoc_md999", null ],
      [ "2. Define the routes", "d4/db0/md_docs_2tutorials_2blog-crud.html#autotoc_md1000", null ],
      [ "3. Validate JSON and return HTTP semantics", "d4/db0/md_docs_2tutorials_2blog-crud.html#autotoc_md1001", null ],
      [ "4. Test the API", "d4/db0/md_docs_2tutorials_2blog-crud.html#autotoc_md1002", null ]
    ] ],
    [ "Integrate NATS with CWIST", "da/d48/md_docs_2tutorials_2nats-integration.html", [
      [ "1. Separate request and worker responsibilities", "da/d48/md_docs_2tutorials_2nats-integration.html#autotoc_md1004", null ],
      [ "2. Publish from a route", "da/d48/md_docs_2tutorials_2nats-integration.html#autotoc_md1005", null ],
      [ "3. Reliability checklist", "da/d48/md_docs_2tutorials_2nats-integration.html#autotoc_md1006", null ]
    ] ],
    [ "Document an API with OpenAPI and Swagger UI", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html", [
      [ "1. Annotate the routes", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html#autotoc_md1008", [
        [ "Annotation tags", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html#autotoc_md1009", null ]
      ] ],
      [ "2. Generate openapi.json", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html#autotoc_md1010", null ],
      [ "3. Serve the UI", "d6/d8e/md_docs_2tutorials_2openapi-swagger.html#autotoc_md1011", null ]
    ] ],
    [ "Build a WebTransport server with CWIST", "d2/dcb/md_docs_2tutorials_2webtransport-server.html", [
      [ "Build", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1013", null ],
      [ "1. Configure HTTP/3 and a session handler", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1014", null ],
      [ "2. Design the session protocol", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1015", [
        [ "Raw datagrams next to WebTransport", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1016", null ]
      ] ],
      [ "3. Operate safely", "d2/dcb/md_docs_2tutorials_2webtransport-server.html#autotoc_md1017", null ]
    ] ],
    [ "Release Codename Sequencing Specification", "d0/db4/md_docs_2versioning.html", [
      [ "1. Principles", "d0/db4/md_docs_2versioning.html#autotoc_md1019", null ],
      [ "2. Two-letter sequence (default)", "d0/db4/md_docs_2versioning.html#autotoc_md1020", null ],
      [ "3. Three-letter extension", "d0/db4/md_docs_2versioning.html#autotoc_md1021", null ],
      [ "4. Notation", "d0/db4/md_docs_2versioning.html#autotoc_md1022", null ],
      [ "5. API stability gate (from the v4 LTS)", "d0/db4/md_docs_2versioning.html#autotoc_md1023", null ],
      [ "6. First ascent of a major version", "d0/db4/md_docs_2versioning.html#autotoc_md1024", null ]
    ] ],
    [ "Web Server Benchmark Methodology", "d6/d42/md_docs_2webserver-benchmark.html", [
      [ "Load profile", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1026", [
        [ "Interpreting the context-switch column", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1027", null ],
        [ "Tuned low-latency run", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1028", null ]
      ] ],
      [ "CWIST", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1029", null ],
      [ "Actix", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1030", null ],
      [ "Axum", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1031", null ],
      [ "Gin (Go)", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1032", null ],
      [ "Spring Boot (JVM fairness configuration)", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1033", null ],
      [ "Recorded metadata", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1034", null ],
      [ "Latency distribution chart", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1035", null ],
      [ "Known limitations", "d6/d42/md_docs_2webserver-benchmark.html#autotoc_md1036", null ]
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
"d0/d77/sys_2app_2app_8h.html#af87347ebdea5e8226c86ae8965fa23e1",
"d1/d34/sstring_8h_source.html",
"d1/de1/structcwist__lwip__server__stats.html#a0fba5de4639751dc468d1c28e768403d",
"d2/db0/http2_8c.html#ae38378146991805bd21c20efecd0fcc4",
"d3/d38/md_docs_2ko_2api-quickref.html#autotoc_md378",
"d3/db2/shutdown_8c.html#aababc505e6b18abe760962e3db9915db",
"d4/d9a/lwip_8h.html#a89839658c70a3ddab630e8949eb52e04",
"d5/d08/md_docs_2ko_2runtime-config.html",
"d5/da8/protobuf_8c.html#a43bd4cf46a4c0859cb701bf0922f9b16",
"d6/d73/async__internal_8h.html#a00b59bd98491a500f7609db562da9a27",
"d7/d1d/assets__internal_8h.html#aa2e35dc140a5e63c3f362d72d6c7ce72",
"d7/de9/http2__flow__control_8h.html#a10c9a98a88b0a7dc742547646cc80142",
"d8/deb/md_docs_2api_2json.html#autotoc_md150",
"d9/dab/net_2http_2http_8h.html#a939d4efb593ff34f8976091ff098a078",
"d9/dd6/structcwist__grpc__retry__policy.html#ac21c5fb850186f18f2712d2944fe7703",
"da/da0/crypto_8h_source.html",
"db/d16/config_8h.html#a30b090377dfd1a1cf5628d625d4b4c97",
"db/dad/structcwist__pb__reader.html#a7190932283820fbea69caca66f2c25d4",
"dc/d85/reactor_8h.html#a49a1587e6cc611da57554c043cf68f95",
"dc/dfe/nuke__db_8h.html#a82add313e1aabb27f1cc9c64579debb4",
"dd/d43/http_8c_source.html",
"dd/de9/http__client__file_8h.html",
"de/da4/http__header__internal_8h.html#a261d23c076c54296b263ed7bfd080d58",
"df/d58/net_2http_2sse_8h.html#a0921a5a6899fa86e558f2f3e48010d5a",
"df/dad/http3__client_8h.html#a051ca5d9ea16c24867801ccde546cd42",
"functions_e.html"
];

var SYNCONMSG = 'click to disable panel synchronisation';
var SYNCOFFMSG = 'click to enable panel synchronisation';