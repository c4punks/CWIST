//! CSS helpers: color conversion, a design-system stylesheet generator,
//! minifying and bundling, and per-component class scoping.

use crate::support::{cstr, rc, take_sstring};
use crate::Error;
use cwist_sys as sys;
use std::ffi::CStr;
use std::os::raw::c_char;

/// # Safety
/// `s` is NULL or an sstring this call owns.
unsafe fn take_css(s: *mut sys::cwist_sstring, op: &'static str) -> Result<String, Error> {
    // SAFETY: guaranteed by the caller.
    let css = unsafe { take_sstring(s) }.ok_or(Error::Call(op))?;
    String::from_utf8(css).map_err(|_| Error::Utf8)
}

/// An RGB color.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct Rgb {
    /// Red.
    pub r: u8,
    /// Green.
    pub g: u8,
    /// Blue.
    pub b: u8,
}

/// An HSL color.
#[derive(Debug, Clone, Copy, PartialEq, Default)]
pub struct Hsl {
    /// Hue in degrees, 0 to 360.
    pub h: f32,
    /// Saturation, 0 to 1.
    pub s: f32,
    /// Lightness, 0 to 1.
    pub l: f32,
}

impl Rgb {
    fn to_sys(self) -> sys::cwist_color_rgb {
        sys::cwist_color_rgb {
            r: self.r,
            g: self.g,
            b: self.b,
        }
    }

    fn from_sys(c: sys::cwist_color_rgb) -> Rgb {
        Rgb {
            r: c.r,
            g: c.g,
            b: c.b,
        }
    }

    /// Parses `#RRGGBB`, `RRGGBB`, `#RGB` or `RGB`. Text that is not a
    /// color gives black, as in C.
    pub fn from_hex(hex: &str) -> Result<Rgb, Error> {
        let hex = cstr(hex, "color")?;
        // SAFETY: the string is valid for the call.
        Ok(Rgb::from_sys(unsafe {
            sys::cwist_color_hex_to_rgb(hex.as_ptr())
        }))
    }

    /// The color as `#RRGGBB`.
    pub fn to_hex(self) -> String {
        let mut out = [0 as c_char; 8];
        // SAFETY: out holds the 8 bytes the call writes, NUL included.
        unsafe { sys::cwist_color_rgb_to_hex(self.to_sys(), out.as_mut_ptr()) };
        out[7] = 0;
        // SAFETY: out is NUL-terminated.
        unsafe { CStr::from_ptr(out.as_ptr()) }
            .to_string_lossy()
            .into_owned()
    }

    /// The color in HSL.
    pub fn to_hsl(self) -> Hsl {
        // SAFETY: plain values.
        let hsl = unsafe { sys::cwist_color_rgb_to_hsl(self.to_sys()) };
        Hsl {
            h: hsl.h,
            s: hsl.s,
            l: hsl.l,
        }
    }
}

impl Hsl {
    /// The color in RGB.
    pub fn to_rgb(self) -> Rgb {
        let hsl = sys::cwist_color_hsl {
            h: self.h,
            s: self.s,
            l: self.l,
        };
        // SAFETY: plain values.
        Rgb::from_sys(unsafe { sys::cwist_color_hsl_to_rgb(hsl) })
    }
}

/// The parameters of the generated design system.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct CssConfig {
    /// The primary brand color.
    pub primary_color: Rgb,
    /// The secondary (accent) color.
    pub secondary_color: Rgb,
    /// The base border radius in pixels.
    pub roundness_px: f32,
    /// The base spacing unit in pixels.
    pub spacing_base_px: f32,
    /// Generate the dark palette.
    pub dark_mode: bool,
}

impl Default for CssConfig {
    /// The defaults of `cwist_css_config_init`.
    fn default() -> Self {
        // SAFETY: an all-zero config is a valid value; init overwrites it.
        let mut raw: sys::cwist_css_config = unsafe { std::mem::zeroed() };
        // SAFETY: raw is writable.
        unsafe { sys::cwist_css_config_init(&mut raw) };
        CssConfig {
            primary_color: Rgb::from_sys(raw.primary_color),
            secondary_color: Rgb::from_sys(raw.secondary_color),
            roundness_px: raw.roundness_px,
            spacing_base_px: raw.spacing_base_px,
            dark_mode: raw.is_dark_mode,
        }
    }
}

impl CssConfig {
    fn to_sys(self) -> sys::cwist_css_config {
        sys::cwist_css_config {
            primary_color: self.primary_color.to_sys(),
            secondary_color: self.secondary_color.to_sys(),
            roundness_px: self.roundness_px,
            spacing_base_px: self.spacing_base_px,
            is_dark_mode: self.dark_mode,
        }
    }

    /// The `:root` custom properties (colors with hover and active
    /// states, surfaces, radius, spacing).
    pub fn variables(&self) -> Result<String, Error> {
        let raw = self.to_sys();
        // SAFETY: raw is read for the call; the result is owned here.
        unsafe {
            take_css(
                sys::cwist_css_generate_variables(&raw),
                "cwist_css_generate_variables",
            )
        }
    }

    /// The utility classes of the design system.
    pub fn utility_classes(&self) -> Result<String, Error> {
        let raw = self.to_sys();
        // SAFETY: as in variables.
        unsafe {
            take_css(
                sys::cwist_css_generate_utility_classes(&raw),
                "cwist_css_generate_utility_classes",
            )
        }
    }

    /// The whole stylesheet: variables and utility classes.
    pub fn stylesheet(&self) -> Result<String, Error> {
        let raw = self.to_sys();
        // SAFETY: as in variables.
        unsafe {
            take_css(
                sys::cwist_css_generate_stylesheet(&raw),
                "cwist_css_generate_stylesheet",
            )
        }
    }
}

/// Minifies a stylesheet without changing its meaning: comments (except
/// `/*! ... */`) and insignificant whitespace are removed; strings and
/// `url(...)` are kept verbatim.
pub fn minify(css: &str) -> Result<String, Error> {
    let css = cstr(css, "stylesheet")?;
    // SAFETY: the string is valid for the call; the result is owned here.
    unsafe { take_css(sys::cwist_css_minify(css.as_ptr()), "cwist_css_minify") }
}

/// Joins stylesheets in order, each followed by a newline, and optionally
/// minifies the result. `@import` rules are not resolved.
pub fn bundle(parts: &[&str], minify: bool) -> Result<String, Error> {
    let parts = parts
        .iter()
        .map(|p| cstr(p, "stylesheet"))
        .collect::<Result<Vec<_>, _>>()?;
    let ptrs: Vec<*const c_char> = parts.iter().map(|p| p.as_ptr()).collect();
    // SAFETY: the array holds ptrs.len() valid strings (it may be empty,
    // in which case the pointer is not read); the result is owned here.
    unsafe {
        take_css(
            sys::cwist_css_bundle(
                if ptrs.is_empty() {
                    std::ptr::null()
                } else {
                    ptrs.as_ptr()
                },
                ptrs.len(),
                minify,
            ),
            "cwist_css_bundle",
        )
    }
}

/// Class names scoped to one component: `"btn"` becomes `"btn-a1b2c3d4"`,
/// with a suffix derived from the component name, so the rules of two
/// components cannot collide. Released on drop. Neither `Send` nor
/// `Sync`.
pub struct Scope {
    raw: Box<sys::cwist_css_scope>,
    _not_send: std::marker::PhantomData<*mut ()>,
}

impl Scope {
    /// A scope for the component `component_name`.
    pub fn new(component_name: &str) -> Result<Scope, Error> {
        let name = cstr(component_name, "component name")?;
        // SAFETY: an all-zero scope is the documented empty state.
        let mut raw: Box<sys::cwist_css_scope> = Box::new(unsafe { std::mem::zeroed() });
        // SAFETY: raw is writable storage that stays at this address; the
        // name is read during the call.
        unsafe { sys::cwist_css_scope_init(&mut *raw, name.as_ptr()) };
        Ok(Scope {
            raw,
            _not_send: std::marker::PhantomData,
        })
    }

    /// The scoped name of `base_class`, which also marks the class as
    /// used so [`Scope::stylesheet`] emits its rule. `base_class` must be
    /// a plain ASCII CSS identifier.
    pub fn class(&mut self, base_class: &str) -> Result<String, Error> {
        let base = cstr(base_class, "class name")?;
        // SAFETY: the scope is initialized; the result is NULL or a
        // scope-owned string, copied before the scope can change.
        let scoped = unsafe { sys::cwist_css_scope_class(&mut *self.raw, base.as_ptr()) };
        if scoped.is_null() {
            return Err(Error::Call("cwist_css_scope_class"));
        }
        // SAFETY: a non-NULL result is a C string.
        Ok(unsafe { CStr::from_ptr(scoped) }
            .to_string_lossy()
            .into_owned())
    }

    /// Sets the declarations of `base_class` (`"padding: 4px; color:
    /// red;"`), replacing earlier ones. The text is emitted verbatim: it
    /// is trusted, application-authored CSS. `<`, `{`, `}` and
    /// unterminated strings or comments are rejected.
    pub fn add_rule(&mut self, base_class: &str, declarations: &str) -> Result<(), Error> {
        let base = cstr(base_class, "class name")?;
        let declarations = cstr(declarations, "declarations")?;
        // SAFETY: the scope is initialized; both strings are copied.
        rc(
            unsafe {
                sys::cwist_css_scope_add_rule(&mut *self.raw, base.as_ptr(), declarations.as_ptr())
            },
            "cwist_css_scope_add_rule",
        )
    }

    /// One rule per class that was requested through [`Scope::class`]
    /// and has declarations, in first-seen order.
    pub fn stylesheet(&self) -> Result<String, Error> {
        // SAFETY: the scope is initialized; the result is owned here.
        unsafe {
            take_css(
                sys::cwist_css_scope_generate_stylesheet(&*self.raw),
                "cwist_css_scope_generate_stylesheet",
            )
        }
    }
}

impl Drop for Scope {
    fn drop(&mut self) {
        // SAFETY: the scope is initialized and owned by this value.
        unsafe { sys::cwist_css_scope_destroy(&mut *self.raw) };
    }
}
