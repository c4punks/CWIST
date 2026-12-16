//! The template engine: `{{ variable }}` with HTML autoescape and
//! filters, `{% if %}`, `{% for %}`, `{% include %}`, `{% extends %}` and
//! `{% block %}`. The context is a JSON object given as text.

use crate::support::{cstr, take_sstring, JsonIn};
use cwist_sys as sys;
use std::ffi::CStr;
use std::os::raw::c_char;

/// What went wrong while rendering.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[non_exhaustive]
pub enum ErrorKind {
    /// An argument was invalid: text with a NUL byte, a context that is
    /// not JSON, or a missing include root.
    InvalidArgument,
    /// A `{{` or `{%` tag is not closed.
    UnclosedTag,
    /// An `{% if %}`, `{% for %}` or `{% block %}` has no end tag.
    UnclosedBlock,
    /// Includes or inheritance nest too deeply.
    Depth,
    /// A template file could not be read.
    Io,
    /// Out of memory.
    NoMemory,
    /// An include lies outside the include root.
    Forbidden,
    /// Rendering failed without a diagnostic.
    Other,
}

/// A rendering failure with the position CWIST reported.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TemplateError {
    /// The kind of failure.
    pub kind: ErrorKind,
    /// The byte offset in the template where it was detected.
    pub byte_offset: usize,
    /// The tag involved (`"if"`, `"for"`, ...), when known.
    pub tag: Option<String>,
    /// The template file involved; empty for a template string.
    pub file_path: String,
}

impl std::fmt::Display for TemplateError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(
            f,
            "template error {:?} at byte {}",
            self.kind, self.byte_offset
        )?;
        if !self.file_path.is_empty() {
            write!(f, " in {}", self.file_path)?;
        }
        Ok(())
    }
}

impl std::error::Error for TemplateError {}

fn invalid() -> TemplateError {
    TemplateError {
        kind: ErrorKind::InvalidArgument,
        byte_offset: 0,
        tag: None,
        file_path: String::new(),
    }
}

/// Runs one of the diagnostic render calls and converts its outcome.
fn run(
    context_json: Option<&str>,
    call: impl FnOnce(*const sys::cJSON, *mut sys::cwist_template_error_t) -> *mut sys::cwist_sstring,
) -> Result<String, TemplateError> {
    let context = context_json
        .map(|c| JsonIn::parse(c, "template context"))
        .transpose()
        .map_err(|_| invalid())?;
    // SAFETY: an all-zero diagnostic is CWIST_TEMPLATE_ERROR_NONE.
    let mut error: Box<sys::cwist_template_error_t> = Box::new(unsafe { std::mem::zeroed() });
    let rendered = call(
        context
            .as_ref()
            .map_or(std::ptr::null(), |c| c.as_ptr().cast_const()),
        &mut *error,
    );
    // SAFETY: the result is NULL or an sstring this call owns.
    if let Some(out) = unsafe { take_sstring(rendered) } {
        return Ok(String::from_utf8_lossy(&out).into_owned());
    }
    let kind = match error.code {
        sys::CWIST_TEMPLATE_ERROR_INVALID_ARGUMENT => ErrorKind::InvalidArgument,
        sys::CWIST_TEMPLATE_ERROR_UNCLOSED_TAG => ErrorKind::UnclosedTag,
        sys::CWIST_TEMPLATE_ERROR_UNCLOSED_BLOCK => ErrorKind::UnclosedBlock,
        sys::CWIST_TEMPLATE_ERROR_DEPTH => ErrorKind::Depth,
        sys::CWIST_TEMPLATE_ERROR_IO => ErrorKind::Io,
        sys::CWIST_TEMPLATE_ERROR_NO_MEMORY => ErrorKind::NoMemory,
        sys::CWIST_TEMPLATE_ERROR_FORBIDDEN => ErrorKind::Forbidden,
        _ => ErrorKind::Other,
    };
    let tag = (!error.tag_type.is_null()).then(|| {
        // SAFETY: tag_type is NULL or a static C string.
        unsafe { CStr::from_ptr(error.tag_type) }
            .to_string_lossy()
            .into_owned()
    });
    let last = error.file_path.len() - 1;
    error.file_path[last] = 0;
    // SAFETY: the array is NUL-terminated (forced above).
    let file_path = unsafe { CStr::from_ptr(error.file_path.as_ptr() as *const c_char) }
        .to_string_lossy()
        .into_owned();
    Err(TemplateError {
        kind,
        byte_offset: error.byte_offset,
        tag,
        file_path,
    })
}

/// Renders a template string. `context_json` is the JSON object the
/// template reads its values from. `{% include %}` paths are not
/// confined; use [`render_rooted`] when the template is not trusted.
pub fn render(template: &str, context_json: Option<&str>) -> Result<String, TemplateError> {
    let template = cstr(template, "template").map_err(|_| invalid())?;
    run(context_json, |context, error| {
        // SAFETY: the template and context are live for the call; error
        // is writable; the result is owned by the caller.
        unsafe { sys::cwist_template_render_ex(template.as_ptr(), context, error) }
    })
}

/// Renders a template file. Relative includes resolve against the
/// directory of the including file.
pub fn render_file(path: &str, context_json: Option<&str>) -> Result<String, TemplateError> {
    let path = cstr(path, "template path").map_err(|_| invalid())?;
    run(context_json, |context, error| {
        // SAFETY: as in render.
        unsafe { sys::cwist_template_render_file_ex(path.as_ptr(), context, error) }
    })
}

/// Renders a template string whose `{% include %}` files must lie inside
/// the existing directory `include_root` (after resolving symlinks and
/// `..`); relative includes resolve against it. An include outside the
/// root fails with [`ErrorKind::Forbidden`].
pub fn render_rooted(
    template: &str,
    context_json: Option<&str>,
    include_root: &str,
) -> Result<String, TemplateError> {
    let template = cstr(template, "template").map_err(|_| invalid())?;
    let root = cstr(include_root, "include root").map_err(|_| invalid())?;
    run(context_json, |context, error| {
        // SAFETY: as in render; the root is live for the call.
        unsafe {
            sys::cwist_template_render_rooted(template.as_ptr(), context, root.as_ptr(), error)
        }
    })
}

/// Renders a template file whose nested includes must lie inside
/// `include_root`. The file itself is opened as given.
pub fn render_file_rooted(
    path: &str,
    context_json: Option<&str>,
    include_root: &str,
) -> Result<String, TemplateError> {
    let path = cstr(path, "template path").map_err(|_| invalid())?;
    let root = cstr(include_root, "include root").map_err(|_| invalid())?;
    run(context_json, |context, error| {
        // SAFETY: as in render_rooted.
        unsafe {
            sys::cwist_template_render_file_rooted(path.as_ptr(), context, root.as_ptr(), error)
        }
    })
}
