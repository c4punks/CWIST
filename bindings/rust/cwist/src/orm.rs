//! Typed SQLite ORM results, including exact 64-bit integers.

use crate::http::{c_str, consume};
use crate::Error;
use cwist_sys as sys;
use std::ffi::{c_int, CString};
use std::ptr::NonNull;
use std::slice;

/// One typed value in an ORM result set.
#[derive(Debug, Clone, Copy, PartialEq)]
pub enum OrmValue<'a> {
    /// SQL NULL.
    Null,
    /// An exact SQLite INTEGER.
    Integer(i64),
    /// A SQLite REAL.
    Real(f64),
    /// UTF-8 TEXT borrowed from the result set.
    Text(&'a str),
    /// BLOB bytes borrowed from the result set.
    Blob(&'a [u8]),
}

/// A socket-backed ORM session. The socket and session are closed on drop.
pub struct Orm {
    raw: NonNull<sys::cwist_orm_t>,
}

impl Orm {
    /// Opens a SQLite database through CWIST's ORM socket transport.
    pub fn open(path: &str) -> Result<Orm, Error> {
        let path = CString::new(path).map_err(|_| Error::InteriorNul("database path"))?;
        // SAFETY: path is live for the call. The returned fd is owned below.
        let fd = unsafe { sys::cwist_db_transfer_sqlite_to_socket(path.as_ptr()) };
        if fd < 0 {
            return Err(Error::Database);
        }
        // SAFETY: fd is a valid connected socket owned by this call.
        let raw = unsafe { sys::cwist_orm_open_socket(fd) };
        let Some(raw) = NonNull::new(raw) else {
            // SAFETY: close(2) accepts this still-owned valid descriptor.
            unsafe { close(fd) };
            return Err(Error::Database);
        };
        Ok(Orm { raw })
    }

    /// Executes a non-query SQL statement verbatim.
    ///
    /// Validate statements built from user input before calling this method.
    pub fn exec(&self, sql: &str) -> Result<(), Error> {
        let sql = CString::new(sql).map_err(|_| Error::InteriorNul("SQL statement"))?;
        // SAFETY: the session and SQL string are live for the call.
        if consume(unsafe { sys::cwist_orm_exec(self.raw.as_ptr(), sql.as_ptr()) }) {
            Ok(())
        } else {
            Err(Error::Database)
        }
    }

    /// Executes a SELECT-style query and returns storage-class-typed cells.
    /// SQL is passed verbatim and must not be built from untrusted input.
    pub fn query_typed(&self, sql: &str) -> Result<OrmResult, Error> {
        let sql = CString::new(sql).map_err(|_| Error::InteriorNul("SQL statement"))?;
        let mut raw = std::ptr::null_mut();
        // SAFETY: the session and SQL string are live for the call; result is
        // released by OrmResult::drop on success.
        let err = unsafe { sys::cwist_orm_query_typed(self.raw.as_ptr(), sql.as_ptr(), &mut raw) };
        if !consume(err) {
            return Err(Error::Database);
        }
        NonNull::new(raw)
            .map(|raw| OrmResult { raw })
            .ok_or(Error::Database)
    }
}

impl Drop for Orm {
    fn drop(&mut self) {
        // SAFETY: the session is live and owned by this object.
        unsafe { sys::cwist_orm_close_socket(self.raw.as_ptr()) };
    }
}

/// An owned typed ORM result set. Cells and column names borrow it.
pub struct OrmResult {
    raw: NonNull<sys::cwist_orm_result_t>,
}

impl OrmResult {
    fn raw(&self) -> &sys::cwist_orm_result_t {
        // SAFETY: the result is live and owned by this object.
        unsafe { self.raw.as_ref() }
    }

    /// Number of columns in each row.
    pub fn column_count(&self) -> usize {
        self.raw().column_count
    }

    /// Number of rows in the result.
    pub fn row_count(&self) -> usize {
        self.raw().row_count
    }

    /// A column name by zero-based index.
    pub fn column_name(&self, index: usize) -> Option<&str> {
        if index >= self.column_count() {
            return None;
        }
        // SAFETY: index is in bounds and the names live as long as the result.
        unsafe { c_str(*self.raw().columns.add(index)) }
    }

    /// A column index by name, or `column_count()` when absent.
    pub fn column_index(&self, name: &str) -> usize {
        let Ok(name) = CString::new(name) else {
            return self.column_count();
        };
        // SAFETY: the result and name are live for the call.
        unsafe { sys::cwist_orm_result_column_index(self.raw.as_ptr(), name.as_ptr()) }
    }

    /// Reads one cell. Text and blob values borrow this result set.
    pub fn get(&self, row: usize, column: usize) -> Option<OrmValue<'_>> {
        // SAFETY: the result is live; CWIST checks the coordinates.
        let value = unsafe { sys::cwist_orm_result_cell(self.raw.as_ptr(), row, column) };
        let value = unsafe { value.as_ref() }?;
        match value.type_ {
            sys::CWIST_ORM_TYPE_NULL => Some(OrmValue::Null),
            sys::CWIST_ORM_TYPE_INTEGER => Some(OrmValue::Integer(value.i64_)),
            sys::CWIST_ORM_TYPE_REAL => Some(OrmValue::Real(value.real)),
            sys::CWIST_ORM_TYPE_TEXT => {
                // SAFETY: TEXT is NUL-terminated and owned by the result.
                let text = unsafe { c_str(value.text) }?;
                Some(OrmValue::Text(text))
            }
            sys::CWIST_ORM_TYPE_BLOB => {
                if value.blob_len == 0 {
                    return Some(OrmValue::Blob(&[]));
                }
                if value.blob.is_null() {
                    return None;
                }
                // SAFETY: non-empty BLOBs have a valid non-null pointer owned by result.
                let bytes = unsafe { slice::from_raw_parts(value.blob, value.blob_len) };
                Some(OrmValue::Blob(bytes))
            }
            _ => None,
        }
    }
}

impl Drop for OrmResult {
    fn drop(&mut self) {
        // SAFETY: the result is live and owned by this object.
        unsafe { sys::cwist_orm_result_free(self.raw.as_ptr()) };
    }
}

unsafe extern "C" {
    fn close(fd: c_int) -> c_int;
}

/// The SQL dialect the ORM helpers generate.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[allow(missing_docs)]
pub enum OrmDialect {
    Sqlite,
    Postgres,
    MySql,
    MariaDb,
    Oracle,
    MsSql,
}

fn db_result(err: sys::cwist_error_t) -> Result<(), Error> {
    if consume(err) {
        Ok(())
    } else {
        Err(Error::Database)
    }
}

fn sql_cstr(s: &str, what: &'static str) -> Result<CString, Error> {
    CString::new(s).map_err(|_| Error::InteriorNul(what))
}

fn opt_sql(s: Option<&str>, what: &'static str) -> Result<Option<CString>, Error> {
    s.map(|s| sql_cstr(s, what)).transpose()
}

macro_rules! select_one_number {
    ($(#[$doc:meta])* $name:ident, $sys:path, $c:ty, $rust:ty) => {
        $(#[$doc])*
        pub fn $name(
            &self,
            table: &str,
            column: &str,
            where_clause: Option<&str>,
        ) -> Result<$rust, Error> {
            let table = sql_cstr(table, "table name")?;
            let column = sql_cstr(column, "column name")?;
            let filter = opt_sql(where_clause, "WHERE clause")?;
            let mut out: $c = Default::default();
            // SAFETY: the session and strings are live for the call; out
            // is writable.
            db_result(unsafe {
                $sys(
                    self.raw.as_ptr(),
                    table.as_ptr(),
                    column.as_ptr(),
                    crate::support::opt_ptr(&filter),
                    &mut out,
                )
            })?;
            Ok(<$rust>::from(out))
        }
    };
}

macro_rules! insert_returning_number {
    ($(#[$doc:meta])* $name:ident, $sys:path, $c:ty, $rust:ty) => {
        $(#[$doc])*
        pub fn $name(
            &self,
            table: &str,
            row_json: &str,
            returning_column: &str,
        ) -> Result<$rust, Error> {
            let table = sql_cstr(table, "table name")?;
            let column = sql_cstr(returning_column, "column name")?;
            let row = crate::support::JsonIn::parse(row_json, "row JSON")?;
            let mut out: $c = Default::default();
            // SAFETY: the session, strings and JSON tree are live for the
            // call; out is writable.
            db_result(unsafe {
                $sys(
                    self.raw.as_ptr(),
                    table.as_ptr(),
                    row.as_ptr(),
                    column.as_ptr(),
                    &mut out,
                )
            })?;
            Ok(<$rust>::from(out))
        }
    };
}

/// High-level helpers. Table names, column lists and `WHERE` clauses are
/// placed in the SQL text verbatim: never build them from untrusted
/// input. Row values are taken from JSON objects and escaped by CWIST.
impl Orm {
    /// Turns automatic commit on or off for every ORM session of the
    /// process: when on, each insert, update, delete and `exec` is
    /// committed at once. Off by default: statements outside an explicit
    /// transaction then follow SQLite's own autocommit.
    pub fn set_immediate_commit(enabled: bool) {
        // SAFETY: the call only stores a flag.
        unsafe { sys::cwist_orm_immediate_commit(enabled) };
    }

    /// Selects the dialect for generated SQL (quoting, booleans, ...).
    pub fn use_dialect(&self, dialect: OrmDialect) {
        let dialect = match dialect {
            OrmDialect::Sqlite => sys::CWIST_ORM_SQLITE,
            OrmDialect::Postgres => sys::CWIST_ORM_POSTGRES,
            OrmDialect::MySql => sys::CWIST_ORM_MYSQL,
            OrmDialect::MariaDb => sys::CWIST_ORM_MARIADB,
            OrmDialect::Oracle => sys::CWIST_ORM_ORACLE,
            OrmDialect::MsSql => sys::CWIST_ORM_MSSQL,
        };
        // SAFETY: the session is live.
        unsafe { sys::cwist_orm_use_dialect(self.raw.as_ptr(), dialect) };
    }

    /// Commits the transaction the caller started with `exec("BEGIN")`.
    /// Fails when no transaction is open.
    pub fn commit(&self) -> Result<(), Error> {
        // SAFETY: the session is live.
        db_result(unsafe { sys::cwist_orm_commit(self.raw.as_ptr()) })
    }

    /// Rolls back the transaction the caller started with
    /// `exec("BEGIN")`. Fails when no transaction is open.
    pub fn rollback(&self) -> Result<(), Error> {
        // SAFETY: the session is live.
        db_result(unsafe { sys::cwist_orm_rollback(self.raw.as_ptr()) })
    }

    /// Runs a query and returns the rows as a JSON array of objects.
    /// Integers travel through JSON numbers; use [`Orm::query_typed`] for
    /// exact 64-bit values.
    pub fn query(&self, sql: &str) -> Result<String, Error> {
        let sql = sql_cstr(sql, "SQL statement")?;
        let mut result = std::ptr::null_mut();
        // SAFETY: the session and SQL are live; result receives a tree
        // this call owns.
        let err = unsafe { sys::cwist_orm_query(self.raw.as_ptr(), sql.as_ptr(), &mut result) };
        // SAFETY: result is NULL or a new tree nothing else owns.
        let json = unsafe { crate::support::take_json(result) };
        db_result(err)?;
        json.ok_or(Error::Database)
    }

    /// Inserts a row given as a JSON object (`{"name":"Alice","age":30}`).
    /// Nested objects and arrays are stored as JSON text.
    pub fn insert(&self, table: &str, row_json: &str) -> Result<(), Error> {
        let table = sql_cstr(table, "table name")?;
        let row = crate::support::JsonIn::parse(row_json, "row JSON")?;
        // SAFETY: the session, table name and tree are live for the call.
        db_result(unsafe { sys::cwist_orm_insert(self.raw.as_ptr(), table.as_ptr(), row.as_ptr()) })
    }

    /// Updates the columns named in the JSON object on the rows matching
    /// `where_clause` (given without `WHERE`; `None` updates every row).
    pub fn update(
        &self,
        table: &str,
        columns_json: &str,
        where_clause: Option<&str>,
    ) -> Result<(), Error> {
        let table = sql_cstr(table, "table name")?;
        let filter = opt_sql(where_clause, "WHERE clause")?;
        let row = crate::support::JsonIn::parse(columns_json, "row JSON")?;
        // SAFETY: as in insert.
        db_result(unsafe {
            sys::cwist_orm_update(
                self.raw.as_ptr(),
                table.as_ptr(),
                row.as_ptr(),
                crate::support::opt_ptr(&filter),
            )
        })
    }

    /// Deletes the rows matching `where_clause` (`None` deletes every
    /// row).
    pub fn delete(&self, table: &str, where_clause: Option<&str>) -> Result<(), Error> {
        let table = sql_cstr(table, "table name")?;
        let filter = opt_sql(where_clause, "WHERE clause")?;
        // SAFETY: the session and strings are live for the call.
        db_result(unsafe {
            sys::cwist_orm_delete(
                self.raw.as_ptr(),
                table.as_ptr(),
                crate::support::opt_ptr(&filter),
            )
        })
    }

    /// `SELECT columns FROM table [WHERE where_clause]` as a JSON array
    /// of objects. `columns` is a comma-separated list or `"*"`.
    pub fn select(
        &self,
        table: &str,
        columns: &str,
        where_clause: Option<&str>,
    ) -> Result<String, Error> {
        let table = sql_cstr(table, "table name")?;
        let columns = sql_cstr(columns, "column list")?;
        let filter = opt_sql(where_clause, "WHERE clause")?;
        let mut result = std::ptr::null_mut();
        // SAFETY: the session and strings are live; result receives a
        // tree this call owns.
        let err = unsafe {
            sys::cwist_orm_select(
                self.raw.as_ptr(),
                table.as_ptr(),
                columns.as_ptr(),
                crate::support::opt_ptr(&filter),
                &mut result,
            )
        };
        // SAFETY: result is NULL or a new tree nothing else owns.
        let json = unsafe { crate::support::take_json(result) };
        db_result(err)?;
        json.ok_or(Error::Database)
    }

    select_one_number!(
        /// One integer cell, exact for the whole `i64` range. Fails when
        /// no row matches or the cell is not an integer.
        select_one_i64,
        sys::cwist_orm_select_one_i64,
        i64,
        i64
    );
    select_one_number!(
        /// One cell as a C `int`.
        select_one_i32,
        sys::cwist_orm_select_one_int,
        c_int,
        i32
    );
    select_one_number!(
        /// One cell as a C `long`.
        select_one_long,
        sys::cwist_orm_select_one_long,
        std::os::raw::c_long,
        i64
    );
    select_one_number!(
        /// One cell as a C `long long`, read through a JSON number:
        /// values above 2^53 lose precision (use
        /// [`Orm::select_one_i64`]).
        select_one_llong,
        sys::cwist_orm_select_one_llong,
        std::os::raw::c_longlong,
        i64
    );
    select_one_number!(
        /// One cell as a floating-point number.
        select_one_f64,
        sys::cwist_orm_select_one_double,
        f64,
        f64
    );

    /// One text cell.
    pub fn select_one_string(
        &self,
        table: &str,
        column: &str,
        where_clause: Option<&str>,
    ) -> Result<String, Error> {
        unsafe extern "C" fn libc_free(p: *mut std::ffi::c_void) {
            // SAFETY: p is the strdup result owned by the guard.
            unsafe { sys::free(p) }
        }
        let table = sql_cstr(table, "table name")?;
        let column = sql_cstr(column, "column name")?;
        let filter = opt_sql(where_clause, "WHERE clause")?;
        let mut out = std::ptr::null_mut();
        // SAFETY: the session and strings are live; out receives a malloc
        // string this call owns.
        let err = unsafe {
            sys::cwist_orm_select_one_string(
                self.raw.as_ptr(),
                table.as_ptr(),
                column.as_ptr(),
                crate::support::opt_ptr(&filter),
                &mut out,
            )
        };
        let buf = crate::support::CBuf::new(out.cast(), libc_free);
        db_result(err)?;
        let buf = buf.ok_or(Error::Database)?;
        // SAFETY: the buffer is a C string until the guard drops.
        Ok(unsafe { std::ffi::CStr::from_ptr(buf.as_ptr().cast()) }
            .to_string_lossy()
            .into_owned())
    }

    /// One cell as JSON text (a number, string, `null`, ...).
    pub fn select_one_json(
        &self,
        table: &str,
        column: &str,
        where_clause: Option<&str>,
    ) -> Result<String, Error> {
        let table = sql_cstr(table, "table name")?;
        let column = sql_cstr(column, "column name")?;
        let filter = opt_sql(where_clause, "WHERE clause")?;
        let mut out = std::ptr::null_mut();
        // SAFETY: the session and strings are live; out receives a tree
        // this call owns.
        let err = unsafe {
            sys::cwist_orm_select_one_json(
                self.raw.as_ptr(),
                table.as_ptr(),
                column.as_ptr(),
                crate::support::opt_ptr(&filter),
                &mut out,
            )
        };
        // SAFETY: out is NULL or a new tree nothing else owns.
        let json = unsafe { crate::support::take_json(out) };
        db_result(err)?;
        json.ok_or(Error::Database)
    }

    insert_returning_number!(
        /// Inserts a row and returns the integer `returning_column` of it
        /// (for example the generated key), exact for the whole `i64`
        /// range. With the SQLite and MySQL dialects the value is always
        /// the last insert id, under the name given.
        insert_returning_i64,
        sys::cwist_orm_insert_returning_i64,
        i64,
        i64
    );
    insert_returning_number!(
        /// As [`Orm::insert_returning_i64`], through a C `int`.
        insert_returning_i32,
        sys::cwist_orm_insert_returning_int,
        c_int,
        i32
    );
    insert_returning_number!(
        /// As [`Orm::insert_returning_i64`], through a C `long`.
        insert_returning_long,
        sys::cwist_orm_insert_returning_long,
        std::os::raw::c_long,
        i64
    );
    insert_returning_number!(
        /// As [`Orm::insert_returning_i64`], through a C `long long` read
        /// from a JSON number (precision is lost above 2^53).
        insert_returning_llong,
        sys::cwist_orm_insert_returning_llong,
        std::os::raw::c_longlong,
        i64
    );

    /// Inserts a row and returns one column of it as JSON text. With the
    /// SQLite and MySQL dialects the value is always the last insert id.
    pub fn insert_returning_json(
        &self,
        table: &str,
        row_json: &str,
        returning_column: &str,
    ) -> Result<String, Error> {
        let table = sql_cstr(table, "table name")?;
        let column = sql_cstr(returning_column, "column name")?;
        let row = crate::support::JsonIn::parse(row_json, "row JSON")?;
        let mut out = std::ptr::null_mut();
        // SAFETY: the session, strings and tree are live; out receives a
        // tree this call owns.
        let err = unsafe {
            sys::cwist_orm_insert_returning_json(
                self.raw.as_ptr(),
                table.as_ptr(),
                row.as_ptr(),
                column.as_ptr(),
                &mut out,
            )
        };
        // SAFETY: out is NULL or a new tree nothing else owns.
        let json = unsafe { crate::support::take_json(out) };
        db_result(err)?;
        json.ok_or(Error::Database)
    }
}
