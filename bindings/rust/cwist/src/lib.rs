//! Safe Rust API for CWIST, built on the raw bindings in `cwist-sys`.
//!
//! ```no_run
//! use cwist::App;
//!
//! let mut app = App::new()?;
//! app.get("/users/:id", |req, res| {
//!     let id = req.param("id").unwrap_or("?");
//!     res.set_status(200);
//!     let _ = res.set_body(format!("user {id}"));
//! })?;
//! let response = app.dispatch(b"GET /users/7 HTTP/1.1\r\nHost: localhost\r\n\r\n")?;
//! # Ok::<(), cwist::Error>(())
//! ```
//!
//! # Ownership
//!
//! * [`App`] owns the underlying `cwist_app` and destroys it on drop.
//! * Each route handler is a boxed closure handed to CWIST through the
//!   `cwist_app_*_ex` routes as their user context, together with a
//!   destructor. CWIST calls that destructor exactly once: when the app is
//!   destroyed, when the route is registered again, or immediately if
//!   registration fails. Rust never frees a context it has handed over.
//! * [`Request`] and [`Response`] only borrow the C objects for the duration
//!   of one handler call; the handler signature keeps them from escaping.
//!   Buffers CWIST returns to Rust are copied and released with `cwist_free`.
//!
//! # Panics and threads
//!
//! An unwinding panic in a handler is caught at the callback boundary and
//! the request is answered with `500 Internal Server Error`.
//! A panic while a handler is being dropped is caught the same way. Caught
//! panic payloads are intentionally leaked: their destructors can panic again.
//! Aborting panics (`panic = "abort"`) cannot be caught.
//! CWIST may call one handler from several worker threads at once, so
//! handlers must be `Send + Sync`.
//!
//! The crate is supported and follows semantic versioning: while the
//! version is 0.x, a breaking change bumps the minor version.

#![deny(unsafe_op_in_unsafe_fn)]
#![warn(missing_docs)]

mod app;
mod app_ext;
mod async_response;
mod bdr;
mod client;
mod config;
mod cookie;
mod data;
mod db;
mod error;
mod event_loop;
mod fnptr;
mod graphql;
mod html;
mod http;
mod jobs;
mod json;
mod jwt;
mod livemsg;
mod logger;
mod multipart;
mod mux;
mod nats;
mod openapi;
mod orm;
mod protocols;
mod query;
mod redis;
mod routes;
mod scheduler;
mod server;
mod session;
mod siphash;
mod sqlserver;
mod sse;
mod sstring;
mod support;
mod test_client;
mod tls;
mod webrtc;
mod websocket;

mod arena;

pub mod css;
pub mod grpc;
pub mod healthz;
pub mod metrics;
pub mod middleware;
pub mod protobuf;
pub mod proxy;
pub mod seq;
pub mod socket;
pub mod template;
pub mod validation;

pub use app::{App, Next};
pub use app_ext::{
    apply_profile, available_ram, install_shutdown_handlers, is_ram_critical,
    restore_shutdown_handlers, StreamError, StreamRequest, SubApp,
};
pub use arena::Arena;
pub use async_response::AsyncResponse;
pub use bdr::{Bdr, BdrCursor};
pub use client::{DatagramStats, Http3Client, HttpClient};
pub use config::Config;
pub use cookie::{cookie_decode, cookie_encode, CookieOptions, Cookies, SameSite};
pub use data::{DbCrypt, DbPool, Migration, Nuke, NukeError, PooledDb, RdbmsProvider};
pub use db::{Db, Row, Value};
pub use error::Error;
pub use event_loop::EventLoop;
pub use graphql::{
    graphql_publish, parse_subscription, EventSource, GraphqlSchema, GraphqlWs, SubscriptionField,
};
pub use html::{Component, Element};
pub use http::{
    format_http_date, parse_http_date, status_reason, ArenaResponse, Headers, Method, OwnedRequest,
    OwnedResponse, ParsedRequest, Request, Response,
};
pub use jobs::{Job, JobQueue, JobQueueOptions};
pub use json::JsonBuilder;
pub use jwt::{
    join_chunks as jwt_join_chunks, sign, sign_chunks as jwt_sign_chunks, sign_ed25519, sign_es256,
    sign_rs256, split_chunks as jwt_split_chunks, verify, verify_chunks as jwt_verify_chunks,
    verify_ed25519, verify_ed25519_with_leeway, verify_es256, verify_es256_with_leeway,
    verify_rs256, verify_with_leeway, Claims,
};
pub use livemsg::{
    LiveCodec, LiveMessage, LiveMsg, LiveMsgBuilder, LivePeer, LiveReply, LiveSendError,
};
pub use logger::{init_from_env as log_init_from_env, write as log_write, LogLevel, Logger};
pub use multipart::{Field, Fields, Multipart};
pub use mux::{Group, Route, Router};
pub use nats::Nats;
pub use openapi::OpenApiMeta;
pub use orm::{Orm, OrmDialect, OrmResult, OrmValue};
pub use protocols::{AppHttp3, Http3Request, Http3Server, Http3Stop, QuicCloseError, QuicConn};
pub use query::{QueryMap, QueryMapRef};
pub use redis::{Redis, RedisPool, RedisReply};
pub use routes::{EndpointOpts, Message, WebSocket};
pub use scheduler::Scheduler;
pub use server::{shutdown, ConnectionStats};
pub use session::{OwnedSession, Session};
pub use siphash::Key;
pub use sqlserver::{MySql, MySqlPool, MySqlPoolGuard, PgPool, PgPoolGuard, Postgres};
pub use sse::{SseEvent, SseStream};
pub use sstring::SString;
pub use support::Borrowed;
pub use test_client::{TestClient, TestRequest};
pub use tls::TlsStats;
pub use webrtc::{DataType, RtcConn, RtcPeer, WebRtc, WebRtcBuilder};
pub use websocket::{AsyncSend, AsyncWebSocket, AsyncWsHandler, AsyncWsMessageFn, OwnedWebSocket};
