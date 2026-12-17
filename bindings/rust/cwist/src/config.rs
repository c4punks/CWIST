//! Key/value configuration (`cwist_config`): `.env` files, environment
//! variables and explicit values.

use crate::http::c_str;
use crate::support::{cstr, opt_cstr, opt_ptr};
use crate::Error;
use cwist_sys as sys;
use std::ptr::NonNull;

/// A configuration table, destroyed on drop. Values borrow it.
///
/// Neither `Send` nor `Sync`.
pub struct Config {
    raw: NonNull<sys::cwist_config>,
}

impl Config {
    /// Creates an empty table.
    pub fn new() -> Result<Config, Error> {
        // SAFETY: no preconditions; NULL means allocation failed.
        NonNull::new(unsafe { sys::cwist_config_create() })
            .map(|raw| Config { raw })
            .ok_or(Error::Call("cwist_config_create"))
    }

    /// Copies every environment variable whose name starts with `prefix`
    /// (all of them for `None`) into the table, under its full name.
    pub fn load_env(&mut self, prefix: Option<&str>) -> Result<(), Error> {
        let prefix = opt_cstr(prefix, "environment prefix")?;
        // SAFETY: the table is live; names and values are copied.
        unsafe { sys::cwist_config_load_env(self.raw.as_ptr(), opt_ptr(&prefix)) };
        Ok(())
    }

    /// Loads `KEY=value` lines from a file. A missing file loads nothing.
    pub fn load_file(&mut self, path: &str) -> Result<(), Error> {
        let path = cstr(path, "configuration file path")?;
        // SAFETY: the table is live; the path is read for the call.
        unsafe { sys::cwist_config_load_file(self.raw.as_ptr(), path.as_ptr()) };
        Ok(())
    }

    /// The value stored under `key`.
    pub fn get(&self, key: &str) -> Option<&str> {
        let key = cstr(key, "configuration key").ok()?;
        // SAFETY: the table is live; the value is owned by it and changes
        // only through `&mut self`.
        unsafe { c_str(sys::cwist_config_get(self.raw.as_ptr(), key.as_ptr())) }
    }

    /// The value under `key` as an integer, or `default` when absent.
    pub fn get_int(&self, key: &str, default: i32) -> i32 {
        match cstr(key, "configuration key") {
            // SAFETY: the table is live.
            Ok(key) => unsafe {
                sys::cwist_config_get_int(self.raw.as_ptr(), key.as_ptr(), default)
            },
            Err(_) => default,
        }
    }

    /// The value under `key` as a boolean, or `default` when absent.
    pub fn get_bool(&self, key: &str, default: bool) -> bool {
        match cstr(key, "configuration key") {
            // SAFETY: the table is live.
            Ok(key) => unsafe {
                sys::cwist_config_get_bool(self.raw.as_ptr(), key.as_ptr(), default)
            },
            Err(_) => default,
        }
    }

    /// Stores `value` under `key`, replacing an earlier value.
    pub fn set(&mut self, key: &str, value: &str) -> Result<(), Error> {
        let key = cstr(key, "configuration key")?;
        let value = cstr(value, "configuration value")?;
        // SAFETY: the table is live; both strings are copied.
        unsafe { sys::cwist_config_set(self.raw.as_ptr(), key.as_ptr(), value.as_ptr()) };
        Ok(())
    }
}

impl Drop for Config {
    fn drop(&mut self) {
        // SAFETY: the table is live and owned by this value.
        unsafe { sys::cwist_config_destroy(self.raw.as_ptr()) };
    }
}
