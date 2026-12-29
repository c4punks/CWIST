//! Clients and connection pools for PostgreSQL and for MySQL/MariaDB servers.
//!
//! Both have the same shape: `exec` for statements without rows,
//! `query_params` for parameterized statements with rows returned as JSON,
//! explicit transactions, health pings, and thread-safe connection pools.

use crate::support::{check, cstr, opt_cstr, opt_ptr, take_json, timeout_ms};
use crate::Error;
use cwist_sys as sys;
use std::ffi::CStr;
use std::mem::ManuallyDrop;
use std::os::raw::{c_char, c_int};
use std::ptr::{self, NonNull};
use std::time::Duration;

macro_rules! sql_client {
    (
        $(#[$doc:meta])*
        $name:ident, $raw:ty, $placeholders:literal,
        $connect:path, $disconnect:path, $is_connected:path, $ping:path, $exec:path,
        $exec_params:path, $begin:path, $commit:path, $rollback:path, $last_error:path
    ) => {
        $(#[$doc])*
        pub struct $name {
            raw: NonNull<$raw>,
        }

        // SAFETY: the connection has no thread affinity; `&mut self` keeps
        // its use exclusive.
        unsafe impl Send for $name {}

        impl $name {
            /// Connects with a key/value connection string or a URI.
            /// Fails when the string is invalid or the server cannot be
            /// reached.
            pub fn connect(conninfo: &str) -> Result<$name, Error> {
                let conninfo = cstr(conninfo, "connection string")?;
                // SAFETY: the string is valid for the call; NULL means
                // failure.
                NonNull::new(unsafe { $connect(conninfo.as_ptr()) })
                    .map(|raw| $name { raw })
                    .ok_or(Error::Call(stringify!($connect)))
            }

            /// Creates a non-owning view of a leased pooled connection.
            /// Wrap in `ManuallyDrop` so `Drop` never calls `$disconnect`.
            ///
            /// # Safety
            /// `raw` must be a live handle leased from a pool for as long as
            /// the view is used.
            unsafe fn view(raw: NonNull<$raw>) -> $name {
                $name { raw }
            }

            fn raw_ptr(&self) -> *mut $raw {
                self.raw.as_ptr()
            }

            /// Whether the connection is open and usable.
            pub fn is_connected(&mut self) -> bool {
                // SAFETY: the connection is live and exclusively borrowed
                // (as in every method below).
                unsafe { $is_connected(self.raw.as_ptr()) }
            }

            /// Actively checks whether the server responds cleanly on this
            /// connection.
            pub fn ping(&mut self) -> bool {
                // SAFETY: see is_connected.
                unsafe { $ping(self.raw.as_ptr()) }
            }

            /// Runs a statement that returns no rows. The SQL is passed
            /// verbatim.
            pub fn exec(&mut self, sql: &str) -> Result<(), Error> {
                let sql = cstr(sql, "SQL statement")?;
                // SAFETY: see is_connected; the SQL is valid for the call.
                check(
                    unsafe { $exec(self.raw.as_ptr(), sql.as_ptr()) },
                    stringify!($exec),
                )
            }

            #[doc = concat!(
                "Runs a statement with ", $placeholders, " placeholders bound to `params`, \
                 which the server never parses as SQL. `None` binds SQL `NULL`; `Some(s)` \
                 binds `s` as text. Returns the rows as a JSON array of objects that map \
                 column names to values."
            )]
            pub fn query_params(
                &mut self,
                sql: &str,
                params: &[Option<&str>],
            ) -> Result<String, Error> {
                let sql = cstr(sql, "SQL statement")?;
                let values = params
                    .iter()
                    .map(|p| opt_cstr(*p, "SQL parameter"))
                    .collect::<Result<Vec<_>, _>>()?;
                let ptrs: Vec<*const c_char> = values.iter().map(opt_ptr).collect();
                let count =
                    c_int::try_from(ptrs.len()).map_err(|_| Error::Call(stringify!($exec_params)))?;
                let mut rows = ptr::null_mut();
                // SAFETY: see is_connected; the parameter array holds
                // `count` optional C strings (NULL binds SQL NULL); `rows`
                // receives a tree this call owns.
                let err = unsafe {
                    $exec_params(
                        self.raw.as_ptr(),
                        sql.as_ptr(),
                        count,
                        if ptrs.is_empty() { ptr::null() } else { ptrs.as_ptr() },
                        &mut rows,
                    )
                };
                // SAFETY: rows is NULL or a new tree nothing else owns.
                let json = unsafe { take_json(rows) };
                check(err, stringify!($exec_params))?;
                Ok(json.unwrap_or_else(|| "[]".to_owned()))
            }

            /// Begins a transaction.
            pub fn begin(&mut self) -> Result<(), Error> {
                // SAFETY: see is_connected.
                check(unsafe { $begin(self.raw.as_ptr()) }, stringify!($begin))
            }

            /// Commits the current transaction.
            pub fn commit(&mut self) -> Result<(), Error> {
                // SAFETY: see is_connected.
                check(unsafe { $commit(self.raw.as_ptr()) }, stringify!($commit))
            }

            /// Rolls the current transaction back.
            pub fn rollback(&mut self) -> Result<(), Error> {
                // SAFETY: see is_connected.
                check(unsafe { $rollback(self.raw.as_ptr()) }, stringify!($rollback))
            }

            /// The last error message of the server or client library;
            /// empty when there is none.
            pub fn last_error(&mut self) -> String {
                // SAFETY: see is_connected; the string is owned by the
                // connection and copied before the borrow ends.
                let message = unsafe { $last_error(self.raw.as_ptr()) };
                if message.is_null() {
                    return String::new();
                }
                // SAFETY: a non-NULL result is a C string.
                unsafe { CStr::from_ptr(message) }.to_string_lossy().into_owned()
            }
        }

        impl Drop for $name {
            fn drop(&mut self) {
                // SAFETY: the connection is live and owned by this value.
                unsafe { $disconnect(self.raw.as_ptr()) };
            }
        }
    };
}

macro_rules! sql_pool {
    (
        $(#[$pool_doc:meta])*
        $pool_name:ident,
        $(#[$guard_doc:meta])*
        $guard_name:ident,
        $client:ident,
        $raw_pool:ty,
        $placeholders:literal,
        $create:path, $destroy:path, $acquire:path, $release:path,
        $pool_exec:path, $pool_exec_params:path
    ) => {
        $(#[$pool_doc])*
        pub struct $pool_name {
            raw: NonNull<$raw_pool>,
        }

        // SAFETY: every pool operation takes the pool's internal mutex.
        unsafe impl Send for $pool_name {}
        // SAFETY: as above.
        unsafe impl Sync for $pool_name {}

        impl $pool_name {
            /// Creates a pool of `size` (at least 1) connections using
            /// `conninfo`.
            pub fn new(conninfo: &str, size: usize) -> Result<$pool_name, Error> {
                let conninfo = cstr(conninfo, "connection string")?;
                // SAFETY: conninfo is valid for the call; NULL means failure.
                NonNull::new(unsafe { $create(conninfo.as_ptr(), size) })
                    .map(|raw| $pool_name { raw })
                    .ok_or(Error::Call(stringify!($create)))
            }

            /// Acquires a connection from the pool, blocking until one is
            /// available. Returns `None` on error or shutdown. The connection
            /// is returned to the pool when the guard is dropped.
            pub fn acquire(&self) -> Option<$guard_name<'_>> {
                // SAFETY: the pool is live.
                NonNull::new(unsafe { $acquire(self.raw.as_ptr()) }).map(|raw| $guard_name {
                    pool: self,
                    // SAFETY: the connection is leased to this guard until
                    // released in Drop; `ManuallyDrop` ensures disconnect is
                    // never called.
                    conn: ManuallyDrop::new(unsafe { $client::view(raw) }),
                })
            }

            /// Executes a raw SQL statement on a pooled connection.
            pub fn exec(&self, sql: &str) -> Result<(), Error> {
                let sql = cstr(sql, "SQL statement")?;
                // SAFETY: the pool is live; sql is valid for the call.
                check(
                    unsafe { $pool_exec(self.raw.as_ptr(), sql.as_ptr()) },
                    stringify!($pool_exec),
                )
            }

            #[doc = concat!(
                "Runs a statement with ", $placeholders, " placeholders bound to `params` \
                 on a pooled connection. `None` binds SQL `NULL`; `Some(s)` binds `s` as \
                 text. Returns the rows as a JSON array of objects."
            )]
            pub fn query_params(
                &self,
                sql: &str,
                params: &[Option<&str>],
            ) -> Result<String, Error> {
                let sql = cstr(sql, "SQL statement")?;
                let values = params
                    .iter()
                    .map(|p| opt_cstr(*p, "SQL parameter"))
                    .collect::<Result<Vec<_>, _>>()?;
                let ptrs: Vec<*const c_char> = values.iter().map(opt_ptr).collect();
                let count = c_int::try_from(ptrs.len())
                    .map_err(|_| Error::Call(stringify!($pool_exec_params)))?;
                let mut rows = ptr::null_mut();
                // SAFETY: the pool is live; the parameter array holds `count`
                // optional C strings (NULL binds SQL NULL); `rows` receives a
                // tree this call owns.
                let err = unsafe {
                    $pool_exec_params(
                        self.raw.as_ptr(),
                        sql.as_ptr(),
                        count,
                        if ptrs.is_empty() { ptr::null() } else { ptrs.as_ptr() },
                        &mut rows,
                    )
                };
                // SAFETY: rows is NULL or a new tree nothing else owns.
                let json = unsafe { take_json(rows) };
                check(err, stringify!($pool_exec_params))?;
                Ok(json.unwrap_or_else(|| "[]".to_owned()))
            }
        }

        impl Drop for $pool_name {
            fn drop(&mut self) {
                // SAFETY: the pool is live and owned by this value; every
                // guard borrows the pool and has already been dropped.
                unsafe { $destroy(self.raw.as_ptr()) };
            }
        }

        $(#[$guard_doc])*
        pub struct $guard_name<'p> {
            pool: &'p $pool_name,
            conn: ManuallyDrop<$client>,
        }

        // The client stays private: a `&mut` to it would let `std::mem::swap`
        // put another pool's connection behind this guard, and neither pool
        // would get its connection back.
        impl $guard_name<'_> {
            /// Whether the connection is open and usable.
            pub fn is_connected(&mut self) -> bool {
                self.conn.is_connected()
            }

            /// Actively checks whether the server responds cleanly on this
            /// connection.
            pub fn ping(&mut self) -> bool {
                self.conn.ping()
            }

            /// Runs a statement that returns no rows. The SQL is passed
            /// verbatim.
            pub fn exec(&mut self, sql: &str) -> Result<(), Error> {
                self.conn.exec(sql)
            }

            #[doc = concat!(
                "Runs a statement with ", $placeholders, " placeholders bound to `params`, \
                 which the server never parses as SQL. `None` binds SQL `NULL`; `Some(s)` \
                 binds `s` as text. Returns the rows as a JSON array of objects that map \
                 column names to values."
            )]
            pub fn query_params(
                &mut self,
                sql: &str,
                params: &[Option<&str>],
            ) -> Result<String, Error> {
                self.conn.query_params(sql, params)
            }

            /// Begins a transaction.
            pub fn begin(&mut self) -> Result<(), Error> {
                self.conn.begin()
            }

            /// Commits the current transaction.
            pub fn commit(&mut self) -> Result<(), Error> {
                self.conn.commit()
            }

            /// Rolls the current transaction back.
            pub fn rollback(&mut self) -> Result<(), Error> {
                self.conn.rollback()
            }

            /// The last error message of the server or client library;
            /// empty when there is none.
            pub fn last_error(&mut self) -> String {
                self.conn.last_error()
            }
        }

        impl Drop for $guard_name<'_> {
            fn drop(&mut self) {
                // SAFETY: the connection came from this pool and is released
                // back to it exactly once.
                unsafe { $release(self.pool.raw.as_ptr(), self.conn.raw_ptr()) };
            }
        }
    };
}

sql_client!(
    /// A PostgreSQL connection, closed on drop. `Send`, not `Sync`.
    ///
    /// Connecting has a 5 s deadline and each query 30 s by default (see
    /// [`Postgres::set_timeout`]); a transport failure closes the connection.
    Postgres,
    sys::cwist_pg_t,
    "`$1`, `$2`, ...",
    sys::cwist_pg_connect,
    sys::cwist_pg_disconnect,
    sys::cwist_pg_is_connected,
    sys::cwist_pg_ping,
    sys::cwist_pg_exec,
    sys::cwist_pg_exec_params,
    sys::cwist_pg_begin,
    sys::cwist_pg_commit,
    sys::cwist_pg_rollback,
    sys::cwist_pg_last_error
);

impl Postgres {
    /// Configures the per-query timeout, rounded up to a whole millisecond.
    /// Passing [`Duration::ZERO`] restores the default 30 s timeout.
    pub fn set_timeout(&mut self, timeout: Duration) {
        let ms = timeout_ms(timeout, c_int::MAX);
        // SAFETY: the connection is live and exclusively borrowed.
        unsafe { sys::cwist_pg_set_timeout_ms(self.raw.as_ptr(), ms) };
    }
}

sql_pool!(
    /// A thread-safe pool of PostgreSQL connections, destroyed on drop.
    /// `Send + Sync`.
    PgPool,
    /// A PostgreSQL connection leased from a [`PgPool`], returned to the pool
    /// on drop.
    ///
    /// It has the methods of [`Postgres`] but does not dereference to it, so
    /// the connection cannot be moved out of the guard:
    ///
    /// ```compile_fail,E0614
    /// fn swap(a: &mut cwist::PgPoolGuard<'_>, b: &mut cwist::PgPoolGuard<'_>) {
    ///     std::mem::swap(&mut **a, &mut **b);
    /// }
    /// ```
    ///
    /// Swapping whole guards is fine, because each one keeps its own pool:
    ///
    /// ```
    /// fn swap<'p>(a: &mut cwist::PgPoolGuard<'p>, b: &mut cwist::PgPoolGuard<'p>) {
    ///     std::mem::swap(a, b);
    /// }
    /// ```
    PgPoolGuard,
    Postgres,
    sys::cwist_pg_pool_t,
    "`$1`, `$2`, ...",
    sys::cwist_pg_pool_create,
    sys::cwist_pg_pool_destroy,
    sys::cwist_pg_pool_acquire,
    sys::cwist_pg_pool_release,
    sys::cwist_pg_pool_exec,
    sys::cwist_pg_pool_exec_params
);

impl PgPoolGuard<'_> {
    /// Configures the per-query timeout, as [`Postgres::set_timeout`] does.
    pub fn set_timeout(&mut self, timeout: Duration) {
        self.conn.set_timeout(timeout);
    }
}

sql_client!(
    /// A MySQL or MariaDB connection, closed on drop. `Send`, not `Sync`.
    MySql,
    sys::cwist_mysql_t,
    "`?`",
    sys::cwist_mysql_connect,
    sys::cwist_mysql_disconnect,
    sys::cwist_mysql_is_connected,
    sys::cwist_mysql_ping,
    sys::cwist_mysql_exec,
    sys::cwist_mysql_exec_params,
    sys::cwist_mysql_begin,
    sys::cwist_mysql_commit,
    sys::cwist_mysql_rollback,
    sys::cwist_mysql_last_error
);

sql_pool!(
    /// A thread-safe pool of MySQL/MariaDB connections, destroyed on drop.
    /// `Send + Sync`.
    MySqlPool,
    /// A MySQL/MariaDB connection leased from a [`MySqlPool`], returned to the
    /// pool on drop.
    ///
    /// It has the methods of [`MySql`] but does not dereference to it, so
    /// the connection cannot be moved out of the guard:
    ///
    /// ```compile_fail,E0614
    /// fn swap(a: &mut cwist::MySqlPoolGuard<'_>, b: &mut cwist::MySqlPoolGuard<'_>) {
    ///     std::mem::swap(&mut **a, &mut **b);
    /// }
    /// ```
    ///
    /// Swapping whole guards is fine, because each one keeps its own pool:
    ///
    /// ```
    /// fn swap<'p>(a: &mut cwist::MySqlPoolGuard<'p>, b: &mut cwist::MySqlPoolGuard<'p>) {
    ///     std::mem::swap(a, b);
    /// }
    /// ```
    MySqlPoolGuard,
    MySql,
    sys::cwist_mysql_pool_t,
    "`?`",
    sys::cwist_mysql_pool_create,
    sys::cwist_mysql_pool_destroy,
    sys::cwist_mysql_pool_acquire,
    sys::cwist_mysql_pool_release,
    sys::cwist_mysql_pool_exec,
    sys::cwist_mysql_pool_exec_params
);
