//! Redis client: a single connection, a connection pool and Pub/Sub.

use crate::support::{bytes, cstr, opt_cstr, opt_ptr, Borrowed, CBuf};
use crate::Error;
use cwist_sys as sys;
use std::ffi::{c_void, CStr};
use std::ops::ControlFlow;
use std::os::raw::{c_char, c_int, c_uint};
use std::ptr::{self, NonNull};
use std::time::Duration;

fn ok(err: sys::cwist_error_t, op: &'static str) -> Result<(), Error> {
    crate::support::check(err, op)
}

fn seconds(ttl: Duration) -> c_int {
    c_int::try_from(ttl.as_secs().max(1)).unwrap_or(c_int::MAX)
}

/// Copies and frees a NUL-terminated `cwist_alloc` string reply.
///
/// # Safety
/// `out` is NULL or a string the caller owns.
unsafe fn take_text(out: *mut c_char) -> Option<Vec<u8>> {
    // SAFETY: guaranteed by the caller.
    unsafe { crate::support::take_cwist_str(out) }
}

/// Argument pointers and lengths for the `argv` command forms.
struct Argv {
    ptrs: Vec<*const c_void>,
    lens: Vec<usize>,
}

impl Argv {
    fn new(args: &[&[u8]]) -> Result<Argv, Error> {
        if args.is_empty() {
            return Err(Error::Call("Redis command without arguments"));
        }
        Ok(Argv {
            ptrs: args.iter().map(|a| a.as_ptr().cast()).collect(),
            lens: args.iter().map(|a| a.len()).collect(),
        })
    }
}

/// A parsed RESP2 reply.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum RedisReply {
    /// A simple string (`+OK`).
    Status(String),
    /// An error reply (`-ERR ...`).
    Error(String),
    /// An integer.
    Integer(i64),
    /// A bulk string (binary-safe).
    Bulk(Vec<u8>),
    /// A nil bulk string or nil array.
    Nil,
    /// An array of replies.
    Array(Vec<RedisReply>),
}

impl RedisReply {
    /// # Safety
    /// `node` is NULL or a live reply tree.
    unsafe fn from_sys(node: *const sys::cwist_redis_reply_t, depth: usize) -> RedisReply {
        // SAFETY: guaranteed by the caller.
        let Some(n) = (unsafe { node.as_ref() }) else {
            return RedisReply::Nil;
        };
        // SAFETY: str/len describe the node's text when str is non-NULL.
        let text = || unsafe { bytes(n.str_.cast(), n.len) };
        match u8::try_from(n.type_).unwrap_or(0) {
            b'+' => RedisReply::Status(String::from_utf8_lossy(text()).into_owned()),
            b'-' => RedisReply::Error(String::from_utf8_lossy(text()).into_owned()),
            b':' => RedisReply::Integer(n.integer),
            b'$' if n.str_.is_null() => RedisReply::Nil,
            b'$' => RedisReply::Bulk(text().to_vec()),
            b'*' if n.element.is_null() || depth > 64 => {
                if n.elements == 0 && n.integer != -1 {
                    RedisReply::Array(Vec::new())
                } else {
                    RedisReply::Nil
                }
            }
            b'*' => RedisReply::Array(
                (0..n.elements)
                    // SAFETY: element holds `elements` child pointers.
                    .map(|i| unsafe { RedisReply::from_sys(*n.element.add(i), depth + 1) })
                    .collect(),
            ),
            _ => RedisReply::Nil,
        }
    }

    /// Converts and frees a reply tree.
    ///
    /// # Safety
    /// `tree` is NULL or a tree the caller owns.
    unsafe fn take(tree: *mut sys::cwist_redis_reply_t) -> Option<RedisReply> {
        if tree.is_null() {
            return None;
        }
        // SAFETY: guaranteed by the caller; the tree is freed once, after
        // the copy.
        unsafe {
            let reply = RedisReply::from_sys(tree, 0);
            sys::cwist_redis_reply_free(tree);
            Some(reply)
        }
    }
}

/// One connection to a Redis server, closed on drop. `Send`, not `Sync`.
pub struct Redis {
    raw: NonNull<sys::cwist_redis_t>,
}

// SAFETY: the connection has no thread affinity and guards its socket with
// a mutex; `&mut self` keeps commands from interleaving.
unsafe impl Send for Redis {}

impl Redis {
    /// Connects to `host:port` (5 s connect deadline).
    pub fn connect(host: &str, port: u16) -> Result<Redis, Error> {
        let host = cstr(host, "host")?;
        // SAFETY: the host is valid for the call; NULL means failure.
        NonNull::new(unsafe { sys::cwist_redis_connect(host.as_ptr(), port.into()) })
            .map(|raw| Redis { raw })
            .ok_or(Error::Call("cwist_redis_connect"))
    }

    pub(crate) fn as_ptr(&self) -> *mut sys::cwist_redis_t {
        self.raw.as_ptr()
    }

    /// Sets the send and receive timeout (default 30 s).
    pub fn set_timeout(&mut self, timeout: Duration) -> Result<(), Error> {
        let ms = c_int::try_from(timeout.as_millis()).unwrap_or(c_int::MAX);
        // SAFETY: the connection is live and exclusively borrowed (as in
        // every method below).
        crate::support::rc(
            unsafe { sys::cwist_redis_set_timeout_ms(self.raw.as_ptr(), ms) },
            "cwist_redis_set_timeout_ms",
        )
    }

    /// Authenticates with `AUTH`. The password travels in plaintext, so
    /// CWIST refuses a non-loopback peer unless
    /// `CWIST_REDIS_ALLOW_INSECURE_AUTH=1` is set.
    pub fn auth(&mut self, username: Option<&str>, password: &str) -> Result<(), Error> {
        let username = opt_cstr(username, "username")?;
        let password = cstr(password, "password")?;
        // SAFETY: see set_timeout; the strings are valid for the call.
        ok(
            unsafe {
                sys::cwist_redis_auth(self.raw.as_ptr(), opt_ptr(&username), password.as_ptr())
            },
            "cwist_redis_auth",
        )
    }

    /// Selects a logical database (`SELECT`).
    pub fn select(&mut self, database: u32) -> Result<(), Error> {
        // SAFETY: see set_timeout.
        ok(
            unsafe { sys::cwist_redis_select(self.raw.as_ptr(), database as c_uint) },
            "cwist_redis_select",
        )
    }

    /// Runs a command given as text and returns a string or integer
    /// reply, if there is one. The text is an inline command, words
    /// separated by spaces (`"GET foo"`), or a complete RESP frame. An
    /// array reply and a Redis error reply both give `Ok(None)`; use
    /// [`Redis::command_reply`] to tell them apart. An inline command
    /// cannot carry spaces or binary data; use [`Redis::command_argv`]
    /// for those.
    pub fn command(&mut self, command: &str) -> Result<Option<Vec<u8>>, Error> {
        let command = cstr(command, "command")?;
        let mut out = ptr::null_mut();
        // SAFETY: see set_timeout; `out` receives a string this call owns.
        let err =
            unsafe { sys::cwist_redis_command(self.raw.as_ptr(), command.as_ptr(), &mut out) };
        // SAFETY: out is NULL or a string this call owns.
        let reply = unsafe { take_text(out) };
        ok(err, "cwist_redis_command")?;
        Ok(reply)
    }

    /// Runs a command given as binary-safe arguments and returns a string
    /// reply (which may contain NUL bytes), if there is one. An array
    /// reply and a Redis error reply both give `Ok(None)`.
    pub fn command_argv(&mut self, args: &[&[u8]]) -> Result<Option<Vec<u8>>, Error> {
        let argv = Argv::new(args)?;
        let mut out: *mut c_char = ptr::null_mut();
        let mut out_len = 0usize;
        // SAFETY: see set_timeout; the argument arrays hold args.len()
        // entries; `out` receives a buffer this call owns.
        let err = unsafe {
            sys::cwist_redis_command_argv(
                self.raw.as_ptr(),
                args.len(),
                argv.ptrs.as_ptr(),
                argv.lens.as_ptr(),
                &mut out,
                &mut out_len,
            )
        };
        let buf = CBuf::new(out.cast(), sys::cwist_free);
        ok(err, "cwist_redis_command_argv")?;
        // SAFETY: the buffer holds out_len bytes until the guard drops.
        Ok(buf.map(|b| unsafe { bytes(b.as_ptr().cast(), out_len) }.to_vec()))
    }

    /// Runs a command and returns the whole reply tree, as needed for
    /// array replies. A Redis error reply to the command itself is
    /// returned as `Ok(RedisReply::Error(text))`; `Err` means the command
    /// could not be sent or the reply not read.
    pub fn command_reply(&mut self, args: &[&[u8]]) -> Result<RedisReply, Error> {
        let argv = Argv::new(args)?;
        let mut reply = ptr::null_mut();
        // SAFETY: see command_argv; `reply` receives a tree this call owns.
        let err = unsafe {
            sys::cwist_redis_command_argv_reply(
                self.raw.as_ptr(),
                args.len(),
                argv.ptrs.as_ptr(),
                argv.lens.as_ptr(),
                &mut reply,
            )
        };
        // SAFETY: reply is NULL or a tree this call owns, on success and
        // on failure (an error reply fails the call and still hands out
        // its tree); take frees it in every case.
        let reply = unsafe { RedisReply::take(reply) };
        let sent = ok(err, "cwist_redis_command_argv_reply");
        match reply {
            Some(reply @ RedisReply::Error(_)) => Ok(reply),
            Some(reply) => sent.map(|()| reply),
            None => Err(sent
                .err()
                .unwrap_or(Error::Call("cwist_redis_command_argv_reply"))),
        }
    }

    /// `GET key`: `None` when the key does not exist. Like the other
    /// typed commands below, it fails on a Redis error reply.
    pub fn get(&mut self, key: &str) -> Result<Option<Vec<u8>>, Error> {
        let key = cstr(key, "key")?;
        let mut out = ptr::null_mut();
        // SAFETY: see set_timeout; `out` receives a string this call owns.
        let err = unsafe { sys::cwist_redis_get(self.raw.as_ptr(), key.as_ptr(), &mut out) };
        // SAFETY: out is NULL or a string this call owns.
        let value = unsafe { take_text(out) };
        ok(err, "cwist_redis_get")?;
        Ok(value)
    }

    /// `SET key value`.
    pub fn set(&mut self, key: &str, value: &str) -> Result<(), Error> {
        let (key, value) = (cstr(key, "key")?, cstr(value, "value")?);
        // SAFETY: see set_timeout.
        ok(
            unsafe { sys::cwist_redis_set(self.raw.as_ptr(), key.as_ptr(), value.as_ptr()) },
            "cwist_redis_set",
        )
    }

    /// `SETEX key seconds value` (whole seconds, at least 1).
    pub fn setex(&mut self, key: &str, value: &str, ttl: Duration) -> Result<(), Error> {
        let (key, value) = (cstr(key, "key")?, cstr(value, "value")?);
        // SAFETY: see set_timeout.
        ok(
            unsafe {
                sys::cwist_redis_setex(
                    self.raw.as_ptr(),
                    key.as_ptr(),
                    value.as_ptr(),
                    seconds(ttl),
                )
            },
            "cwist_redis_setex",
        )
    }

    /// `DEL key`.
    pub fn del(&mut self, key: &str) -> Result<(), Error> {
        let key = cstr(key, "key")?;
        // SAFETY: see set_timeout.
        ok(
            unsafe { sys::cwist_redis_del(self.raw.as_ptr(), key.as_ptr()) },
            "cwist_redis_del",
        )
    }

    /// `EXPIRE key seconds` (whole seconds, at least 1).
    pub fn expire(&mut self, key: &str, ttl: Duration) -> Result<(), Error> {
        let key = cstr(key, "key")?;
        // SAFETY: see set_timeout.
        ok(
            unsafe { sys::cwist_redis_expire(self.raw.as_ptr(), key.as_ptr(), seconds(ttl)) },
            "cwist_redis_expire",
        )
    }

    /// `PUBLISH channel message`.
    pub fn publish(&mut self, channel: &str, message: &str) -> Result<(), Error> {
        let (channel, message) = (cstr(channel, "channel")?, cstr(message, "message")?);
        // SAFETY: see set_timeout.
        ok(
            unsafe {
                sys::cwist_redis_publish(self.raw.as_ptr(), channel.as_ptr(), message.as_ptr())
            },
            "cwist_redis_publish",
        )
    }

    /// Subscribes to `channels` and calls `on_message(channel, message)`
    /// for every message, on this thread. The connection is consumed: a
    /// connection in subscriber state cannot run commands.
    ///
    /// The call returns `Ok` when
    ///
    /// * `on_message` returns [`ControlFlow::Break`]: the connection is
    ///   closed and no further message is delivered, or
    /// * reading fails: the server closed the connection, or no message
    ///   arrived within the timeout ([`Redis::set_timeout`], 30 s by
    ///   default).
    ///
    /// To stop on demand from another thread, set a flag the callback
    /// checks and use a timeout short enough for it to be noticed.
    ///
    /// An error means the subscription itself failed. A panic in the
    /// callback is contained; the message is dropped and the loop goes
    /// on.
    pub fn subscribe<F>(self, channels: &[&str], on_message: F) -> Result<(), Error>
    where
        F: FnMut(&str, &str) -> ControlFlow<()>,
    {
        struct Ctx<F> {
            on_message: F,
            raw: *mut sys::cwist_redis_t,
            closed: bool,
        }
        unsafe extern "C" fn tramp<F>(
            channel: *const c_char,
            message: *const c_char,
            ctx: *mut c_void,
        ) where
            F: FnMut(&str, &str) -> ControlFlow<()>,
        {
            if channel.is_null() || message.is_null() {
                return;
            }
            // SAFETY: ctx is the `Ctx<F>` of the running subscribe call;
            // both strings are valid C strings for this callback.
            let (ctx, channel, message) = unsafe {
                (
                    &mut *ctx.cast::<Ctx<F>>(),
                    CStr::from_ptr(channel).to_string_lossy(),
                    CStr::from_ptr(message).to_string_lossy(),
                )
            };
            if ctx.closed {
                return;
            }
            let mut stop = false;
            crate::support::catch_leak(|| stop = (ctx.on_message)(&channel, &message).is_break());
            if stop {
                ctx.closed = true;
                // SAFETY: closing from the subscribe callback is
                // supported: the loop ends after this callback and frees
                // the handle when it has left it.
                unsafe { sys::cwist_redis_close(ctx.raw) };
            }
        }
        if channels.is_empty() {
            return Err(Error::Call("cwist_redis_subscribe"));
        }
        let names = channels
            .iter()
            .map(|c| cstr(c, "channel"))
            .collect::<Result<Vec<_>, _>>()?;
        let mut ptrs: Vec<*const c_char> = names.iter().map(|n| n.as_ptr()).collect();
        ptrs.push(ptr::null());
        let mut ctx = Ctx {
            on_message,
            raw: self.raw.as_ptr(),
            closed: false,
        };
        // SAFETY: the connection is live and owned; the NULL-terminated
        // array and its strings live for the call, and the callback runs
        // only inside it.
        let err = unsafe {
            sys::cwist_redis_subscribe(
                self.raw.as_ptr(),
                ptrs.as_mut_ptr(),
                Some(tramp::<F>),
                (&mut ctx as *mut Ctx<F>).cast(),
            )
        };
        if ctx.closed {
            // The callback closed the connection and the loop freed the
            // handle: nothing is left for Drop.
            std::mem::forget(self);
        }
        ok(err, "cwist_redis_subscribe")
    }

    /// Subscribes to channel patterns (`PSUBSCRIBE`, e.g. `"events:*"`) and
    /// calls `on_message(channel, payload)` with exact binary-safe payload
    /// bytes for every matching message on this thread. The connection is
    /// consumed.
    ///
    /// Return [`ControlFlow::Break`] from `on_message` to close the
    /// connection and exit the loop. A panic in the callback is caught at the
    /// C boundary; the message is dropped and the loop continues.
    pub fn psubscribe<F>(self, patterns: &[&str], on_message: F) -> Result<(), Error>
    where
        F: FnMut(&str, &[u8]) -> ControlFlow<()>,
    {
        struct Ctx<F> {
            on_message: F,
            raw: *mut sys::cwist_redis_t,
            closed: bool,
        }
        unsafe extern "C" fn tramp<F>(
            channel: *const c_char,
            payload: *const c_char,
            payload_len: usize,
            ctx: *mut c_void,
        ) where
            F: FnMut(&str, &[u8]) -> ControlFlow<()>,
        {
            if channel.is_null() || ctx.is_null() {
                return;
            }
            // SAFETY: ctx is the `Ctx<F>` of the running psubscribe call;
            // `channel` is a valid C string and `payload` holds `payload_len`
            // bytes for the duration of this callback.
            let (ctx, channel, payload) = unsafe {
                (
                    &mut *ctx.cast::<Ctx<F>>(),
                    CStr::from_ptr(channel).to_string_lossy(),
                    bytes(payload, payload_len),
                )
            };
            if ctx.closed {
                return;
            }
            let mut stop = false;
            crate::support::catch_leak(|| stop = (ctx.on_message)(&channel, payload).is_break());
            if stop {
                ctx.closed = true;
                // SAFETY: closing from the psubscribe callback is supported:
                // the loop ends after this callback and frees the handle.
                unsafe { sys::cwist_redis_close(ctx.raw) };
            }
        }
        if patterns.is_empty() {
            return Err(Error::Call("cwist_redis_psubscribe"));
        }
        let names = patterns
            .iter()
            .map(|p| cstr(p, "pattern"))
            .collect::<Result<Vec<_>, _>>()?;
        let mut ptrs: Vec<*const c_char> = names.iter().map(|n| n.as_ptr()).collect();
        let mut ctx = Ctx {
            on_message,
            raw: self.raw.as_ptr(),
            closed: false,
        };
        // SAFETY: the connection is live and owned; the pattern array and its
        // strings live for the call, and the callback runs only inside it.
        let err = unsafe {
            sys::cwist_redis_psubscribe(
                self.raw.as_ptr(),
                ptrs.as_mut_ptr(),
                ptrs.len(),
                Some(tramp::<F>),
                (&mut ctx as *mut Ctx<F>).cast(),
            )
        };
        if ctx.closed {
            // The callback closed the connection and the loop freed the
            // handle: nothing is left for Drop.
            std::mem::forget(self);
        }
        ok(err, "cwist_redis_psubscribe")
    }
}

impl Drop for Redis {
    fn drop(&mut self) {
        // SAFETY: the connection is live, owned by this value and not in
        // use (every method borrows it).
        unsafe { sys::cwist_redis_close(self.raw.as_ptr()) };
    }
}

/// A pool of Redis connections, destroyed on drop. `Send + Sync`: the
/// pool hands each command its own connection under a lock.
pub struct RedisPool {
    raw: NonNull<sys::cwist_redis_pool_t>,
}

// SAFETY: the pool is mutex-protected.
unsafe impl Send for RedisPool {}
// SAFETY: as above.
unsafe impl Sync for RedisPool {}

/// # Safety
/// `raw` is NULL or a pool that stays live for `'a`.
pub(crate) unsafe fn borrowed_pool<'a>(
    raw: *mut sys::cwist_redis_pool_t,
) -> Option<Borrowed<'a, RedisPool>> {
    NonNull::new(raw).map(|raw| Borrowed::new(RedisPool { raw }))
}

impl RedisPool {
    /// Creates a pool of up to `max_conns` connections to `host:port`.
    pub fn new(host: &str, port: u16, max_conns: usize) -> Result<RedisPool, Error> {
        let host = cstr(host, "host")?;
        // SAFETY: the host is valid for the call; NULL means failure.
        NonNull::new(unsafe { sys::cwist_redis_pool_create(host.as_ptr(), port.into(), max_conns) })
            .map(|raw| RedisPool { raw })
            .ok_or(Error::Call("cwist_redis_pool_create"))
    }

    pub(crate) fn as_ptr(&self) -> *mut sys::cwist_redis_pool_t {
        self.raw.as_ptr()
    }

    /// Configures the `AUTH` password automatically applied to pooled and
    /// reconnected connections. Passing `None` or an empty string clears the
    /// stored password.
    pub fn set_auth(&self, password: Option<&str>) -> Result<(), Error> {
        let password = opt_cstr(password, "password")?;
        // SAFETY: the pool is live; the password is copied and cleansed on
        // replacement or pool destruction.
        ok(
            unsafe { sys::cwist_redis_pool_set_auth(self.raw.as_ptr(), opt_ptr(&password)) },
            "cwist_redis_pool_set_auth",
        )
    }

    /// Configures the logical database index (`SELECT`) automatically applied
    /// to pooled and reconnected connections.
    pub fn set_db(&self, db_index: u32) -> Result<(), Error> {
        let idx = c_int::try_from(db_index).map_err(|_| Error::Call("cwist_redis_pool_set_db"))?;
        // SAFETY: the pool is live.
        ok(
            unsafe { sys::cwist_redis_pool_set_db(self.raw.as_ptr(), idx) },
            "cwist_redis_pool_set_db",
        )
    }

    /// `GET key`: `None` when the key does not exist.
    pub fn get(&self, key: &str) -> Result<Option<Vec<u8>>, Error> {
        let key = cstr(key, "key")?;
        let mut out = ptr::null_mut();
        // SAFETY: the pool is live; `out` receives a string this call owns.
        let err = unsafe { sys::cwist_redis_pool_get(self.raw.as_ptr(), key.as_ptr(), &mut out) };
        // SAFETY: out is NULL or a string this call owns.
        let value = unsafe { take_text(out) };
        ok(err, "cwist_redis_pool_get")?;
        Ok(value)
    }

    /// `SET key value`.
    pub fn set(&self, key: &str, value: &str) -> Result<(), Error> {
        let (key, value) = (cstr(key, "key")?, cstr(value, "value")?);
        // SAFETY: the pool is live; the strings are valid for the call.
        ok(
            unsafe { sys::cwist_redis_pool_set(self.raw.as_ptr(), key.as_ptr(), value.as_ptr()) },
            "cwist_redis_pool_set",
        )
    }

    /// `SETEX key seconds value` (whole seconds, at least 1).
    pub fn setex(&self, key: &str, value: &str, ttl: Duration) -> Result<(), Error> {
        let (key, value) = (cstr(key, "key")?, cstr(value, "value")?);
        // SAFETY: as in set.
        ok(
            unsafe {
                sys::cwist_redis_pool_setex(
                    self.raw.as_ptr(),
                    key.as_ptr(),
                    value.as_ptr(),
                    seconds(ttl),
                )
            },
            "cwist_redis_pool_setex",
        )
    }

    /// `DEL key`.
    pub fn del(&self, key: &str) -> Result<(), Error> {
        let key = cstr(key, "key")?;
        // SAFETY: as in set.
        ok(
            unsafe { sys::cwist_redis_pool_del(self.raw.as_ptr(), key.as_ptr()) },
            "cwist_redis_pool_del",
        )
    }

    /// `PUBLISH channel message`.
    pub fn publish(&self, channel: &str, message: &str) -> Result<(), Error> {
        let (channel, message) = (cstr(channel, "channel")?, cstr(message, "message")?);
        // SAFETY: as in set.
        ok(
            unsafe {
                sys::cwist_redis_pool_publish(self.raw.as_ptr(), channel.as_ptr(), message.as_ptr())
            },
            "cwist_redis_pool_publish",
        )
    }

    /// Runs a command given as binary-safe arguments and returns a string
    /// reply, if there is one (see [`Redis::command_argv`]).
    pub fn command_argv(&self, args: &[&[u8]]) -> Result<Option<Vec<u8>>, Error> {
        let argv = Argv::new(args)?;
        let mut out: *mut c_char = ptr::null_mut();
        let mut out_len = 0usize;
        // SAFETY: the pool is live; the argument arrays hold args.len()
        // entries; `out` receives a buffer this call owns.
        let err = unsafe {
            sys::cwist_redis_pool_command_argv(
                self.raw.as_ptr(),
                args.len(),
                argv.ptrs.as_ptr(),
                argv.lens.as_ptr(),
                &mut out,
                &mut out_len,
            )
        };
        let buf = CBuf::new(out.cast(), sys::cwist_free);
        ok(err, "cwist_redis_pool_command_argv")?;
        // SAFETY: the buffer holds out_len bytes until the guard drops.
        Ok(buf.map(|b| unsafe { bytes(b.as_ptr().cast(), out_len) }.to_vec()))
    }

    /// Runs a command under one deadline that covers waiting for a
    /// connection, reconnecting, sending and reading the whole reply, and
    /// returns the reply tree. A Redis error reply to the command itself
    /// fails the call here ([`RedisReply::Error`] appears only inside
    /// arrays). A zero timeout is rejected.
    pub fn command_reply(&self, args: &[&[u8]], timeout: Duration) -> Result<RedisReply, Error> {
        let argv = Argv::new(args)?;
        let timeout = c_uint::try_from(timeout.as_millis()).unwrap_or(c_uint::MAX);
        let mut reply = ptr::null_mut();
        // SAFETY: as in command_argv; `reply` receives a tree this call
        // owns.
        let err = unsafe {
            sys::cwist_redis_pool_command_argv_reply_timeout(
                self.raw.as_ptr(),
                args.len(),
                argv.ptrs.as_ptr(),
                argv.lens.as_ptr(),
                timeout,
                &mut reply,
            )
        };
        // SAFETY: reply is NULL or a tree this call owns.
        let reply = unsafe { RedisReply::take(reply) };
        ok(err, "cwist_redis_pool_command_argv_reply_timeout")?;
        reply.ok_or(Error::Call("cwist_redis_pool_command_argv_reply_timeout"))
    }
}

impl Drop for RedisPool {
    fn drop(&mut self) {
        // SAFETY: the pool is live and owned by this value.
        unsafe { sys::cwist_redis_pool_destroy(self.raw.as_ptr()) };
    }
}
