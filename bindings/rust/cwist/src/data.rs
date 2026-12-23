//! SQLite beyond a single connection: the connection pool, the handles an
//! [`App`] owns, schema migrations, the in-memory NukeDB mirror, sealed
//! database images and the one-shot database sync.

use crate::db::Db;
use crate::http::Request;
use crate::scheduler::Scheduler;
use crate::support::{bytes, check, cstr, opt_cstr, opt_ptr, rc, take_json, Borrowed, CBuf};
use crate::{App, Error};
use cwist_sys as sys;
use std::ffi::c_void;
use std::mem::ManuallyDrop;
use std::ops::Deref;
use std::os::raw::c_int;
use std::ptr::{self, NonNull};
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::Duration;

fn millis(d: Duration) -> c_int {
    c_int::try_from(d.as_millis()).unwrap_or(c_int::MAX)
}

// ---------------------------------------------------------------------
// Connection pool
// ---------------------------------------------------------------------

/// A pool of SQLite connections to one database, destroyed on drop.
///
/// `Send + Sync`: the pool is mutex-protected, so handlers on different
/// threads can share it (for example in an `Arc`) and each take a
/// connection with [`DbPool::acquire`].
pub struct DbPool {
    raw: NonNull<sys::cwist_db_pool_t>,
}

// SAFETY: every pool operation takes the pool's mutex.
unsafe impl Send for DbPool {}
// SAFETY: as above.
unsafe impl Sync for DbPool {}

impl DbPool {
    /// Opens up to `max_conns` (at least 1) connections to the database at
    /// `path`.
    pub fn new(path: &str, max_conns: usize) -> Result<DbPool, Error> {
        let path = cstr(path, "database path")?;
        // SAFETY: the path is valid for the call; NULL means failure.
        NonNull::new(unsafe { sys::cwist_db_pool_create(path.as_ptr(), max_conns) })
            .map(|raw| DbPool { raw })
            .ok_or(Error::Database)
    }

    /// # Safety
    /// `raw` is a live pool for as long as the view is used; the view must
    /// not be dropped (wrap it in [`Borrowed`]).
    pub(crate) unsafe fn view(raw: NonNull<sys::cwist_db_pool_t>) -> DbPool {
        DbPool { raw }
    }

    fn lease(&self, raw: *mut sys::cwist_db) -> Option<PooledDb<'_>> {
        NonNull::new(raw).map(|raw| PooledDb {
            pool: self,
            // SAFETY: the connection is leased to this guard until it is
            // released in Drop; the view is never dropped.
            db: ManuallyDrop::new(unsafe { Db::view(raw) }),
        })
    }

    /// Takes a connection, waiting until one is free. `None` when the pool
    /// is shutting down.
    pub fn acquire(&self) -> Option<PooledDb<'_>> {
        // SAFETY: the pool is live.
        self.lease(unsafe { sys::cwist_db_pool_acquire(self.raw.as_ptr()) })
    }

    /// As [`DbPool::acquire`], waiting at most `timeout`.
    pub fn acquire_timeout(&self, timeout: Duration) -> Option<PooledDb<'_>> {
        // SAFETY: the pool is live.
        self.lease(unsafe {
            sys::cwist_db_pool_acquire_timeout(self.raw.as_ptr(), millis(timeout))
        })
    }

    /// Runs a statement without rows on a pooled connection. The SQL is
    /// passed verbatim.
    pub fn exec(&self, sql: &str) -> Result<(), Error> {
        let sql = cstr(sql, "SQL statement")?;
        // SAFETY: the pool is live; the SQL is valid for the call.
        if crate::http::consume(unsafe { sys::cwist_db_pool_exec(self.raw.as_ptr(), sql.as_ptr()) })
        {
            Ok(())
        } else {
            Err(Error::Database)
        }
    }

    /// Runs a query on a pooled connection and returns the rows as a JSON
    /// array of objects. The SQL is passed verbatim.
    pub fn query(&self, sql: &str) -> Result<String, Error> {
        let sql = cstr(sql, "SQL statement")?;
        let mut result = ptr::null_mut();
        // SAFETY: the pool is live; result receives a tree this call owns.
        let err = unsafe { sys::cwist_db_pool_query(self.raw.as_ptr(), sql.as_ptr(), &mut result) };
        // SAFETY: result is NULL or a new tree nothing else owns.
        let json = unsafe { take_json(result) };
        if !crate::http::consume(err) {
            return Err(Error::Database);
        }
        json.ok_or(Error::Database)
    }

    /// Runs a parameterized non-query statement on a pooled connection.
    /// `None` binds SQL `NULL`; `Some(s)` binds `s` as UTF-8 text.
    pub fn exec_params(&self, sql: &str, params: &[Option<&str>]) -> Result<(), Error> {
        let sql = cstr(sql, "SQL statement")?;
        let owned = params
            .iter()
            .map(|p| opt_cstr(*p, "SQL parameter"))
            .collect::<Result<Vec<_>, _>>()?;
        let ptrs: Vec<*const std::os::raw::c_char> = owned.iter().map(opt_ptr).collect();
        let count = c_int::try_from(ptrs.len()).map_err(|_| Error::Database)?;
        // SAFETY: the pool is live; sql and all parameter strings outlive the call.
        let err = unsafe {
            sys::cwist_db_pool_exec_params(
                self.raw.as_ptr(),
                sql.as_ptr(),
                count,
                if ptrs.is_empty() {
                    ptr::null()
                } else {
                    ptrs.as_ptr()
                },
            )
        };
        if crate::http::consume(err) {
            Ok(())
        } else {
            Err(Error::Database)
        }
    }

    /// Runs a parameterized query on a pooled connection and returns the rows
    /// as a JSON array of objects. `None` binds SQL `NULL`; `Some(s)` binds
    /// `s` as UTF-8 text.
    pub fn query_params(&self, sql: &str, params: &[Option<&str>]) -> Result<String, Error> {
        let sql = cstr(sql, "SQL statement")?;
        let owned = params
            .iter()
            .map(|p| opt_cstr(*p, "SQL parameter"))
            .collect::<Result<Vec<_>, _>>()?;
        let ptrs: Vec<*const std::os::raw::c_char> = owned.iter().map(opt_ptr).collect();
        let count = c_int::try_from(ptrs.len()).map_err(|_| Error::Database)?;
        let mut result = ptr::null_mut();
        // SAFETY: the pool is live; sql and all parameter strings outlive the
        // call; result receives a tree this call owns.
        let err = unsafe {
            sys::cwist_db_pool_query_params(
                self.raw.as_ptr(),
                sql.as_ptr(),
                count,
                if ptrs.is_empty() {
                    ptr::null()
                } else {
                    ptrs.as_ptr()
                },
                &mut result,
            )
        };
        // SAFETY: result is NULL or a new tree nothing else owns.
        let json = unsafe { take_json(result) };
        if !crate::http::consume(err) {
            return Err(Error::Database);
        }
        json.ok_or(Error::Database)
    }

    /// The number of connections currently taken.
    pub fn in_use(&self) -> usize {
        // SAFETY: the pool is live.
        unsafe { sys::cwist_db_pool_in_use(self.raw.as_ptr()) }
    }

    /// Destroys the pool, waiting at most `timeout` for taken connections
    /// to come back. On a timeout the pool is returned: it accepts no new
    /// acquisitions and can be closed again later.
    ///
    /// A [`PooledDb`] borrows the pool, so none can be outstanding here
    /// and the call normally succeeds at once.
    pub fn close_timeout(self, timeout: Duration) -> Result<(), DbPool> {
        // SAFETY: the pool is live and owned by self.
        if unsafe { sys::cwist_db_pool_destroy_timeout(self.raw.as_ptr(), millis(timeout)) } {
            std::mem::forget(self);
            Ok(())
        } else {
            Err(self)
        }
    }
}

impl Drop for DbPool {
    fn drop(&mut self) {
        // SAFETY: the pool is live and owned by this value; every lease
        // borrowed it and has been returned.
        unsafe { sys::cwist_db_pool_destroy(self.raw.as_ptr()) };
    }
}

/// A connection taken from a [`DbPool`], returned to it on drop. It
/// dereferences to [`Db`].
pub struct PooledDb<'p> {
    pool: &'p DbPool,
    db: ManuallyDrop<Db>,
}

impl Deref for PooledDb<'_> {
    type Target = Db;
    fn deref(&self) -> &Db {
        &self.db
    }
}

impl Drop for PooledDb<'_> {
    fn drop(&mut self) {
        // SAFETY: the connection came from this pool and is returned once.
        unsafe { sys::cwist_db_pool_release(self.pool.raw.as_ptr(), self.db.raw_ptr()) };
    }
}

// ---------------------------------------------------------------------
// Handles owned by an App
// ---------------------------------------------------------------------

/// A relational database server detected on a local port.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[allow(missing_docs)]
pub enum RdbmsProvider {
    Postgres,
    MySql,
    MariaDb,
    Oracle,
    MsSql,
}

impl RdbmsProvider {
    fn to_sys(self) -> sys::cwist_rdbms_provider_t {
        match self {
            RdbmsProvider::Postgres => sys::CWIST_RDBMS_POSTGRES,
            RdbmsProvider::MySql => sys::CWIST_RDBMS_MYSQL,
            RdbmsProvider::MariaDb => sys::CWIST_RDBMS_MARIADB,
            RdbmsProvider::Oracle => sys::CWIST_RDBMS_ORACLE,
            RdbmsProvider::MsSql => sys::CWIST_RDBMS_MSSQL,
        }
    }

    /// Connects to `127.0.0.1:port` and detects the database server by its
    /// wire protocol. `None` when nothing recognizable answers.
    pub fn probe_port(port: u16) -> Option<RdbmsProvider> {
        // SAFETY: no pointer arguments.
        match unsafe { sys::cwist_rdbms_probe_port(port.into()) } {
            sys::CWIST_RDBMS_POSTGRES => Some(RdbmsProvider::Postgres),
            sys::CWIST_RDBMS_MYSQL => Some(RdbmsProvider::MySql),
            sys::CWIST_RDBMS_MARIADB => Some(RdbmsProvider::MariaDb),
            sys::CWIST_RDBMS_ORACLE => Some(RdbmsProvider::Oracle),
            sys::CWIST_RDBMS_MSSQL => Some(RdbmsProvider::MsSql),
            _ => None,
        }
    }

    /// The display name (`"PostgreSQL"`, `"MySQL"`, ...).
    pub fn name(self) -> &'static str {
        // SAFETY: the function returns a static string for every value.
        unsafe { crate::http::c_str(sys::cwist_rdbms_provider_name(self.to_sys())) }.unwrap_or("")
    }
}

impl App {
    /// Opens the SQLite database at `path` as the app's shared database
    /// (sessions, the response cache and [`Request::db`] use it).
    pub fn use_db(&mut self, path: &str) -> Result<(), Error> {
        let path = cstr(path, "database path")?;
        // SAFETY: the app is live; the path is copied.
        check(
            unsafe { sys::cwist_app_use_db(self.raw.as_ptr(), path.as_ptr()) },
            "cwist_app_use_db",
        )
    }

    /// Opens a pool of up to `max_conns` SQLite connections and attaches
    /// it to the app ([`Request::db_pool`]).
    pub fn use_db_pool(&mut self, path: &str, max_conns: usize) -> Result<(), Error> {
        let path = cstr(path, "database path")?;
        // SAFETY: the app is live; the path is copied.
        check(
            unsafe { sys::cwist_app_use_db_pool(self.raw.as_ptr(), path.as_ptr(), max_conns) },
            "cwist_app_use_db_pool",
        )
    }

    /// Uses NukeDB as the app's shared database: the file at `path` is
    /// mirrored in memory and synchronized every `sync_interval` (`None`
    /// disables the background sync). With too little free memory CWIST
    /// falls back to a plain SQLite database.
    ///
    /// NukeDB is process-wide and installs SIGINT and SIGTERM handlers
    /// that flush it. The call fails while a [`Nuke`] value or another
    /// app that uses NukeDB exists; the app closes NukeDB when it is
    /// destroyed.
    pub fn use_nuke_db(
        &mut self,
        path: &str,
        sync_interval: Option<Duration>,
    ) -> Result<(), Error> {
        struct Active;
        impl Drop for Active {
            fn drop(&mut self) {
                NUKE_ACTIVE.store(false, Ordering::Release);
            }
        }
        let path = cstr(path, "database path")?;
        NUKE_ACTIVE
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .map_err(|_| Error::Call("NukeDB is already active"))?;
        let active = Active;
        // SAFETY: the app is live; the path is copied; no other Rust user
        // of the NukeDB globals exists.
        check(
            unsafe {
                sys::cwist_app_use_nuke_db(
                    self.raw.as_ptr(),
                    path.as_ptr(),
                    sync_interval.map_or(0, millis),
                )
            },
            "cwist_app_use_nuke_db",
        )?;
        // Released after cwist_app_destroy, which closes NukeDB.
        self.keep.push(Box::new(active));
        Ok(())
    }

    /// Attaches a Redis connection pool to the app
    /// ([`Request::redis_pool`]).
    pub fn use_redis(&mut self, host: &str, port: u16, max_conns: usize) -> Result<(), Error> {
        let host = cstr(host, "host")?;
        // SAFETY: the app is live; the host is copied.
        check(
            unsafe {
                sys::cwist_app_use_redis(self.raw.as_ptr(), host.as_ptr(), port.into(), max_conns)
            },
            "cwist_app_use_redis",
        )
    }

    /// Attaches a background job scheduler with `worker_count` threads to
    /// the app ([`Request::scheduler`]).
    pub fn use_scheduler(
        &mut self,
        worker_count: usize,
        queue_capacity: usize,
    ) -> Result<(), Error> {
        // SAFETY: the app is live.
        check(
            unsafe {
                sys::cwist_app_use_scheduler(self.raw.as_ptr(), worker_count, queue_capacity)
            },
            "cwist_app_use_scheduler",
        )
    }

    /// The app's shared database, if one is configured.
    pub fn db(&self) -> Option<Borrowed<'_, Db>> {
        // SAFETY: the app is live; its database lives as long as the app,
        // which the result borrows.
        unsafe { borrowed_db(sys::cwist_app_get_db(self.raw.as_ptr())) }
    }

    /// The app's database pool, if one is configured.
    pub fn db_pool(&self) -> Option<Borrowed<'_, DbPool>> {
        // SAFETY: as in db.
        unsafe { borrowed_pool(sys::cwist_app_get_db_pool(self.raw.as_ptr())) }
    }

    /// The app's Redis pool, if one is configured.
    pub fn redis_pool(&self) -> Option<Borrowed<'_, crate::redis::RedisPool>> {
        // SAFETY: as in db.
        unsafe { crate::redis::borrowed_pool(sys::cwist_app_get_redis_pool(self.raw.as_ptr())) }
    }

    /// The app's scheduler, if one is configured.
    pub fn scheduler(&self) -> Option<Borrowed<'_, Scheduler>> {
        // SAFETY: as in db.
        unsafe { borrowed_scheduler(sys::cwist_app_get_scheduler(self.raw.as_ptr())) }
    }

    /// Probes `127.0.0.1:port` for a database server and, when one is
    /// detected, mounts the matching data runtime on the app. Returns
    /// whether a runtime was mounted.
    pub fn auto_rdbms(&mut self, port: u16) -> bool {
        // SAFETY: the app is live.
        unsafe { sys::cwist_app_auto_rdbms(self.raw.as_ptr(), port.into()) }
    }

    /// Mounts the data runtime of `provider` at `127.0.0.1:port` without
    /// probing. Returns whether it was mounted.
    pub fn mount_rdbms(&mut self, provider: RdbmsProvider, port: u16) -> bool {
        // SAFETY: the app is live.
        unsafe { sys::cwist_rdbms_mount_runtime(self.raw.as_ptr(), provider.to_sys(), port.into()) }
    }
}

/// # Safety
/// `raw` is NULL or a `cwist_db` that stays live for `'a`.
unsafe fn borrowed_db<'a>(raw: *mut sys::cwist_db) -> Option<Borrowed<'a, Db>> {
    // SAFETY: guaranteed by the caller.
    NonNull::new(raw).map(|raw| Borrowed::new(unsafe { Db::view(raw) }))
}

/// # Safety
/// `raw` is NULL or a pool that stays live for `'a`.
unsafe fn borrowed_pool<'a>(raw: *mut sys::cwist_db_pool_t) -> Option<Borrowed<'a, DbPool>> {
    // SAFETY: guaranteed by the caller.
    NonNull::new(raw).map(|raw| Borrowed::new(unsafe { DbPool::view(raw) }))
}

/// # Safety
/// `raw` is NULL or a scheduler that stays live for `'a`.
unsafe fn borrowed_scheduler<'a>(
    raw: *mut sys::cwist_scheduler_t,
) -> Option<Borrowed<'a, Scheduler>> {
    // SAFETY: guaranteed by the caller.
    NonNull::new(raw).map(|raw| Borrowed::new(unsafe { Scheduler::view(raw) }))
}

impl Request<'_> {
    fn app_ptr(&self) -> *mut sys::cwist_app {
        // SAFETY: the request is live; the result is NULL or the app
        // dispatching it.
        unsafe { sys::cwist_http_request_app(self.raw().as_ptr()) }
    }

    /// The shared database of the app serving this request
    /// ([`App::use_db`]). The connection is shared by every handler
    /// thread; SQLite serializes the calls. Use [`Request::db_pool`] for
    /// one connection per handler.
    pub fn db(&self) -> Option<Borrowed<'_, Db>> {
        // SAFETY: the request is live; the handle is the app's database,
        // which outlives the handler call.
        unsafe { borrowed_db(sys::cwist_http_request_db(self.raw().as_ptr())) }
    }

    /// The database pool of the app serving this request
    /// ([`App::use_db_pool`]).
    pub fn db_pool(&self) -> Option<Borrowed<'_, DbPool>> {
        let app = self.app_ptr();
        if app.is_null() {
            return None;
        }
        // SAFETY: the app outlives the handler call.
        unsafe { borrowed_pool(sys::cwist_app_get_db_pool(app)) }
    }

    /// The Redis pool of the app serving this request
    /// ([`App::use_redis`]).
    pub fn redis_pool(&self) -> Option<Borrowed<'_, crate::redis::RedisPool>> {
        let app = self.app_ptr();
        if app.is_null() {
            return None;
        }
        // SAFETY: the app outlives the handler call.
        unsafe { crate::redis::borrowed_pool(sys::cwist_app_get_redis_pool(app)) }
    }

    /// The scheduler of the app serving this request
    /// ([`App::use_scheduler`]).
    pub fn scheduler(&self) -> Option<Borrowed<'_, Scheduler>> {
        let app = self.app_ptr();
        if app.is_null() {
            return None;
        }
        // SAFETY: the app outlives the handler call.
        unsafe { borrowed_scheduler(sys::cwist_app_get_scheduler(app)) }
    }
}

// ---------------------------------------------------------------------
// Migrations
// ---------------------------------------------------------------------

/// One schema migration.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Migration<'a> {
    /// The version; migrations are applied in ascending order.
    pub version: i32,
    /// A name recorded in the history table.
    pub name: &'a str,
    /// The SQL that applies the migration.
    pub up_sql: &'a str,
    /// The SQL that reverts it; `None` makes the migration irreversible.
    pub down_sql: Option<&'a str>,
}

/// `Migration`s as the C array, with the strings it points at.
struct MigrationArray {
    raw: Vec<sys::cwist_migration_t>,
    _strings: Vec<std::ffi::CString>,
}

impl MigrationArray {
    fn new(migrations: &[Migration<'_>]) -> Result<MigrationArray, Error> {
        let mut strings = Vec::with_capacity(migrations.len() * 3);
        let mut raw = Vec::with_capacity(migrations.len());
        for m in migrations {
            let name = cstr(m.name, "migration name")?;
            let up = cstr(m.up_sql, "migration SQL")?;
            let down = opt_cstr(m.down_sql, "migration SQL")?;
            // The CString heap buffers do not move when the values do.
            raw.push(sys::cwist_migration_t {
                version: m.version,
                name: name.as_ptr(),
                up_sql: up.as_ptr(),
                down_sql: opt_ptr(&down),
            });
            strings.push(name);
            strings.push(up);
            strings.extend(down);
        }
        Ok(MigrationArray {
            raw,
            _strings: strings,
        })
    }

    fn count(&self) -> Result<c_int, Error> {
        c_int::try_from(self.raw.len()).map_err(|_| Error::Call("too many migrations"))
    }
}

impl Db {
    /// Applies every migration that is not in the history table yet, in
    /// ascending version order, each in its own transaction. A failing
    /// migration is rolled back and ends the run with an error.
    pub fn migrate_up(&self, migrations: &[Migration<'_>]) -> Result<(), Error> {
        let array = MigrationArray::new(migrations)?;
        // SAFETY: the connection is live; the array and its strings are
        // read for the call only.
        rc(
            unsafe { sys::cwist_migrate_up(self.conn(), array.raw.as_ptr(), array.count()?) },
            "cwist_migrate_up",
        )
    }

    /// Rolls back the newest `steps` applied migrations (0: all of them).
    /// An applied irreversible migration stops the rollback with an error.
    pub fn migrate_down(&self, migrations: &[Migration<'_>], steps: u32) -> Result<(), Error> {
        let array = MigrationArray::new(migrations)?;
        let steps = c_int::try_from(steps).unwrap_or(c_int::MAX);
        // SAFETY: as in migrate_up.
        rc(
            unsafe {
                sys::cwist_migrate_down(self.conn(), array.raw.as_ptr(), array.count()?, steps)
            },
            "cwist_migrate_down",
        )
    }

    /// The highest applied migration version; 0 when none is applied.
    pub fn migrate_version(&self) -> Result<i32, Error> {
        // SAFETY: the connection is live.
        let version = unsafe { sys::cwist_migrate_version(self.conn()) };
        if version < 0 {
            Err(Error::Call("cwist_migrate_version"))
        } else {
            Ok(version)
        }
    }
}

// ---------------------------------------------------------------------
// NukeDB
// ---------------------------------------------------------------------

static NUKE_ACTIVE: AtomicBool = AtomicBool::new(false);

/// Why [`Nuke::init`] failed.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NukeError {
    /// A `Nuke` value already exists in this process.
    AlreadyActive,
    /// Not enough free memory for the in-memory mirror.
    LowMemory,
    /// The path contains a NUL byte.
    InteriorNul,
    /// Any other failure (the file cannot be opened, ...).
    Failed,
}

impl std::fmt::Display for NukeError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str(match self {
            NukeError::AlreadyActive => "NukeDB is already active in this process",
            NukeError::LowMemory => "not enough memory for the NukeDB mirror",
            NukeError::InteriorNul => "the database path contains a NUL byte",
            NukeError::Failed => "NukeDB could not be initialized",
        })
    }
}

impl std::error::Error for NukeError {}

/// NukeDB: a disk-backed SQLite database with an in-memory mirror. The
/// state is process-wide, so one `Nuke` exists at a time; dropping it does
/// a final sync and closes the database.
///
/// [`Nuke::init`] installs SIGINT and SIGTERM handlers that flush the
/// database before the process exits, and starts the background sync
/// thread. Neither `Send` nor `Sync`.
pub struct Nuke {
    /// The `cwist_db` view of NukeDB's stable SQLite handle.
    handle: Box<sys::cwist_db>,
}

impl Nuke {
    /// Opens (or creates) the database file at `path`, loads it into
    /// memory and synchronizes every `sync_interval` (`None`: only on
    /// [`Nuke::sync`] and at close).
    pub fn init(path: &str, sync_interval: Option<Duration>) -> Result<Nuke, NukeError> {
        let path = cstr(path, "database path").map_err(|_| NukeError::InteriorNul)?;
        NUKE_ACTIVE
            .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
            .map_err(|_| NukeError::AlreadyActive)?;
        // SAFETY: the path is valid for the call and this is the only
        // Rust user of the NukeDB globals.
        let code = unsafe { sys::cwist_nuke_init(path.as_ptr(), sync_interval.map_or(0, millis)) };
        // SAFETY: after a successful init the handle is non-NULL.
        let conn = unsafe { sys::cwist_nuke_get_db() };
        if code != sys::CWIST_NUKE_OK as c_int || conn.is_null() {
            if code == sys::CWIST_NUKE_OK as c_int {
                // SAFETY: init succeeded, so there is state to close.
                unsafe { sys::cwist_nuke_close() };
            }
            NUKE_ACTIVE.store(false, Ordering::Release);
            return Err(if code == sys::CWIST_NUKE_ERR_LOW_MEMORY {
                NukeError::LowMemory
            } else {
                NukeError::Failed
            });
        }
        // SAFETY: an all-zero cwist_db is a valid value; only `conn` is
        // used by a standalone (non-pool) handle.
        let mut handle: Box<sys::cwist_db> = Box::new(unsafe { std::mem::zeroed() });
        handle.conn = conn;
        Ok(Nuke { handle })
    }

    /// The database. All of [`Db`]'s methods work on it.
    pub fn db(&self) -> Borrowed<'_, Db> {
        // SAFETY: the boxed handle lives as long as self and points at
        // NukeDB's stable connection; the view is never dropped, so the
        // connection is closed only by cwist_nuke_close.
        Borrowed::new(unsafe { Db::view(NonNull::from(&*self.handle)) })
    }

    /// Refreshes the in-memory mirror from the database now.
    pub fn sync(&self) -> Result<(), Error> {
        // SAFETY: NukeDB is initialized while self exists.
        rc(unsafe { sys::cwist_nuke_sync() }, "cwist_nuke_sync")
    }

    /// Releases the in-memory mirror and keeps serving from disk.
    pub fn force_disk_mode(&self) -> Result<(), Error> {
        // SAFETY: as in sync.
        rc(
            unsafe { sys::cwist_nuke_force_disk_mode() },
            "cwist_nuke_force_disk_mode",
        )
    }

    /// The database as a raw SQLite image.
    pub fn serialize(&self) -> Result<Vec<u8>, Error> {
        let mut size: sys::sqlite3_int64 = 0;
        // SAFETY: as in sync; the result is a sqlite3_malloc buffer this
        // call owns.
        let data = unsafe { sys::cwist_nuke_serialize(&mut size) };
        let buf =
            CBuf::new(data.cast(), sys::sqlite3_free).ok_or(Error::Call("cwist_nuke_serialize"))?;
        let len = usize::try_from(size).map_err(|_| Error::Call("cwist_nuke_serialize"))?;
        // SAFETY: the buffer holds `size` bytes until the guard drops.
        Ok(unsafe { bytes(buf.as_ptr().cast(), len) }.to_vec())
    }

    /// Replaces the database contents with a raw SQLite image (from
    /// [`Nuke::serialize`], [`Db::serialize`] or a sync pull). The image
    /// is written to the file and to the mirror. The image is copied.
    pub fn deserialize(&mut self, image: &[u8]) -> Result<(), Error> {
        if image.is_empty() {
            return Err(Error::Call("cwist_nuke_deserialize"));
        }
        // SAFETY: sqlite3_malloc64 returns NULL or a buffer of the
        // requested size.
        let copy = unsafe { sys::sqlite3_malloc64(image.len() as u64) }.cast::<u8>();
        if copy.is_null() {
            return Err(Error::Call("sqlite3_malloc64"));
        }
        // SAFETY: both buffers hold image.len() bytes and do not overlap.
        unsafe { ptr::copy_nonoverlapping(image.as_ptr(), copy, image.len()) };
        let len =
            sys::sqlite3_int64::try_from(image.len()).map_err(|_| Error::Call("image too large"));
        let len = match len {
            Ok(len) => len,
            Err(e) => {
                // SAFETY: the copy is still owned here.
                unsafe { sys::sqlite3_free(copy.cast()) };
                return Err(e);
            }
        };
        // SAFETY: NukeDB is initialized; ownership of the sqlite3_malloc
        // buffer passes to the call on success and on failure.
        let code = unsafe { sys::cwist_nuke_deserialize(copy, len) };
        // SAFETY: NukeDB is initialized.
        let conn = unsafe { sys::cwist_nuke_get_db() };
        if !conn.is_null() {
            self.handle.conn = conn;
        }
        rc(code, "cwist_nuke_deserialize")
    }
}

impl Drop for Nuke {
    fn drop(&mut self) {
        // SAFETY: NukeDB is initialized and no view of its handle is left
        // (they borrow self).
        unsafe { sys::cwist_nuke_close() };
        NUKE_ACTIVE.store(false, Ordering::Release);
    }
}

// ---------------------------------------------------------------------
// Sealed images and sync
// ---------------------------------------------------------------------

/// A 256-bit key that seals SQLite images (random data key and IV per
/// blob, the data key wrapped under this key).
///
/// The key bytes are overwritten when the value is dropped.
pub struct DbCrypt {
    ctx: sys::cwist_db_crypt_ctx_t,
}

/// # Safety
/// `data` is NULL or a `malloc` buffer of `len` bytes the caller owns.
unsafe fn take_malloc(data: *mut u8, len: usize, op: &'static str) -> Result<Vec<u8>, Error> {
    unsafe extern "C" fn libc_free(p: *mut c_void) {
        // SAFETY: p is a malloc buffer owned by the guard.
        unsafe { sys::free(p) }
    }
    let buf = CBuf::new(data.cast(), libc_free).ok_or(Error::Call(op))?;
    // SAFETY: guaranteed by the caller; the guard frees after the copy.
    Ok(unsafe { bytes(buf.as_ptr().cast(), len) }.to_vec())
}

impl DbCrypt {
    /// A context with the given key-encryption key.
    pub fn new(kek: [u8; 32]) -> DbCrypt {
        DbCrypt {
            ctx: sys::cwist_db_crypt_ctx_t { kek },
        }
    }

    /// Encrypts a raw SQLite image ([`Db::serialize`]) into a sealed blob.
    pub fn seal(&self, image: &[u8]) -> Result<Vec<u8>, Error> {
        let mut len = 0usize;
        // SAFETY: ctx and image are read for the call; the result is a
        // malloc buffer of `len` bytes this call owns.
        unsafe {
            let out = sys::cwist_db_crypt_seal(&self.ctx, image.as_ptr(), image.len(), &mut len);
            take_malloc(out, len, "cwist_db_crypt_seal")
        }
    }

    /// Decrypts a sealed blob. Fails for a wrong key or a modified blob.
    pub fn open(&self, blob: &[u8]) -> Result<Vec<u8>, Error> {
        let mut len = 0usize;
        // SAFETY: as in seal.
        unsafe {
            let out = sys::cwist_db_crypt_open(&self.ctx, blob.as_ptr(), blob.len(), &mut len);
            take_malloc(out, len, "cwist_db_crypt_open")
        }
    }

    /// Decrypts an unauthenticated version 1 blob, for migration only:
    /// the format has no integrity protection, so validate the result and
    /// seal it again.
    pub fn open_legacy(&self, blob: &[u8]) -> Result<Vec<u8>, Error> {
        let mut len = 0usize;
        // SAFETY: as in seal.
        unsafe {
            let out =
                sys::cwist_db_crypt_open_legacy(&self.ctx, blob.as_ptr(), blob.len(), &mut len);
            take_malloc(out, len, "cwist_db_crypt_open_legacy")
        }
    }

    /// Pulls a database from a sync server ([`Db::sync_serve`]) and
    /// returns the decrypted SQLite image; load it with
    /// [`Db::open_memory`].
    pub fn sync_pull(&self, host: &str, port: u16) -> Result<Vec<u8>, Error> {
        let host = cstr(host, "host")?;
        let mut out: *mut u8 = ptr::null_mut();
        let mut len = 0usize;
        // SAFETY: host and ctx are read for the call; on success `out` is
        // a malloc buffer of `len` bytes this call owns.
        let code = unsafe {
            sys::cwist_db_sync_pull(host.as_ptr(), port.into(), &self.ctx, &mut out, &mut len)
        };
        // SAFETY: out is NULL or a buffer this call owns.
        let image = unsafe { take_malloc(out, len, "cwist_db_sync_pull") };
        rc(code, "cwist_db_sync_pull")?;
        image
    }
}

impl Drop for DbCrypt {
    fn drop(&mut self) {
        for b in self.ctx.kek.iter_mut() {
            // SAFETY: b is a valid byte; the volatile write keeps the
            // wipe from being optimized away.
            unsafe { ptr::write_volatile(b, 0) };
        }
    }
}

impl Db {
    /// Serves this database once: listens on `port`, sends the image
    /// sealed with `key` to the first authorized client
    /// ([`DbCrypt::sync_pull`]) and returns. Blocks until then.
    pub fn sync_serve(&self, key: &DbCrypt, port: u16) -> Result<(), Error> {
        // SAFETY: the connection and the key are live for the call.
        rc(
            unsafe { sys::cwist_db_sync_serve(self.conn(), &key.ctx, port.into()) },
            "cwist_db_sync_serve",
        )
    }
}
