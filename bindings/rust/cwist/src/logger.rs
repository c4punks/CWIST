//! Application logger (`cwist_logger`) and the optional background log
//! writer.

use crate::support::cstr;
use crate::Error;
use cwist_sys as sys;
use std::os::raw::c_char;
use std::ptr::NonNull;

/// Severity of a log line.
#[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
pub enum LogLevel {
    /// Diagnostic detail.
    Debug,
    /// Normal operation.
    Info,
    /// Something unexpected that was handled.
    Warn,
    /// A failure.
    Error,
}

impl LogLevel {
    fn to_sys(self) -> sys::cwist_log_level_t {
        match self {
            LogLevel::Debug => sys::CWIST_LOG_DEBUG,
            LogLevel::Info => sys::CWIST_LOG_INFO,
            LogLevel::Warn => sys::CWIST_LOG_WARN,
            LogLevel::Error => sys::CWIST_LOG_ERROR,
        }
    }
}

/// The `"%s"` format every message is passed through, so text is never
/// interpreted as a printf format.
const VERBATIM: *const c_char = b"%s\0".as_ptr().cast();

/// A named logger writing timestamped lines to stdout (debug, info) and
/// stderr (warn, error); destroyed on drop.
///
/// Messages are written verbatim: `%` has no special meaning. A message
/// with an interior NUL byte returns [`Error::InteriorNul`] and logs
/// nothing. Neither `Send` nor `Sync`.
pub struct Logger {
    raw: NonNull<sys::cwist_logger>,
}

impl Logger {
    /// Creates a logger. Colors start enabled only when stdout and stderr
    /// are terminals and `NO_COLOR` is unset.
    pub fn new(name: &str) -> Result<Logger, Error> {
        let name = cstr(name, "logger name")?;
        // SAFETY: name is a valid C string, copied by CWIST.
        NonNull::new(unsafe { sys::cwist_logger_create(name.as_ptr()) })
            .map(|raw| Logger { raw })
            .ok_or(Error::Call("cwist_logger_create"))
    }

    /// Sets the minimum level that is written.
    pub fn set_level(&mut self, level: LogLevel) {
        // SAFETY: the logger is live.
        unsafe { sys::cwist_logger_set_level(self.raw.as_ptr(), level.to_sys()) };
    }

    /// Turns colored output on or off.
    pub fn set_colors(&mut self, enabled: bool) {
        // SAFETY: the logger is live.
        unsafe { sys::cwist_logger_set_colors(self.raw.as_ptr(), enabled) };
    }

    /// Writes `message` at `level` (`cwist_logger_log`).
    pub fn log(&self, level: LogLevel, message: &str) -> Result<(), Error> {
        let message = cstr(message, "log message")?;
        // SAFETY: the logger is live; the format consumes exactly one
        // C string argument, which is valid for the call.
        unsafe {
            sys::cwist_logger_log(
                self.raw.as_ptr(),
                level.to_sys(),
                VERBATIM,
                message.as_ptr(),
            )
        };
        Ok(())
    }

    /// Writes a debug line.
    pub fn debug(&self, message: &str) -> Result<(), Error> {
        let message = cstr(message, "log message")?;
        // SAFETY: as in log.
        unsafe { sys::cwist_logger_debug(self.raw.as_ptr(), VERBATIM, message.as_ptr()) };
        Ok(())
    }

    /// Writes an info line.
    pub fn info(&self, message: &str) -> Result<(), Error> {
        let message = cstr(message, "log message")?;
        // SAFETY: as in log.
        unsafe { sys::cwist_logger_info(self.raw.as_ptr(), VERBATIM, message.as_ptr()) };
        Ok(())
    }

    /// Writes a warning line.
    pub fn warn(&self, message: &str) -> Result<(), Error> {
        let message = cstr(message, "log message")?;
        // SAFETY: as in log.
        unsafe { sys::cwist_logger_warn(self.raw.as_ptr(), VERBATIM, message.as_ptr()) };
        Ok(())
    }

    /// Writes an error line.
    pub fn error(&self, message: &str) -> Result<(), Error> {
        let message = cstr(message, "log message")?;
        // SAFETY: as in log.
        unsafe { sys::cwist_logger_error(self.raw.as_ptr(), VERBATIM, message.as_ptr()) };
        Ok(())
    }

    /// Starts the process-wide background log writer, which takes the
    /// `write` calls of every `Logger` and of the access-log middleware off
    /// the request path. `buffer_bytes` is the buffer per stream (0 selects
    /// 256 KiB). Returns `false` when it could not start; logging then
    /// stays synchronous.
    pub fn async_start(buffer_bytes: usize) -> bool {
        // SAFETY: no preconditions; the writer is internally synchronized.
        unsafe { sys::cwist_log_async_start(buffer_bytes) }
    }

    /// Blocks until every line queued so far has been written.
    pub fn async_flush() {
        // SAFETY: no preconditions.
        unsafe { sys::cwist_log_async_flush() };
    }

    /// Writes out queued lines, stops the writer and returns to
    /// synchronous output.
    pub fn async_stop() {
        // SAFETY: no preconditions.
        unsafe { sys::cwist_log_async_stop() };
    }

    /// Whether the background log writer is active.
    pub fn async_active() -> bool {
        // SAFETY: no preconditions.
        unsafe { sys::cwist_log_async_active() }
    }
}

impl Drop for Logger {
    fn drop(&mut self) {
        // SAFETY: the logger is live and owned by this value.
        unsafe { sys::cwist_logger_destroy(self.raw.as_ptr()) };
    }
}

/// Sets the level of CWIST's internal log (the messages the framework
/// itself writes to stderr) from the `CWIST_LOG_LEVEL` environment
/// variable: `none`, `debug`, `info`, `warn` or `error`. An unset or
/// unknown value leaves the level unchanged.
pub fn init_from_env() {
    // SAFETY: the call reads the environment and stores an integer.
    unsafe { sys::cwist_log_init() };
}

/// Writes one line to CWIST's internal log on stderr, with the prefix of
/// `level`, regardless of the configured level. The message is written
/// verbatim. A message with an interior NUL byte returns
/// [`Error::InteriorNul`].
pub fn write(level: LogLevel, message: &str) -> Result<(), Error> {
    let message = cstr(message, "log message")?;
    let level = match level {
        LogLevel::Debug => sys::CWIST_LOG_LEVEL_DEBUG,
        LogLevel::Info => sys::CWIST_LOG_LEVEL_INFO,
        LogLevel::Warn => sys::CWIST_LOG_LEVEL_WARN,
        LogLevel::Error => sys::CWIST_LOG_LEVEL_ERROR,
    };
    // SAFETY: the format is "%s" with one C string argument.
    unsafe { sys::cwist_log_write(level, VERBATIM, message.as_ptr()) };
    Ok(())
}
