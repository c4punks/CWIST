//! Validation of JSON and form input.
//!
//! * [`Schema`]: strict validation ([`Schema::validate`],
//!   [`Schema::parse`]), alias and type alignment ([`Schema::align`]) and
//!   the self-healing JSON recovery ([`heal`]).
//! * [`BindSchema`]: typed extraction of request fields with rules
//!   ([`Request::bind_json`], [`Request::bind_form`],
//!   [`Request::bind_query`]).

use crate::db::Db;
use crate::http::{Request, Response};
use crate::support::{catch_leak, cstr, take_json, JsonIn};
use crate::Error;
use cwist_sys as sys;
use std::ffi::{c_void, CStr, CString};
use std::os::raw::{c_char, c_int};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;

/// Text of a fixed-size, NUL-terminated C character array.
fn array_text(chars: &[c_char]) -> String {
    let bytes: Vec<u8> = chars
        .iter()
        .take_while(|&&c| c != 0)
        .map(|&c| c as u8)
        .collect();
    String::from_utf8_lossy(&bytes).into_owned()
}

/// One validation failure.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FieldError {
    /// The field, or `"(root)"` for the document as a whole.
    pub field: String,
    /// What is wrong with it.
    pub message: String,
}

// ---------------------------------------------------------------------
// Schema: strict validation, alignment, healing
// ---------------------------------------------------------------------

/// The JSON type a schema field must have.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[allow(missing_docs)]
pub enum FieldType {
    String,
    Int,
    Float,
    Bool,
    Object,
    Array,
}

/// The most alternative names one field can have.
pub const MAX_ALIASES: usize = sys::CWIST_SCHEMA_MAX_ALIASES as usize - 1;

/// The fields a JSON object must or may have, with their types. Used for
/// strict validation and as the target of alignment and healing.
///
/// `Send + Sync`: immutable once built.
pub struct Schema {
    fields: Vec<sys::cwist_schema_field_t>,
    /// The strings the field descriptors point at.
    _strings: Vec<CString>,
}

// SAFETY: the descriptors point only into `_strings`, which the schema
// owns and never changes.
unsafe impl Send for Schema {}
// SAFETY: as above.
unsafe impl Sync for Schema {}

impl Default for Schema {
    fn default() -> Self {
        Schema::new()
    }
}

impl Schema {
    /// An empty schema.
    pub fn new() -> Schema {
        Schema {
            fields: Vec::new(),
            _strings: Vec::new(),
        }
    }

    /// Adds a field.
    pub fn field(self, name: &str, ty: FieldType, required: bool) -> Result<Schema, Error> {
        self.field_with_aliases(name, &[], ty, required)
    }

    /// Adds a field with alternative names that alignment and healing
    /// rename to `name` (at most [`MAX_ALIASES`]).
    pub fn field_with_aliases(
        mut self,
        name: &str,
        aliases: &[&str],
        ty: FieldType,
        required: bool,
    ) -> Result<Schema, Error> {
        if aliases.len() > MAX_ALIASES {
            return Err(Error::Call("too many schema field aliases"));
        }
        let name = cstr(name, "field name")?;
        let mut raw = sys::cwist_schema_field_t {
            // A CString's heap buffer does not move when the value does.
            name: name.as_ptr(),
            aliases: [ptr::null(); sys::CWIST_SCHEMA_MAX_ALIASES as usize],
            type_: match ty {
                FieldType::String => sys::CWIST_FIELD_STRING,
                FieldType::Int => sys::CWIST_FIELD_INT,
                FieldType::Float => sys::CWIST_FIELD_FLOAT,
                FieldType::Bool => sys::CWIST_FIELD_BOOL,
                FieldType::Object => sys::CWIST_FIELD_OBJECT,
                FieldType::Array => sys::CWIST_FIELD_ARRAY,
            },
            required,
        };
        self._strings.push(name);
        for (slot, alias) in raw.aliases.iter_mut().zip(aliases) {
            let alias = cstr(alias, "field alias")?;
            *slot = alias.as_ptr();
            self._strings.push(alias);
        }
        self.fields.push(raw);
        Ok(self)
    }

    /// The C descriptor, valid while `self` is borrowed.
    fn raw(&self) -> sys::cwist_schema_t {
        sys::cwist_schema_t {
            fields: self.fields.as_ptr(),
            field_count: c_int::try_from(self.fields.len()).unwrap_or(c_int::MAX),
        }
    }

    /// Checks JSON text against the schema without changing it: every
    /// required field is present and every known field has its type. No
    /// coercion happens.
    pub fn validate(&self, json: &str) -> Result<(), SchemaErrors> {
        let Ok(tree) = JsonIn::parse(json, "JSON") else {
            return Err(SchemaErrors::synthetic(
                "(root)",
                "JSON parse error: invalid syntax",
            ));
        };
        let schema = self.raw();
        // SAFETY: the tree and the schema are live for the call.
        let result = Box::new(unsafe { sys::cwist_zod_validate(tree.as_ptr(), &schema) });
        SchemaErrors::check(result)
    }

    /// Parses and validates JSON text in one step and returns it in
    /// compact form.
    pub fn parse(&self, raw: &str) -> Result<String, SchemaErrors> {
        let Ok(text) = cstr(raw, "JSON") else {
            return Err(SchemaErrors::synthetic(
                "(root)",
                "embedded NUL is not allowed",
            ));
        };
        let schema = self.raw();
        let mut out = ptr::null_mut();
        // SAFETY: the text and schema are live for the call; `out`
        // receives a tree this call owns.
        let result = Box::new(unsafe { sys::cwist_zod_parse(text.as_ptr(), &schema, &mut out) });
        // SAFETY: out is NULL or a new tree nothing else owns.
        let json = unsafe { take_json(out) };
        SchemaErrors::check(result)?;
        json.ok_or_else(|| SchemaErrors::synthetic("(root)", "no document"))
    }

    /// Renames aliased or fuzzily matched field names to their canonical
    /// names and coerces values to the declared types (`"123"` to `123`
    /// for an integer field).
    pub fn align(&self, json: &str) -> Result<Aligned, Error> {
        let tree = JsonIn::parse(json, "JSON")?;
        let schema = self.raw();
        let mut log = [0 as c_char; sys::CWIST_HEAL_LOG_MAX as usize];
        // SAFETY: the tree is modified in place and stays owned by the
        // guard; the log buffer has the size passed.
        let changed = unsafe {
            sys::cwist_json_schema_align(tree.as_ptr(), &schema, log.as_mut_ptr(), log.len())
        };
        let changed =
            usize::try_from(changed).map_err(|_| Error::Call("cwist_json_schema_align"))?;
        // SAFETY: the tree is live; printing does not consume it.
        let text = unsafe { crate::support::print_json(tree.as_ptr()) }
            .ok_or(Error::Call("cwist_json_schema_align"))?;
        Ok(Aligned {
            json: text,
            changed,
            log: array_text(&log),
        })
    }
}

/// The outcome of [`Schema::align`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Aligned {
    /// The aligned document, compact.
    pub json: String,
    /// The number of fields renamed or coerced.
    pub changed: usize,
    /// A description of the changes.
    pub log: String,
}

/// The failures of a strict validation.
pub struct SchemaErrors {
    list: Vec<FieldError>,
    raw: Option<Box<sys::cwist_zod_result_t>>,
}

impl SchemaErrors {
    fn synthetic(field: &str, message: &str) -> SchemaErrors {
        SchemaErrors {
            list: vec![FieldError {
                field: field.to_owned(),
                message: message.to_owned(),
            }],
            raw: None,
        }
    }

    fn check(result: Box<sys::cwist_zod_result_t>) -> Result<(), SchemaErrors> {
        if result.valid {
            return Ok(());
        }
        let count = usize::try_from(result.error_count)
            .unwrap_or(0)
            .min(result.errors.len());
        let list = result.errors[..count]
            .iter()
            .map(|e| FieldError {
                field: array_text(&e.field),
                message: array_text(&e.message),
            })
            .collect();
        Err(SchemaErrors {
            list,
            raw: Some(result),
        })
    }

    /// The failures, at most 32.
    pub fn errors(&self) -> &[FieldError] {
        &self.list
    }

    /// Prints the failures to stderr in CWIST's format.
    pub fn print(&self) {
        match &self.raw {
            // SAFETY: the result is a live value CWIST filled in.
            Some(raw) => unsafe { sys::cwist_zod_print_errors(&**raw) },
            None => {
                for e in &self.list {
                    eprintln!("[zod] {}: {}", e.field, e.message);
                }
            }
        }
    }
}

impl std::fmt::Debug for SchemaErrors {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_list().entries(&self.list).finish()
    }
}

impl std::fmt::Display for SchemaErrors {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        for (i, e) in self.list.iter().enumerate() {
            if i > 0 {
                f.write_str("; ")?;
            }
            write!(f, "{}: {}", e.field, e.message)?;
        }
        Ok(())
    }
}

impl std::error::Error for SchemaErrors {}

/// A deep-recovery function for [`heal`]: given the damaged input, it
/// returns repaired JSON text or `None`.
pub type DeepHeal<'a> = &'a (dyn Fn(&str) -> Option<String> + Sync);

/// Settings of [`heal`].
#[derive(Clone, Copy, Default)]
pub struct HealOptions<'a> {
    /// The lowest confidence (0 to 1) at which a recovery is accepted;
    /// 0 selects the default of 0.8.
    pub threshold: f64,
    /// The schema for alias and type alignment.
    pub schema: Option<&'a Schema>,
    /// Called only when the syntax and schema levels both fail (for
    /// example a model-backed repair). A panic in it counts as `None`.
    pub deep: Option<DeepHeal<'a>>,
}

/// The outcome of [`heal`].
#[derive(Debug, Clone, PartialEq)]
pub struct Healed {
    /// The usable JSON text; `None` when recovery failed or stayed below
    /// the threshold.
    pub json: Option<String>,
    /// Whether the input had to be changed.
    pub healed: bool,
    /// The level reached: 0 none, 1 syntax, 2 schema, 3 deep recovery.
    pub level: u8,
    /// The estimated confidence in the result, 0 to 1.
    pub confidence: f64,
    /// A description of the changes.
    pub log: String,
}

extern "C" {
    /// The C library's `malloc`. Declared here and not through cwist-sys:
    /// bindgen emits its parameter as `c_ulong`, which current compilers
    /// flag as a suspicious redefinition of a runtime symbol.
    fn malloc(size: usize) -> *mut c_void;
}

unsafe extern "C" fn deep_tramp(
    broken: *const c_char,
    _schema: *const sys::cwist_schema_t,
    userdata: *mut c_void,
) -> *mut c_char {
    if broken.is_null() || userdata.is_null() {
        return ptr::null_mut();
    }
    // SAFETY: userdata points at the `DeepHeal` of the running call;
    // broken is a C string for this callback.
    let (f, broken) = unsafe {
        (
            *userdata.cast::<DeepHeal<'_>>(),
            CStr::from_ptr(broken).to_string_lossy(),
        )
    };
    let repaired = match catch_unwind(AssertUnwindSafe(|| f(&broken))) {
        Ok(repaired) => repaired,
        Err(payload) => {
            std::mem::forget(payload);
            None
        }
    };
    let Some(repaired) = repaired.and_then(|r| CString::new(r).ok()) else {
        return ptr::null_mut();
    };
    let bytes = repaired.as_bytes_with_nul();
    // CWIST releases the result with free(), so it must come from the C
    // library's malloc.
    // SAFETY: malloc returns NULL or a buffer of the requested size, and
    // the copy stays within both buffers.
    unsafe {
        let out = malloc(bytes.len()).cast::<u8>();
        if !out.is_null() {
            ptr::copy_nonoverlapping(bytes.as_ptr(), out, bytes.len());
        }
        out.cast()
    }
}

/// Runs `call` with the C form of `options`.
fn with_heal_config<R>(
    options: Option<&HealOptions<'_>>,
    call: impl FnOnce(*const sys::cwist_heal_config_t) -> R,
) -> R {
    let Some(options) = options else {
        return call(ptr::null());
    };
    let schema = options.schema.map(Schema::raw);
    let deep = options.deep;
    let config = sys::cwist_heal_config_t {
        threshold: options.threshold,
        schema: schema.as_ref().map_or(ptr::null(), |s| s as *const _),
        sllm_fn: deep.as_ref().map(|_| deep_tramp as _),
        sllm_userdata: deep.as_ref().map_or(ptr::null_mut(), |d| {
            (d as *const DeepHeal<'_>).cast_mut().cast()
        }),
    };
    call(&config)
}

/// Repairs damaged JSON text in up to three levels: syntax (BOM, line
/// comments, trailing commas, unbalanced brackets), schema alignment, and
/// the optional deep-recovery function. Valid input comes back unchanged
/// (after alignment when a schema is given).
pub fn heal(input: &str, options: Option<&HealOptions<'_>>) -> Result<Healed, Error> {
    let input = cstr(input, "JSON")?;
    let mut result = with_heal_config(options, |config| {
        // SAFETY: the input and the configuration (with its schema and
        // callback context) are live for the call.
        unsafe { sys::cwist_json_heal(input.as_ptr(), config) }
    });
    let json = (!result.json.is_null()).then(|| {
        // SAFETY: a non-NULL json is a C string owned by the result.
        unsafe { CStr::from_ptr(result.json) }
            .to_string_lossy()
            .into_owned()
    });
    let healed = Healed {
        json,
        healed: result.healed,
        level: u8::try_from(result.level).unwrap_or(0),
        confidence: result.confidence,
        log: array_text(&result.log),
    };
    // SAFETY: the result came from cwist_json_heal and is freed once.
    unsafe { sys::cwist_heal_result_free(&mut result) };
    Ok(healed)
}

impl Db {
    /// Heals `json` ([`heal`]), validates it strictly against `schema`
    /// when one is given, and inserts it as one row of `table`. The table
    /// name is placed in the SQL verbatim.
    pub fn insert_healed(
        &self,
        table: &str,
        json: &str,
        schema: Option<&Schema>,
        options: Option<&HealOptions<'_>>,
    ) -> Result<(), Error> {
        let table = cstr(table, "table name")?;
        let json = cstr(json, "JSON")?;
        let schema = schema.map(Schema::raw);
        let err = with_heal_config(options, |config| {
            // SAFETY: the handle, strings, schema and configuration are
            // live for the call.
            unsafe {
                sys::cwist_db_insert_healed(
                    self.raw_ptr(),
                    table.as_ptr(),
                    json.as_ptr(),
                    schema.as_ref().map_or(ptr::null(), |s| s as *const _),
                    config,
                )
            }
        });
        if crate::http::consume(err) {
            Ok(())
        } else {
            Err(Error::Database)
        }
    }

    /// Runs a query and returns, as a JSON array, only the rows that pass
    /// strict validation against `schema` (all rows without one).
    pub fn query_strict(&self, sql: &str, schema: Option<&Schema>) -> Result<String, Error> {
        let sql = cstr(sql, "SQL statement")?;
        let schema = schema.map(Schema::raw);
        let mut result = ptr::null_mut();
        // SAFETY: the handle, SQL and schema are live for the call;
        // `result` receives a tree this call owns.
        let err = unsafe {
            sys::cwist_db_query_strict(
                self.raw_ptr(),
                sql.as_ptr(),
                &mut result,
                schema.as_ref().map_or(ptr::null(), |s| s as *const _),
            )
        };
        // SAFETY: result is NULL or a new tree nothing else owns.
        let json = unsafe { take_json(result) };
        if !crate::http::consume(err) {
            return Err(Error::Database);
        }
        json.ok_or(Error::Database)
    }
}

// ---------------------------------------------------------------------
// Request binding
// ---------------------------------------------------------------------

type CustomRule = Box<dyn Fn(&str) -> bool + Send + Sync>;

enum Kind {
    Bool,
    Int,
    UInt,
    Float,
    Text(usize),
    Json,
}

enum Rule {
    Required,
    MinLen(usize),
    MaxLen(usize),
    Pattern(String),
    Email,
    Custom(CustomRule),
}

/// One field of a [`BindSchema`]: the key, the type to convert to and the
/// rules the raw value must pass.
///
/// Only [`BindField::required`] tests presence. When the key is absent
/// from the payload (or is JSON `null`), every other rule is skipped and
/// the field gets the zero value of its type. The other rules run on any
/// value that is sent, an empty string included.
pub struct BindField {
    key: String,
    kind: Kind,
    rules: Vec<(Rule, Option<String>)>,
}

impl BindField {
    fn new(key: &str, kind: Kind) -> BindField {
        BindField {
            key: key.to_owned(),
            kind,
            rules: Vec::new(),
        }
    }

    /// A boolean: `true`, `false`, `1` or `0`.
    pub fn bool(key: &str) -> BindField {
        BindField::new(key, Kind::Bool)
    }

    /// A signed 64-bit integer.
    pub fn int(key: &str) -> BindField {
        BindField::new(key, Kind::Int)
    }

    /// An unsigned 64-bit integer.
    pub fn uint(key: &str) -> BindField {
        BindField::new(key, Kind::UInt)
    }

    /// A floating-point number.
    pub fn float(key: &str) -> BindField {
        BindField::new(key, Kind::Float)
    }

    /// Text of at most `max_bytes` bytes; a longer value is cut there
    /// (use [`BindField::max_len`] to reject it instead).
    pub fn string(key: &str, max_bytes: usize) -> BindField {
        BindField::new(key, Kind::Text(max_bytes))
    }

    /// A nested JSON object or array, returned as JSON text.
    pub fn json(key: &str) -> BindField {
        BindField::new(key, Kind::Json)
    }

    fn rule(mut self, rule: Rule) -> BindField {
        self.rules.push((rule, None));
        self
    }

    /// The field must be present and not empty.
    pub fn required(self) -> BindField {
        self.rule(Rule::Required)
    }

    /// At least `n` characters.
    pub fn min_len(self, n: usize) -> BindField {
        self.rule(Rule::MinLen(n))
    }

    /// At most `n` characters.
    pub fn max_len(self, n: usize) -> BindField {
        self.rule(Rule::MaxLen(n))
    }

    /// A number of at least `min`.
    ///
    /// The C rule for this stores a `long double`, which Rust cannot
    /// write portably, so the check runs as a custom rule in Rust with
    /// the same outcome.
    pub fn min_value(mut self, min: f64) -> BindField {
        let check: CustomRule =
            Box::new(move |v| v.parse::<f64>().is_ok_and(|v| v.is_finite() && v >= min));
        self.rules.push((
            Rule::Custom(check),
            Some(format!("value too small: minimum value is {min}")),
        ));
        self
    }

    /// A number of at most `max`. See [`BindField::min_value`].
    pub fn max_value(mut self, max: f64) -> BindField {
        let check: CustomRule =
            Box::new(move |v| v.parse::<f64>().is_ok_and(|v| v.is_finite() && v <= max));
        self.rules.push((
            Rule::Custom(check),
            Some(format!("value too large: maximum value is {max}")),
        ));
        self
    }

    /// The whole value must match a POSIX extended regular expression.
    pub fn pattern(self, regex: &str) -> BindField {
        self.rule(Rule::Pattern(regex.to_owned()))
    }

    /// The value must look like an ASCII email address.
    pub fn email(self) -> BindField {
        self.rule(Rule::Email)
    }

    /// The value must satisfy `check`. A panic in it fails the rule. It
    /// is not called for a field that is absent.
    pub fn custom(self, check: impl Fn(&str) -> bool + Send + Sync + 'static) -> BindField {
        self.rule(Rule::Custom(Box::new(check)))
    }

    /// Replaces the error message of the rule added last.
    pub fn message(mut self, text: &str) -> BindField {
        if let Some(last) = self.rules.last_mut() {
            last.1 = Some(text.to_owned());
        }
        self
    }
}

unsafe extern "C" fn custom_tramp(value: *const c_char, len: usize, ctx: *mut c_void) -> bool {
    if value.is_null() || ctx.is_null() {
        return false;
    }
    // SAFETY: ctx points at a CustomRule owned by the schema in use;
    // value holds len bytes for this callback.
    let (check, value) = unsafe {
        (
            &*ctx.cast::<CustomRule>(),
            crate::support::bytes(value, len),
        )
    };
    let Ok(value) = std::str::from_utf8(value) else {
        return false;
    };
    let mut passed = false;
    catch_leak(|| passed = check(value));
    passed
}

/// Describes the fields to take from a request and how to check them.
///
/// `Send + Sync`: immutable once built, so one schema can serve every
/// request (for example from a `static` or an `Arc`).
pub struct BindSchema {
    fields: Vec<sys::cwist_bind_field_t>,
    kinds: Vec<(String, Kind, usize)>,
    words: usize,
    /// Everything the C descriptors point at.
    _rules: Vec<Vec<sys::cwist_bind_rule_t>>,
    _strings: Vec<CString>,
    // Boxed: the C rules hold each closure's address, which must not
    // change when the Vec grows.
    #[allow(clippy::vec_box)]
    _customs: Vec<Box<CustomRule>>,
}

// SAFETY: the descriptors point only into data the schema owns and never
// changes; the custom rules are Send + Sync.
unsafe impl Send for BindSchema {}
// SAFETY: as above.
unsafe impl Sync for BindSchema {}

impl BindSchema {
    /// Builds a schema. Fails for a key or text with a NUL byte, an empty
    /// key, a zero-capacity string, or more than 31 rules on one field.
    pub fn new(fields: Vec<BindField>) -> Result<BindSchema, Error> {
        let mut schema = BindSchema {
            fields: Vec::with_capacity(fields.len()),
            kinds: Vec::with_capacity(fields.len()),
            words: 0,
            _rules: Vec::new(),
            _strings: Vec::new(),
            _customs: Vec::new(),
        };
        for field in fields {
            if field.key.is_empty() {
                return Err(Error::Call("empty bind field key"));
            }
            if field.rules.len() >= sys::CWIST_BIND_MAX_ERRORS as usize {
                return Err(Error::Call("too many bind rules"));
            }
            let key = cstr(&field.key, "field key")?;
            // Every value gets whole 8-byte words in the output buffer,
            // so each is aligned for its type.
            let (target_type, size) = match field.kind {
                Kind::Bool => (sys::CWIST_BIND_BOOL, std::mem::size_of::<bool>()),
                Kind::Int => (sys::CWIST_BIND_INT, 8),
                Kind::UInt => (sys::CWIST_BIND_UINT, 8),
                Kind::Float => (sys::CWIST_BIND_DOUBLE, 8),
                Kind::Text(0) => return Err(Error::Call("zero-capacity bind string")),
                Kind::Text(max) => {
                    if max >= isize::MAX as usize {
                        return Err(Error::Call("bind string too large"));
                    }
                    (
                        sys::CWIST_BIND_STRING,
                        max.checked_add(1)
                            .ok_or(Error::Call("bind string too large"))?,
                    )
                }
                Kind::Json => (
                    sys::CWIST_BIND_JSON_OBJECT,
                    std::mem::size_of::<*mut sys::cJSON>(),
                ),
            };
            let offset = schema
                .words
                .checked_mul(8)
                .ok_or(Error::Call("bind schema too large"))?;
            let field_words = size
                .checked_add(7)
                .map(|n| n / 8)
                .ok_or(Error::Call("bind schema too large"))?;
            let next_words = schema
                .words
                .checked_add(field_words)
                .ok_or(Error::Call("bind schema too large"))?;
            match next_words.checked_mul(8) {
                Some(bytes) if bytes <= isize::MAX as usize => {}
                _ => return Err(Error::Call("bind schema too large")),
            }
            schema.words = next_words;

            let mut rules = Vec::with_capacity(field.rules.len() + 1);
            for (rule, message) in field.rules {
                // SAFETY: an all-zero rule is a valid value to fill in.
                let mut raw: sys::cwist_bind_rule_t = unsafe { std::mem::zeroed() };
                match rule {
                    Rule::Required => raw.type_ = sys::CWIST_BIND_RULE_REQUIRED,
                    Rule::MinLen(n) => {
                        raw.type_ = sys::CWIST_BIND_RULE_MIN_LEN;
                        raw.u.min_len = n;
                    }
                    Rule::MaxLen(n) => {
                        raw.type_ = sys::CWIST_BIND_RULE_MAX_LEN;
                        raw.u.max_len = n;
                    }
                    Rule::Pattern(regex) => {
                        let regex = cstr(&regex, "pattern")?;
                        raw.type_ = sys::CWIST_BIND_RULE_REGEX;
                        raw.u.pattern = regex.as_ptr();
                        schema._strings.push(regex);
                    }
                    Rule::Email => raw.type_ = sys::CWIST_BIND_RULE_EMAIL,
                    Rule::Custom(check) => {
                        let check = Box::new(check);
                        raw.type_ = sys::CWIST_BIND_RULE_CUSTOM;
                        raw.u.custom = sys::cwist_bind_rule__bindgen_ty_1__bindgen_ty_1 {
                            fn_: Some(custom_tramp),
                            ctx: (&*check as *const CustomRule).cast_mut().cast(),
                        };
                        schema._customs.push(check);
                    }
                }
                if let Some(message) = message {
                    let message = cstr(&message, "error message")?;
                    raw.error_message = message.as_ptr();
                    schema._strings.push(message);
                }
                rules.push(raw);
            }
            let (rules_ptr, rule_count) = if rules.is_empty() {
                (ptr::null(), 0)
            } else {
                // The list ends with the sentinel type (cwist_bind_rule_type_t)-1.
                // Using `(-1i32) as cwist_bind_rule_type_t` works whether the C
                // enum is signed (i32 on MSVC) or unsigned (u32 on Unix).
                // SAFETY: an all-zero rule is a valid value to fill in.
                let mut end: sys::cwist_bind_rule_t = unsafe { std::mem::zeroed() };
                end.type_ = (-1i32) as sys::cwist_bind_rule_type_t;
                rules.push(end);
                // The Vec's heap buffer does not move when the Vec does.
                (rules.as_ptr(), rules.len())
            };
            schema.fields.push(sys::cwist_bind_field_t {
                json_key: key.as_ptr(),
                target_type,
                target_offset: offset,
                target_size: size,
                rules: rules_ptr,
                rule_count,
            });
            schema._rules.push(rules);
            schema._strings.push(key);
            schema.kinds.push((field.key, field.kind, offset));
        }
        Ok(schema)
    }

    /// Runs one of the C bind calls into a fresh output buffer and reads
    /// the values back.
    fn run(
        &self,
        call: impl FnOnce(*const sys::cwist_bind_schema_t, *mut c_void) -> bool,
    ) -> Option<Bound> {
        let struct_size = self
            .words
            .checked_mul(8)
            .expect("bind schema size exceeds usize");
        let raw = sys::cwist_bind_schema_t {
            fields: self.fields.as_ptr(),
            field_count: self.fields.len(),
            struct_size,
        };
        // u64 words: aligned for every target type; at least one word so
        // the pointer is never dangling.
        let mut buffer = vec![0u64; self.words.max(1)];
        let base = buffer.as_mut_ptr().cast::<u8>();
        let ok = call(&raw, base.cast());
        if !ok {
            // Drain/free any owned cJSON trees written before failure without
            // constructing BoundValue::Text slices via from_raw_parts.
            for (_, kind, offset) in &self.kinds {
                if matches!(kind, Kind::Json) {
                    // SAFETY: offset lies inside the buffer (checked in new);
                    // the slot holds NULL or an owned cJSON tree.
                    unsafe {
                        let tree = base.add(*offset).cast::<*mut sys::cJSON>().read();
                        if !tree.is_null() {
                            sys::cJSON_Delete(tree);
                        }
                    }
                }
            }
            return None;
        }
        let mut values = Vec::with_capacity(self.kinds.len());
        for (key, kind, offset) in &self.kinds {
            // SAFETY: offset and the size of each kind lie inside the
            // buffer (computed in new); C wrote a value of the kind's
            // type there or left the zero bytes, which are valid for
            // every kind.
            let value = unsafe {
                let at = base.add(*offset);
                match kind {
                    Kind::Bool => BoundValue::Bool(*at != 0),
                    Kind::Int => BoundValue::Int(at.cast::<i64>().read()),
                    Kind::UInt => BoundValue::UInt(at.cast::<u64>().read()),
                    Kind::Float => BoundValue::Float(at.cast::<f64>().read()),
                    Kind::Text(max) => {
                        let bytes = std::slice::from_raw_parts(at, *max + 1);
                        let end = bytes.iter().position(|&b| b == 0).unwrap_or(*max);
                        BoundValue::Text(String::from_utf8_lossy(&bytes[..end]).into_owned())
                    }
                    // The tree is owned by the caller of the bind call.
                    Kind::Json => BoundValue::Json(take_json(at.cast::<*mut sys::cJSON>().read())),
                }
            };
            values.push((key.clone(), value));
        }
        Some(Bound { values })
    }
}

/// A converted field value.
#[derive(Debug, Clone, PartialEq)]
pub enum BoundValue {
    /// From [`BindField::bool`].
    Bool(bool),
    /// From [`BindField::int`].
    Int(i64),
    /// From [`BindField::uint`].
    UInt(u64),
    /// From [`BindField::float`].
    Float(f64),
    /// From [`BindField::string`].
    Text(String),
    /// From [`BindField::json`]: the JSON text, `None` when absent.
    Json(Option<String>),
}

/// The values of a successful bind, in schema order. A field that was
/// absent (and not required) has the zero value of its type: `false`,
/// `0`, `""` or `Json(None)`.
#[derive(Debug, Clone, PartialEq)]
pub struct Bound {
    values: Vec<(String, BoundValue)>,
}

impl Bound {
    /// The value of the field `key`.
    pub fn get(&self, key: &str) -> Option<&BoundValue> {
        self.values.iter().find(|(k, _)| k == key).map(|(_, v)| v)
    }

    /// A boolean field.
    pub fn bool(&self, key: &str) -> Option<bool> {
        match self.get(key)? {
            BoundValue::Bool(v) => Some(*v),
            _ => None,
        }
    }

    /// A signed integer field.
    pub fn int(&self, key: &str) -> Option<i64> {
        match self.get(key)? {
            BoundValue::Int(v) => Some(*v),
            _ => None,
        }
    }

    /// An unsigned integer field.
    pub fn uint(&self, key: &str) -> Option<u64> {
        match self.get(key)? {
            BoundValue::UInt(v) => Some(*v),
            _ => None,
        }
    }

    /// A floating-point field.
    pub fn float(&self, key: &str) -> Option<f64> {
        match self.get(key)? {
            BoundValue::Float(v) => Some(*v),
            _ => None,
        }
    }

    /// A text field.
    pub fn text(&self, key: &str) -> Option<&str> {
        match self.get(key)? {
            BoundValue::Text(v) => Some(v),
            _ => None,
        }
    }

    /// A nested JSON field, when present.
    pub fn json(&self, key: &str) -> Option<&str> {
        match self.get(key)? {
            BoundValue::Json(v) => v.as_deref(),
            _ => None,
        }
    }

    /// All fields in schema order.
    pub fn iter(&self) -> impl Iterator<Item = (&str, &BoundValue)> {
        self.values.iter().map(|(k, v)| (k.as_str(), v))
    }
}

/// The failures of a bind.
pub struct BindErrors {
    raw: Box<sys::cwist_bind_result_t>,
}

impl BindErrors {
    /// The failures, at most 32.
    pub fn errors(&self) -> Vec<FieldError> {
        let count = self.raw.error_count.min(self.raw.errors.len());
        self.raw.errors[..count]
            .iter()
            .map(|e| FieldError {
                field: array_text(&e.key),
                message: array_text(&e.message),
            })
            .collect()
    }

    /// Makes `res` a 400 response with the body
    /// `{"success":false,"errors":[{"field":..,"message":..},..]}`.
    pub fn write_response(&self, res: &mut Response<'_>) -> Result<(), Error> {
        let res = res.live()?;
        // SAFETY: the response is live and not deferred; the result is a
        // value CWIST filled in.
        unsafe { sys::cwist_bind_write_error_response(res, &*self.raw) };
        Ok(())
    }
}

impl std::fmt::Debug for BindErrors {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_list().entries(self.errors()).finish()
    }
}

impl std::fmt::Display for BindErrors {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        for (i, e) in self.errors().iter().enumerate() {
            if i > 0 {
                f.write_str("; ")?;
            }
            write!(f, "{}: {}", e.field, e.message)?;
        }
        Ok(())
    }
}

impl std::error::Error for BindErrors {}

type BindFn = unsafe extern "C" fn(
    *mut sys::cwist_http_request,
    *const sys::cwist_bind_schema_t,
    *mut c_void,
    *mut sys::cwist_bind_result_t,
) -> bool;

type BindOr400Fn = unsafe extern "C" fn(
    *mut sys::cwist_http_request,
    *mut sys::cwist_http_response,
    *const sys::cwist_bind_schema_t,
    *mut c_void,
) -> bool;

impl Request<'_> {
    fn bind_with(&self, schema: &BindSchema, bind: BindFn) -> Result<Bound, BindErrors> {
        // SAFETY: an all-zero result is a valid value; the call resets it.
        let mut result: Box<sys::cwist_bind_result_t> = Box::new(unsafe { std::mem::zeroed() });
        let bound = schema.run(|raw, out| {
            // SAFETY: the request is live and only read; the schema, the
            // output buffer (struct_size bytes) and the result are live
            // for the call.
            unsafe { bind(self.raw().as_ptr(), raw, out, &mut *result) }
        });
        bound.ok_or(BindErrors { raw: result })
    }

    fn bind_or_400(
        &self,
        res: &mut Response<'_>,
        schema: &BindSchema,
        bind: BindOr400Fn,
    ) -> Option<Bound> {
        let res = res.live().ok()?;
        schema.run(|raw, out| {
            // SAFETY: as in bind_with; the response is live and not
            // deferred.
            unsafe { bind(self.raw().as_ptr(), res, raw, out) }
        })
    }

    /// Takes the fields of `schema` from the JSON object in the body,
    /// checks their rules and converts them. Every failing field is
    /// reported.
    pub fn bind_json(&self, schema: &BindSchema) -> Result<Bound, BindErrors> {
        self.bind_with(schema, sys::cwist_app_req_bind_json)
    }

    /// As [`Request::bind_json`] for an
    /// `application/x-www-form-urlencoded` body.
    pub fn bind_form(&self, schema: &BindSchema) -> Result<Bound, BindErrors> {
        self.bind_with(schema, sys::cwist_app_req_bind_form)
    }

    /// As [`Request::bind_json`] for the URL query string.
    pub fn bind_query(&self, schema: &BindSchema) -> Result<Bound, BindErrors> {
        self.bind_with(schema, sys::cwist_app_req_bind_query)
    }

    /// As [`Request::bind_json`]; on failure `res` becomes the 400
    /// response of [`BindErrors::write_response`] and `None` is returned.
    pub fn bind_json_or_400(&self, res: &mut Response<'_>, schema: &BindSchema) -> Option<Bound> {
        self.bind_or_400(res, schema, sys::cwist_app_req_bind_json_or_400)
    }

    /// As [`Request::bind_query`]; on failure `res` becomes the 400
    /// response and `None` is returned.
    pub fn bind_query_or_400(&self, res: &mut Response<'_>, schema: &BindSchema) -> Option<Bound> {
        self.bind_or_400(res, schema, sys::cwist_app_req_bind_query_or_400)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn bind_schema_rejects_overflowing_string_sizes() {
        for bad in [
            usize::MAX,
            usize::MAX - 1,
            usize::MAX - 7,
            isize::MAX as usize,
            isize::MAX as usize - 1,
        ] {
            assert!(
                BindSchema::new(vec![BindField::string("a", bad)]).is_err(),
                "expected error for max_bytes = {bad}"
            );
        }
    }

    #[test]
    fn bind_schema_rejects_cumulative_size_above_isize_max() {
        let half = (isize::MAX as usize) / 2;
        let fields = vec![
            BindField::string("a", half),
            BindField::string("b", half + 8),
        ];
        assert!(BindSchema::new(fields).is_err());
    }

    #[test]
    fn bind_schema_accepts_normal_fields_and_returns_none_on_failure() {
        let schema = BindSchema::new(vec![
            BindField::bool("ok"),
            BindField::string("name", 32),
            BindField::int("count"),
        ])
        .expect("valid schema");
        // bool: 1 word, string(32) -> 33 bytes -> 5 words, int: 1 word.
        assert_eq!(schema.words, 7);
        assert_eq!(schema.fields[0].target_offset, 0);
        assert_eq!(schema.fields[1].target_offset, 8);
        assert_eq!(schema.fields[2].target_offset, 48);
        assert!(schema.run(|raw, _out| {
            assert_eq!(unsafe { (*raw).struct_size }, 56);
            false
        }).is_none());
    }
}
