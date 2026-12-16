//! Clients for PostgreSQL and for MySQL/MariaDB servers.
//!
//! Both have the same shape: `exec` for statements without rows,
//! `query_params` for parameterized statements with rows returned as JSON,
//! and explicit transactions.

use crate::support::{check, cstr, take_json};
use crate::Error;
use cwist_sys as sys;
use std::ffi::CStr;
use std::os::raw::{c_char, c_int};
use std::ptr::{self, NonNull};

macro_rules! sql_client {
    (
        $(#[$doc:meta])*
        $name:ident, $raw:ty, $placeholders:literal,
        $connect:path, $disconnect:path, $is_connected:path, $exec:path,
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

            /// Whether the connection is open and usable.
            pub fn is_connected(&mut self) -> bool {
                // SAFETY: the connection is live and exclusively borrowed
                // (as in every method below).
                unsafe { $is_connected(self.raw.as_ptr()) }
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
                 which the server never parses as SQL. Returns the rows as a JSON array of \
                 objects that map column names to string values."
            )]
            pub fn query_params(&mut self, sql: &str, params: &[&str]) -> Result<String, Error> {
                let sql = cstr(sql, "SQL statement")?;
                let values = params
                    .iter()
                    .map(|p| cstr(p, "SQL parameter"))
                    .collect::<Result<Vec<_>, _>>()?;
                let ptrs: Vec<*const c_char> = values.iter().map(|v| v.as_ptr()).collect();
                let count =
                    c_int::try_from(ptrs.len()).map_err(|_| Error::Call(stringify!($exec_params)))?;
                let mut rows = ptr::null_mut();
                // SAFETY: see is_connected; the parameter array holds
                // `count` C strings; `rows` receives a tree this call owns.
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

sql_client!(
    /// A PostgreSQL connection, closed on drop. `Send`, not `Sync`.
    ///
    /// Connecting has a 5 s deadline and each query 30 s; a transport
    /// failure closes the connection.
    Postgres,
    sys::cwist_pg_t,
    "`$1`, `$2`, ...",
    sys::cwist_pg_connect,
    sys::cwist_pg_disconnect,
    sys::cwist_pg_is_connected,
    sys::cwist_pg_exec,
    sys::cwist_pg_exec_params,
    sys::cwist_pg_begin,
    sys::cwist_pg_commit,
    sys::cwist_pg_rollback,
    sys::cwist_pg_last_error
);

sql_client!(
    /// A MySQL or MariaDB connection, closed on drop. `Send`, not `Sync`.
    MySql,
    sys::cwist_mysql_t,
    "`?`",
    sys::cwist_mysql_connect,
    sys::cwist_mysql_disconnect,
    sys::cwist_mysql_is_connected,
    sys::cwist_mysql_exec,
    sys::cwist_mysql_exec_params,
    sys::cwist_mysql_begin,
    sys::cwist_mysql_commit,
    sys::cwist_mysql_rollback,
    sys::cwist_mysql_last_error
);
