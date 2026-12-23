//! Owned wrapper for CWIST's SQLite database handle (`cwist_db`).

use crate::http::{c_str, consume};
use crate::support::CBuf;
use crate::Error;
use cwist_sys as sys;
use std::ffi::{c_void, CString};
use std::ptr::{self, NonNull};
use std::slice;

/// A SQLite database opened through CWIST.
///
/// [`Db::exec`] and [`Db::query`] pass SQL to SQLite verbatim. For any
/// statement that contains values from a request, use
/// [`Db::exec_params`] and [`Db::query_params`], which bind the values to
/// `?` placeholders in a prepared statement, so they are never parsed as SQL.
///
/// `Db` is neither `Send` nor `Sync`: a single SQLite connection is used from
/// the thread that owns it.
pub struct Db {
    raw: NonNull<sys::cwist_db>,
}

impl Db {
    /// Opens the SQLite file at `path` (`":memory:"` for a private
    /// in-memory database). Returns an error if the path contains an
    /// interior NUL byte or the file cannot be opened.
    pub fn open(path: &str) -> Result<Db, Error> {
        let path = CString::new(path).map_err(|_| Error::InteriorNul("database path"))?;
        let mut raw: *mut sys::cwist_db = ptr::null_mut();
        // SAFETY: raw receives a new handle; the path outlives the call.
        let err = unsafe { sys::cwist_db_open(&mut raw, path.as_ptr()) };
        Self::from_open_result(consume(err), raw)
    }

    /// Opens a database from a serialized SQLite image, e.g. one produced by
    /// [`Db::serialize`]. The image is copied, so `buf` only needs to live
    /// for the call. With `readonly = true` writes fail with
    /// `SQLITE_READONLY`; with `false` the in-memory database may grow.
    pub fn open_memory(buf: &[u8], readonly: bool) -> Result<Db, Error> {
        let mut raw: *mut sys::cwist_db = ptr::null_mut();
        // SAFETY: raw receives a new handle; buf is read only for the call.
        let err = unsafe {
            sys::cwist_db_open_memory(
                &mut raw,
                buf.as_ptr().cast::<c_void>(),
                buf.len(),
                readonly.into(),
            )
        };
        Self::from_open_result(consume(err), raw)
    }

    /// Closes the handle again when CWIST reported success but left a
    /// partial result, then reports the error.
    fn from_open_result(ok: bool, raw: *mut sys::cwist_db) -> Result<Db, Error> {
        match (ok, NonNull::new(raw)) {
            (true, Some(raw)) => Ok(Db { raw }),
            (true, None) | (false, None) => Err(Error::Database),
            (false, Some(raw)) => {
                // SAFETY: raw is a handle cwist_db_open* produced even though
                // it reported failure; close it so it does not leak.
                unsafe { sys::cwist_db_close(raw.as_ptr()) };
                Err(Error::Database)
            }
        }
    }

    /// Executes a statement that returns no rows (`INSERT`, `UPDATE`,
    /// `DELETE`, `CREATE`, ...). The SQL is passed verbatim.
    pub fn exec(&self, sql: &str) -> Result<(), Error> {
        let sql = CString::new(sql).map_err(|_| Error::InteriorNul("SQL statement"))?;
        // SAFETY: the db is live; the SQL outlives the call.
        let err = unsafe { sys::cwist_db_exec(self.raw.as_ptr(), sql.as_ptr()) };
        if consume(err) {
            Ok(())
        } else {
            Err(Error::Database)
        }
    }

    /// Runs a query and returns its rows as a JSON array of objects, e.g.
    /// `[{"id":1,"name":"foo"}]`. The SQL is passed verbatim.
    pub fn query(&self, sql: &str) -> Result<String, Error> {
        let sql = CString::new(sql).map_err(|_| Error::InteriorNul("SQL statement"))?;
        let mut result: *mut sys::cJSON = ptr::null_mut();
        // SAFETY: the db is live; result starts NULL and receives a new tree
        // owned by this function.
        let err = unsafe { sys::cwist_db_query(self.raw.as_ptr(), sql.as_ptr(), &mut result) };
        // The guard deletes the tree on every path out of this function.
        let tree = JsonTree::new(result);
        if !consume(err) {
            return Err(Error::Database);
        }
        let tree = tree.ok_or(Error::Database)?;
        // SAFETY: tree is the live cJSON tree returned above.
        let printed = unsafe { sys::cJSON_PrintUnformatted(tree.as_ptr()) };
        // CWIST installs cJSON hooks (a constructor in core/mem/alloc.c) that
        // route cJSON's allocator through cwist_malloc/cwist_free, so the
        // printed buffer goes to the hook-aware cJSON_free, not libc free.
        let printed = CBuf::new(printed.cast(), sys::cJSON_free).ok_or(Error::Database)?;
        // SAFETY: printed is a NUL-terminated string owned by the cJSON
        // print; it stays live until the guard drops at end of scope.
        Ok(unsafe { c_str(printed.as_ptr().cast()) }
            .ok_or(Error::Database)?
            .to_owned())
    }

    /// Executes a parameterized non-query SQL statement via CWIST's text
    /// parameter API (`cwist_db_exec_params`). `None` binds SQL `NULL`;
    /// `Some(s)` binds `s` as UTF-8 text.
    pub fn exec_text_params(&self, sql: &str, params: &[Option<&str>]) -> Result<(), Error> {
        let sql = CString::new(sql).map_err(|_| Error::InteriorNul("SQL statement"))?;
        let owned = params
            .iter()
            .map(|p| crate::support::opt_cstr(*p, "SQL parameter"))
            .collect::<Result<Vec<_>, _>>()?;
        let ptrs: Vec<*const std::os::raw::c_char> =
            owned.iter().map(crate::support::opt_ptr).collect();
        let count = std::os::raw::c_int::try_from(ptrs.len()).map_err(|_| Error::Database)?;
        // SAFETY: the db is live; sql and all parameter strings outlive the call.
        let err = unsafe {
            sys::cwist_db_exec_params(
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
        if consume(err) {
            Ok(())
        } else {
            Err(Error::Database)
        }
    }

    /// Runs a parameterized query via CWIST's text parameter API
    /// (`cwist_db_query_params`) and returns the rows as a JSON array of
    /// objects. `None` binds SQL `NULL`; `Some(s)` binds `s` as UTF-8 text.
    pub fn query_text_params(&self, sql: &str, params: &[Option<&str>]) -> Result<String, Error> {
        let sql = CString::new(sql).map_err(|_| Error::InteriorNul("SQL statement"))?;
        let owned = params
            .iter()
            .map(|p| crate::support::opt_cstr(*p, "SQL parameter"))
            .collect::<Result<Vec<_>, _>>()?;
        let ptrs: Vec<*const std::os::raw::c_char> =
            owned.iter().map(crate::support::opt_ptr).collect();
        let count = std::os::raw::c_int::try_from(ptrs.len()).map_err(|_| Error::Database)?;
        let mut result: *mut sys::cJSON = ptr::null_mut();
        // SAFETY: the db is live; result starts NULL and receives a new tree
        // owned by this function.
        let err = unsafe {
            sys::cwist_db_query_params(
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
        let json = unsafe { crate::support::take_json(result) };
        if !consume(err) {
            return Err(Error::Database);
        }
        json.ok_or(Error::Database)
    }

    /// Serializes the database image into a buffer suitable for persisting or
    /// handing to [`Db::open_memory`].
    pub fn serialize(&self) -> Result<Vec<u8>, Error> {
        let mut out: *mut c_void = ptr::null_mut();
        let mut out_len = 0;
        // SAFETY: the db is live; out/out_len receive a fresh buffer.
        let err = unsafe { sys::cwist_db_serialize(self.raw.as_ptr(), &mut out, &mut out_len) };
        // The guard frees `out` with cwist_free (its documented deallocator)
        // on every path, including the error ones.
        let buf = CBuf::new(out, sys::cwist_free);
        if !consume(err) {
            return Err(Error::Database);
        }
        let buf = buf.ok_or(Error::Database)?;
        // SAFETY: CWIST returned out_len bytes at buf; the copy happens while
        // the guard keeps the buffer live.
        Ok(unsafe { slice::from_raw_parts(buf.as_ptr().cast::<u8>(), out_len) }.to_vec())
    }
}

/// A value bound to a `?` placeholder or read from a result column.
#[derive(Debug, Clone, PartialEq)]
pub enum Value {
    /// SQL `NULL`.
    Null,
    /// A 64-bit integer.
    Integer(i64),
    /// A 64-bit float.
    Real(f64),
    /// UTF-8 text.
    Text(String),
    /// Bytes.
    Blob(Vec<u8>),
}

impl From<i64> for Value {
    fn from(v: i64) -> Value {
        Value::Integer(v)
    }
}

impl From<f64> for Value {
    fn from(v: f64) -> Value {
        Value::Real(v)
    }
}

impl From<&str> for Value {
    fn from(v: &str) -> Value {
        Value::Text(v.to_owned())
    }
}

impl From<String> for Value {
    fn from(v: String) -> Value {
        Value::Text(v)
    }
}

impl From<Vec<u8>> for Value {
    fn from(v: Vec<u8>) -> Value {
        Value::Blob(v)
    }
}

/// One result row of [`Db::query_params`]: column names and values in
/// column order.
#[derive(Debug, Clone, PartialEq)]
pub struct Row {
    /// `(column name, value)` pairs.
    pub columns: Vec<(String, Value)>,
}

impl Row {
    /// The value of the first column named `name`.
    pub fn get(&self, name: &str) -> Option<&Value> {
        self.columns.iter().find(|(n, _)| n == name).map(|(_, v)| v)
    }
}

/// A prepared statement, finalized on drop.
struct Stmt(NonNull<sys::sqlite3_stmt>);

impl Drop for Stmt {
    fn drop(&mut self) {
        // SAFETY: the statement came from sqlite3_prepare_v2 and is
        // finalized exactly once.
        unsafe { sys::sqlite3_finalize(self.0.as_ptr()) };
    }
}

/// SQLITE_TRANSIENT: SQLite copies the bound bytes before the call returns.
fn transient() -> Option<unsafe extern "C" fn(*mut c_void)> {
    // SAFETY: SQLite defines SQLITE_TRANSIENT as the destructor value -1,
    // which it compares against and never calls.
    Some(unsafe { std::mem::transmute::<isize, unsafe extern "C" fn(*mut c_void)>(-1) })
}

impl Db {
    /// A view of a handle some other owner closes. Wrap it in
    /// [`Borrowed`](crate::Borrowed) (or `ManuallyDrop`) so `Drop` never
    /// runs.
    ///
    /// # Safety
    /// `raw` is a live `cwist_db` for as long as the view is used.
    pub(crate) unsafe fn view(raw: NonNull<sys::cwist_db>) -> Db {
        Db { raw }
    }

    pub(crate) fn raw_ptr(&self) -> *mut sys::cwist_db {
        self.raw.as_ptr()
    }

    pub(crate) fn conn(&self) -> *mut sys::sqlite3 {
        // SAFETY: the handle is live; conn is set by cwist_db_open*.
        unsafe { self.raw.as_ref().conn }
    }

    fn prepare(&self, sql: &str, params: &[Value]) -> Result<Stmt, Error> {
        let sql = CString::new(sql).map_err(|_| Error::InteriorNul("SQL statement"))?;
        let mut stmt: *mut sys::sqlite3_stmt = ptr::null_mut();
        // SAFETY: the connection is live; SQLite copies what it needs of the
        // SQL text and returns a statement we own.
        let rc = unsafe {
            sys::sqlite3_prepare_v2(self.conn(), sql.as_ptr(), -1, &mut stmt, ptr::null_mut())
        };
        let stmt = NonNull::new(stmt).map(Stmt);
        if rc != sys::SQLITE_OK as i32 {
            return Err(Error::Database);
        }
        // An empty statement (only whitespace or a comment) prepares to NULL.
        let stmt = stmt.ok_or(Error::Database)?;
        // SAFETY: the statement is live.
        let expected = unsafe { sys::sqlite3_bind_parameter_count(stmt.0.as_ptr()) };
        if expected as usize != params.len() {
            return Err(Error::Database);
        }
        for (i, value) in params.iter().enumerate() {
            let idx = (i + 1) as i32;
            let s = stmt.0.as_ptr();
            // SAFETY: the statement is live; text and blob bytes are copied
            // by SQLite (SQLITE_TRANSIENT) before the call returns.
            let rc = unsafe {
                match value {
                    Value::Null => sys::sqlite3_bind_null(s, idx),
                    Value::Integer(v) => sys::sqlite3_bind_int64(s, idx, *v),
                    Value::Real(v) => sys::sqlite3_bind_double(s, idx, *v),
                    Value::Text(v) => sys::sqlite3_bind_text(
                        s,
                        idx,
                        v.as_ptr().cast(),
                        i32::try_from(v.len()).map_err(|_| Error::Database)?,
                        transient(),
                    ),
                    Value::Blob(v) => sys::sqlite3_bind_blob(
                        s,
                        idx,
                        v.as_ptr().cast(),
                        i32::try_from(v.len()).map_err(|_| Error::Database)?,
                        transient(),
                    ),
                }
            };
            if rc != sys::SQLITE_OK as i32 {
                return Err(Error::Database);
            }
        }
        Ok(stmt)
    }

    /// Executes one statement with its `?` placeholders bound to `params`
    /// (in order) and returns the number of rows it changed. The number of
    /// placeholders must equal `params.len()`.
    ///
    /// ```
    /// # let db = cwist::Db::open(":memory:")?;
    /// # db.exec("CREATE TABLE users(name TEXT)")?;
    /// let name = "Robert'); DROP TABLE users;--";
    /// db.exec_params("INSERT INTO users(name) VALUES (?)", &[name.into()])?;
    /// # Ok::<(), cwist::Error>(())
    /// ```
    pub fn exec_params(&self, sql: &str, params: &[Value]) -> Result<usize, Error> {
        let stmt = self.prepare(sql, params)?;
        loop {
            // SAFETY: the statement is live.
            let rc = unsafe { sys::sqlite3_step(stmt.0.as_ptr()) };
            if rc == sys::SQLITE_DONE as i32 {
                break;
            }
            if rc != sys::SQLITE_ROW as i32 {
                return Err(Error::Database);
            }
        }
        // SAFETY: the connection is live.
        Ok(unsafe { sys::sqlite3_changes(self.conn()) }.max(0) as usize)
    }

    /// Runs one query with its `?` placeholders bound to `params` and
    /// returns the rows with typed values.
    pub fn query_params(&self, sql: &str, params: &[Value]) -> Result<Vec<Row>, Error> {
        let stmt = self.prepare(sql, params)?;
        let s = stmt.0.as_ptr();
        let mut rows = Vec::new();
        loop {
            // SAFETY: the statement is live.
            let rc = unsafe { sys::sqlite3_step(s) };
            if rc == sys::SQLITE_DONE as i32 {
                return Ok(rows);
            }
            if rc != sys::SQLITE_ROW as i32 {
                return Err(Error::Database);
            }
            // SAFETY: the statement is live and positioned on a row; column
            // pointers stay valid until the next step, and are copied here.
            let n = unsafe { sys::sqlite3_column_count(s) };
            let mut columns = Vec::with_capacity(n.max(0) as usize);
            for i in 0..n {
                let name = unsafe { c_str(sys::sqlite3_column_name(s, i)) }
                    .unwrap_or_default()
                    .to_owned();
                let value = unsafe {
                    match sys::sqlite3_column_type(s, i) as u32 {
                        sys::SQLITE_INTEGER => Value::Integer(sys::sqlite3_column_int64(s, i)),
                        sys::SQLITE_FLOAT => Value::Real(sys::sqlite3_column_double(s, i)),
                        sys::SQLITE_TEXT => {
                            let p = sys::sqlite3_column_text(s, i);
                            let len = sys::sqlite3_column_bytes(s, i).max(0) as usize;
                            let bytes = if p.is_null() {
                                &[][..]
                            } else {
                                slice::from_raw_parts(p, len)
                            };
                            Value::Text(String::from_utf8_lossy(bytes).into_owned())
                        }
                        sys::SQLITE_BLOB => {
                            let p = sys::sqlite3_column_blob(s, i).cast::<u8>();
                            let len = sys::sqlite3_column_bytes(s, i).max(0) as usize;
                            Value::Blob(if p.is_null() {
                                Vec::new()
                            } else {
                                slice::from_raw_parts(p, len).to_vec()
                            })
                        }
                        _ => Value::Null,
                    }
                };
                columns.push((name, value));
            }
            rows.push(Row { columns });
        }
    }
}

/// A cJSON tree returned by a query, deleted on drop.
struct JsonTree(NonNull<sys::cJSON>);

impl JsonTree {
    fn new(ptr: *mut sys::cJSON) -> Option<JsonTree> {
        NonNull::new(ptr).map(JsonTree)
    }

    fn as_ptr(&self) -> *const sys::cJSON {
        self.0.as_ptr()
    }
}

impl Drop for JsonTree {
    fn drop(&mut self) {
        // SAFETY: the tree is live and owned by this guard.
        unsafe { sys::cJSON_Delete(self.0.as_ptr()) };
    }
}

impl Drop for Db {
    fn drop(&mut self) {
        // SAFETY: the db is live and owned by this struct.
        unsafe { sys::cwist_db_close(self.raw.as_ptr()) };
    }
}
