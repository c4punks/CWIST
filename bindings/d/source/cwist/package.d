/**
 * D binding for CWIST.
 *
 * `cwist.c` is the complete C API, translated from the installed headers by
 * ImportC (see `source/cwist/c.c`). This module adds an idiomatic layer on
 * top: an RAII `App`, handlers and middleware as delegates, `Request` and
 * `Response` views built on the C accessor functions (so no struct layout is
 * mirrored here), WebSocket routes, error handlers, HTTPS, static files and
 * the in-memory dispatcher.
 *
 * Threads: CWIST calls handlers on threads it created. Every trampoline
 * registers the calling thread with the D runtime for the length of the call
 * (and unregisters it again), so handlers may allocate from the GC. A
 * `Throwable` escaping a handler is caught and answered with 500; it never
 * unwinds into C.
 */
module cwist;

public import cwist.c;
public import cwist.client;
public import cwist.db;
public import cwist.grpc;

public import cwist.app;
public import cwist.base;
public import cwist.html;
public import cwist.http;
public import cwist.jobs;
public import cwist.json;
public import cwist.jwt;
public import cwist.middleware;
public import cwist.mux;
public import cwist.nats;
public import cwist.ops;
public import cwist.proxy;
public import cwist.realtime;
public import cwist.redis;
public import cwist.seq;
public import cwist.tls;
public import cwist.util;
public import cwist.validate;
public import cwist.websocket;
