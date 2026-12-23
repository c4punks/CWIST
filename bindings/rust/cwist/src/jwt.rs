//! JWT signing and verification: HMAC-SHA256, ES256 (ECDSA P-256) and
//! Ed25519, wrapping CWIST's implementation.

use crate::http::c_str;
use crate::support::CBuf;
use crate::Error;
use cwist_sys as sys;
use std::ffi::{c_char, c_long, CString};
use std::ptr::{self, NonNull};

fn nul_free(s: &str, what: &'static str) -> Result<CString, Error> {
    CString::new(s).map_err(|_| Error::InteriorNul(what))
}

/// Copies the signed token into an owned String; the C buffer is released
/// with cwist_free by the guard on every path.
fn take_token(raw: *mut c_char) -> Result<String, Error> {
    let token = CBuf::new(raw.cast(), sys::cwist_free).ok_or(Error::JwtSign)?;
    // SAFETY: token is a NUL-terminated string owned by the guard, live
    // until end of scope.
    Ok(unsafe { c_str(token.as_ptr().cast()) }
        .ok_or(Error::JwtSign)?
        .to_owned())
}

type VerifyFn = unsafe extern "C" fn(*const c_char, *const c_char) -> *mut sys::cwist_jwt_claims;

fn verify_with(verify_fn: VerifyFn, token: &str, key: &str) -> Result<Claims, Error> {
    let token = nul_free(token, "JWT token")?;
    let key = nul_free(key, "JWT key")?;
    // SAFETY: both strings outlive the call; NULL means verification failed.
    let raw = unsafe { verify_fn(token.as_ptr(), key.as_ptr()) };
    NonNull::new(raw)
        .map(|raw| Claims { raw })
        .ok_or(Error::InvalidToken)
}

/// Signs a JWT token with HMAC-SHA256, returning the compact
/// `header.payload.signature` form.
///
/// `claims_json` is the JSON object for the payload, e.g. `{"sub":"1"}`.
/// With `exp_seconds > 0`, `exp` (now + `exp_seconds`) and `iat` are added
/// unless the claims already have them; claims given in `claims_json` win.
/// With `exp_seconds <= 0` nothing is added and `claims_json` must contain
/// `exp`, or signing fails; `-1` (`CWIST_JWT_NO_EXPIRY`) signs a token that
/// never expires. Both strings must not contain an interior NUL.
pub fn sign(claims_json: &str, secret: &str, exp_seconds: i64) -> Result<String, Error> {
    let claims_json = nul_free(claims_json, "claims JSON")?;
    let secret = nul_free(secret, "JWT secret")?;
    // SAFETY: both strings outlive the call. c_long is 64 bits on every
    // platform CWIST supports (LP64 Linux and macOS), so exp_seconds passes
    // directly.
    let token = unsafe { sys::cwist_jwt_sign(claims_json.as_ptr(), secret.as_ptr(), exp_seconds) };
    take_token(token)
}

/// Claims decoded from a verified JWT token, destroyed on drop.
///
/// Values returned by [`Claims::get`] borrow this object. `get` returns
/// string claims only; the `get_*` methods and [`Claims::json`] read
/// claims of every type.
pub struct Claims {
    raw: NonNull<sys::cwist_jwt_claims>,
}

impl Claims {
    /// The value of one string claim, if present and valid UTF-8.
    pub fn get(&self, key: &str) -> Option<&str> {
        let key = CString::new(key).ok()?;
        // SAFETY: the returned pointer is valid until the claims are
        // destroyed, which cannot happen while &self is borrowed.
        unsafe { c_str(sys::cwist_jwt_claims_get(self.raw.as_ptr(), key.as_ptr())) }
    }
}

/// Read access to the whole payload of a claims object.
///
/// # Safety
/// `claims` is NULL or a live claims object.
pub(crate) unsafe fn payload(claims: *const sys::cwist_jwt_claims) -> *const sys::cJSON {
    // SAFETY: guaranteed by the caller; the tree is borrowed from claims.
    unsafe { sys::cwist_jwt_claims_json(claims) }
}

/// One member of a payload, NULL when absent.
///
/// # Safety
/// `claims` is NULL or a live claims object.
unsafe fn member(claims: *const sys::cwist_jwt_claims, key: &str) -> *const sys::cJSON {
    let Ok(key) = CString::new(key) else {
        return std::ptr::null();
    };
    // SAFETY: guaranteed by the caller; a NULL object gives NULL.
    unsafe { sys::cJSON_GetObjectItemCaseSensitive(payload(claims), key.as_ptr()) }
}

/// A claim printed as compact JSON.
///
/// # Safety
/// `claims` is NULL or a live claims object.
pub(crate) unsafe fn claim_json(claims: *const sys::cwist_jwt_claims, key: &str) -> Option<String> {
    // SAFETY: guaranteed by the caller.
    let item = unsafe { member(claims, key) };
    if item.is_null() {
        return None;
    }
    // SAFETY: item is a live node of the payload.
    unsafe { crate::support::print_json(item) }
}

/// A numeric claim.
///
/// # Safety
/// `claims` is NULL or a live claims object.
pub(crate) unsafe fn claim_f64(claims: *const sys::cwist_jwt_claims, key: &str) -> Option<f64> {
    // SAFETY: guaranteed by the caller; the cJSON readers accept NULL.
    unsafe {
        let item = member(claims, key);
        (sys::cJSON_IsNumber(item) != 0).then(|| sys::cJSON_GetNumberValue(item))
    }
}

/// A boolean claim.
///
/// # Safety
/// `claims` is NULL or a live claims object.
pub(crate) unsafe fn claim_bool(claims: *const sys::cwist_jwt_claims, key: &str) -> Option<bool> {
    // SAFETY: guaranteed by the caller; the cJSON readers accept NULL.
    unsafe {
        let item = member(claims, key);
        (sys::cJSON_IsBool(item) != 0).then(|| sys::cJSON_IsTrue(item) != 0)
    }
}

/// `f64` to `i64` for a whole number in range.
pub(crate) fn whole(value: f64) -> Option<i64> {
    // 2^63 is exactly representable; the range check excludes it.
    (value.fract() == 0.0
        && (-9_223_372_036_854_775_808.0..9_223_372_036_854_775_808.0).contains(&value))
    .then_some(value as i64)
}

impl Claims {
    /// The whole verified payload as compact JSON, with every claim
    /// whatever its type. `None` only when printing fails.
    pub fn json(&self) -> Option<String> {
        // SAFETY: the claims are live; the borrowed tree is only printed.
        unsafe { crate::support::print_json(payload(self.raw.as_ptr())) }
    }

    /// One claim of any type as compact JSON (`"\"text\""`, `42`,
    /// `["a","b"]`, `{"k":1}`). `None` when the claim is absent.
    pub fn get_json(&self, key: &str) -> Option<String> {
        // SAFETY: the claims are live.
        unsafe { claim_json(self.raw.as_ptr(), key) }
    }

    /// A numeric claim such as `exp` or `iat`. `None` when the claim is
    /// absent or not a number.
    pub fn get_f64(&self, key: &str) -> Option<f64> {
        // SAFETY: the claims are live.
        unsafe { claim_f64(self.raw.as_ptr(), key) }
    }

    /// A numeric claim that holds a whole number, such as `exp`. `None`
    /// when the claim is absent, not a number, or has a fraction.
    pub fn get_i64(&self, key: &str) -> Option<i64> {
        self.get_f64(key).and_then(whole)
    }

    /// A boolean claim. `None` when the claim is absent or not a boolean.
    pub fn get_bool(&self, key: &str) -> Option<bool> {
        // SAFETY: the claims are live.
        unsafe { claim_bool(self.raw.as_ptr(), key) }
    }

    /// Validates standard registered claims (`iss`, `aud`, `sub`).
    ///
    /// Any parameter passed as `None` skips validation for that claim.
    /// The `aud` claim may be either a JSON string or an array of JSON
    /// strings. Returns `Err(Error::InteriorNul)` if any expected string
    /// contains a NUL byte.
    pub fn check(
        &self,
        expected_iss: Option<&str>,
        expected_aud: Option<&str>,
        expected_sub: Option<&str>,
    ) -> Result<bool, Error> {
        let iss = crate::support::opt_cstr(expected_iss, "expected iss")?;
        let aud = crate::support::opt_cstr(expected_aud, "expected aud")?;
        let sub = crate::support::opt_cstr(expected_sub, "expected sub")?;
        // SAFETY: the claims are live and all strings outlive the call.
        Ok(unsafe {
            sys::cwist_jwt_claims_check(
                self.raw.as_ptr(),
                crate::support::opt_ptr(&iss),
                crate::support::opt_ptr(&aud),
                crate::support::opt_ptr(&sub),
            )
        })
    }
}

impl Drop for Claims {
    fn drop(&mut self) {
        // SAFETY: the claims are live and owned by this struct.
        unsafe { sys::cwist_jwt_claims_destroy(self.raw.as_ptr()) };
    }
}

/// Verifies a JWT token's structure, HMAC-SHA256 signature and `exp` claim,
/// returning its decoded claims. Returns [`Error::InvalidToken`] when the
/// token is malformed, signed with a different secret or algorithm, or
/// expired.
pub fn verify(token: &str, secret: &str) -> Result<Claims, Error> {
    verify_with(sys::cwist_jwt_verify, token, secret)
}

type SignAsymFn =
    unsafe extern "C" fn(*const c_char, *const c_char, *const c_char, c_long) -> *mut c_char;

fn sign_asym(
    sign_fn: SignAsymFn,
    claims_json: &str,
    pem_private_key: &str,
    kid: Option<&str>,
    exp_seconds: i64,
) -> Result<String, Error> {
    let claims_json = nul_free(claims_json, "claims JSON")?;
    let key = nul_free(pem_private_key, "PEM private key")?;
    let kid = kid.map(|k| nul_free(k, "key id")).transpose()?;
    let kid_ptr = kid.as_ref().map(|k| k.as_ptr()).unwrap_or(ptr::null());
    // SAFETY: all strings outlive the call; exp_seconds fits c_long on LP64.
    let token = unsafe { sign_fn(claims_json.as_ptr(), key.as_ptr(), kid_ptr, exp_seconds) };
    take_token(token)
}

/// Signs a JWT token with ES256 (ECDSA over P-256 with SHA-256), returning
/// the compact `header.payload.signature` form.
///
/// `pem_private_key` is a PEM-encoded EC private key on P-256. `kid`, when
/// given, is written into the JWT header. See [`sign`] for the `exp_seconds`
/// contract.
pub fn sign_es256(
    claims_json: &str,
    pem_private_key: &str,
    kid: Option<&str>,
    exp_seconds: i64,
) -> Result<String, Error> {
    sign_asym(
        sys::cwist_jwt_sign_es256,
        claims_json,
        pem_private_key,
        kid,
        exp_seconds,
    )
}

/// Verifies an ES256-signed JWT token against a PEM-encoded EC P-256 public
/// (or private) key. The token header must declare exactly `alg: ES256`, so
/// a token signed with any other algorithm, HS256 included, is rejected
/// with [`Error::InvalidToken`].
pub fn verify_es256(token: &str, pem_key: &str) -> Result<Claims, Error> {
    verify_with(sys::cwist_jwt_verify_es256, token, pem_key)
}

/// Signs a JWT token with EdDSA (Ed25519). See [`sign_es256`] for the
/// parameter contract.
pub fn sign_ed25519(
    claims_json: &str,
    pem_private_key: &str,
    kid: Option<&str>,
    exp_seconds: i64,
) -> Result<String, Error> {
    sign_asym(
        sys::cwist_jwt_sign_ed25519,
        claims_json,
        pem_private_key,
        kid,
        exp_seconds,
    )
}

/// Verifies an Ed25519-signed JWT token against a PEM-encoded Ed25519 public
/// (or private) key. The token header must declare exactly `alg: EdDSA`.
pub fn verify_ed25519(token: &str, pem_key: &str) -> Result<Claims, Error> {
    verify_with(sys::cwist_jwt_verify_ed25519, token, pem_key)
}

/// Signs a JWT token with RS256 (RSASSA-PKCS1-v1_5 using SHA-256), returning
/// the compact `header.payload.signature` form.
///
/// `pem_private_key` is a PEM-encoded RSA private key (PKCS#1 or PKCS#8).
/// See [`sign`] for the `exp_seconds` contract.
pub fn sign_rs256(
    claims_json: &str,
    pem_private_key: &str,
    exp_seconds: i64,
) -> Result<String, Error> {
    let claims_json = nul_free(claims_json, "claims JSON")?;
    let key = nul_free(pem_private_key, "PEM private key")?;
    // SAFETY: both strings outlive the call; exp_seconds fits c_long on LP64.
    let token = unsafe {
        sys::cwist_jwt_sign_rs256(claims_json.as_ptr(), key.as_ptr(), exp_seconds as c_long)
    };
    take_token(token)
}

/// Verifies an RS256-signed JWT token against a PEM-encoded RSA public
/// (or private) key. The token header must declare exactly `alg: RS256`.
pub fn verify_rs256(token: &str, pem_key: &str) -> Result<Claims, Error> {
    verify_with(sys::cwist_jwt_verify_rs256, token, pem_key)
}

/// As [`verify_es256`], accepting a nonnegative clock-skew leeway of
/// `leeway_seconds` for the `exp` and `nbf` claims.
pub fn verify_es256_with_leeway(
    token: &str,
    pem_key: &str,
    leeway_seconds: i64,
) -> Result<Claims, Error> {
    let token = nul_free(token, "JWT token")?;
    let key = nul_free(pem_key, "JWT key")?;
    // SAFETY: both strings outlive the call; NULL means verification failed.
    let raw = unsafe {
        sys::cwist_jwt_verify_es256_with_leeway(
            token.as_ptr(),
            key.as_ptr(),
            leeway_seconds as c_long,
        )
    };
    NonNull::new(raw)
        .map(|raw| Claims { raw })
        .ok_or(Error::InvalidToken)
}

/// As [`verify_ed25519`], accepting a nonnegative clock-skew leeway of
/// `leeway_seconds` for the `exp` and `nbf` claims.
pub fn verify_ed25519_with_leeway(
    token: &str,
    pem_key: &str,
    leeway_seconds: i64,
) -> Result<Claims, Error> {
    let token = nul_free(token, "JWT token")?;
    let key = nul_free(pem_key, "JWT key")?;
    // SAFETY: both strings outlive the call; NULL means verification failed.
    let raw = unsafe {
        sys::cwist_jwt_verify_ed25519_with_leeway(
            token.as_ptr(),
            key.as_ptr(),
            leeway_seconds as c_long,
        )
    };
    NonNull::new(raw)
        .map(|raw| Claims { raw })
        .ok_or(Error::InvalidToken)
}

/// As [`verify`], accepting a clock difference of `leeway_seconds` for
/// the `exp` and `nbf` claims. A negative leeway fails.
pub fn verify_with_leeway(token: &str, secret: &str, leeway_seconds: i64) -> Result<Claims, Error> {
    let token = nul_free(token, "JWT token")?;
    let secret = nul_free(secret, "JWT secret")?;
    // SAFETY: both strings outlive the call; NULL means verification
    // failed. c_long is 64 bits on the supported platforms.
    let raw = unsafe {
        sys::cwist_jwt_verify_with_leeway(token.as_ptr(), secret.as_ptr(), leeway_seconds)
    };
    NonNull::new(raw)
        .map(|raw| Claims { raw })
        .ok_or(Error::InvalidToken)
}

/// Copies and frees a chunk array CWIST allocated.
///
/// # Safety
/// `chunks` is NULL or an array of `count` chunks the caller owns.
unsafe fn take_chunks(chunks: *mut sys::cwist_jwt_chunk_t, count: usize) -> Option<Vec<Vec<u8>>> {
    if chunks.is_null() {
        return None;
    }
    // SAFETY: guaranteed by the caller; each chunk holds `len` bytes; the
    // array is freed once, after the copy.
    unsafe {
        let out = (0..count)
            .map(|i| {
                let chunk = &*chunks.add(i);
                crate::support::bytes(chunk.data.cast(), chunk.len).to_vec()
            })
            .collect();
        sys::cwist_jwt_chunks_free(chunks, count);
        Some(out)
    }
}

/// The C view of chunks held in Rust slices. The C calls take the array
/// as `const` and only read the bytes.
fn chunk_views(chunks: &[&[u8]]) -> Vec<sys::cwist_jwt_chunk_t> {
    chunks
        .iter()
        .map(|c| sys::cwist_jwt_chunk_t {
            data: c.as_ptr().cast_mut(),
            len: c.len(),
        })
        .collect()
}

/// Splits a token into sequenced chunks of at most `chunk_payload_size`
/// token bytes each (plus an 8-byte header), for transports with a small
/// frame or datagram size. The chunks can travel in any order.
pub fn split_chunks(token: &str, chunk_payload_size: u16) -> Result<Vec<Vec<u8>>, Error> {
    let token = nul_free(token, "JWT token")?;
    let mut count = 0usize;
    // SAFETY: the token outlives the call; the result is an array of
    // `count` chunks this call owns.
    unsafe {
        let chunks = sys::cwist_jwt_split_chunks(token.as_ptr(), chunk_payload_size, &mut count);
        take_chunks(chunks, count).ok_or(Error::Call("cwist_jwt_split_chunks"))
    }
}

/// Signs a token as [`sign`] does and splits it as [`split_chunks`] does.
pub fn sign_chunks(
    claims_json: &str,
    secret: &str,
    exp_seconds: i64,
    chunk_payload_size: u16,
) -> Result<Vec<Vec<u8>>, Error> {
    let claims_json = nul_free(claims_json, "claims JSON")?;
    let secret = nul_free(secret, "JWT secret")?;
    let mut count = 0usize;
    // SAFETY: both strings outlive the call; the result is an array of
    // `count` chunks this call owns.
    unsafe {
        let chunks = sys::cwist_jwt_sign_chunks(
            claims_json.as_ptr(),
            secret.as_ptr(),
            exp_seconds,
            chunk_payload_size,
            &mut count,
        );
        take_chunks(chunks, count).ok_or(Error::JwtSign)
    }
}

/// Reassembles a token from all of its chunks, in any order; duplicates
/// are ignored. Fails when a chunk is missing or malformed.
pub fn join_chunks(chunks: &[&[u8]]) -> Result<String, Error> {
    let views = chunk_views(chunks);
    // SAFETY: the array holds views.len() chunks whose bytes are live and
    // only read; the result is a cwist_alloc string this call owns.
    let token = unsafe { sys::cwist_jwt_join_chunks(views.as_ptr(), views.len()) };
    let token =
        CBuf::new(token.cast(), sys::cwist_free).ok_or(Error::Call("cwist_jwt_join_chunks"))?;
    // SAFETY: the buffer is a C string until the guard drops.
    Ok(unsafe { c_str(token.as_ptr().cast()) }
        .ok_or(Error::Utf8)?
        .to_owned())
}

/// Reassembles a token from its chunks and verifies it as [`verify`]
/// does.
pub fn verify_chunks(chunks: &[&[u8]], secret: &str) -> Result<Claims, Error> {
    let secret = nul_free(secret, "JWT secret")?;
    let views = chunk_views(chunks);
    // SAFETY: as in join_chunks; NULL means reassembly or verification
    // failed.
    let raw = unsafe { sys::cwist_jwt_verify_chunks(views.as_ptr(), views.len(), secret.as_ptr()) };
    NonNull::new(raw)
        .map(|raw| Claims { raw })
        .ok_or(Error::InvalidToken)
}
