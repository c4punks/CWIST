//! Finds an installed libcwist through pkg-config (`cwist.pc`), links it
//! statically, and generates the raw bindings with bindgen from the same
//! headers and include paths.

use std::env;
use std::path::PathBuf;

/// Every public `cwist_*` function, type and variable the headers in
/// `wrapper.h` declare is bound, except the symbols listed in
/// `blocklist.txt` (one per line, `#` starts a comment). The blocklist is
/// also read by `scripts/ci/check_rust_binding_coverage.py`, which fails CI
/// when a function of the public API baseline is neither bound here nor
/// listed there.
const BLOCKLIST: &str = include_str!("blocklist.txt");

/// Non-`cwist_` symbols the bindings expose on purpose.
///
/// * cJSON: `cwist_db_query` and other JSON-returning calls hand out cJSON
///   trees. CWIST installs cJSON allocation hooks (constructor in
///   core/mem/alloc.c), so printed buffers go to the hook-aware `cJSON_free`.
/// * SQLite: `cwist_db` exposes its `sqlite3 *conn` (core/db/sql.h) and
///   CWIST links the bundled SQLite amalgamation. Prepared statements with
///   bound parameters go through these calls; CWIST has no parameter API of
///   its own for SQLite. `cwist_nuke_serialize`/`cwist_nuke_deserialize`
///   exchange `sqlite3_malloc` buffers, hence `sqlite3_malloc64` and
///   `sqlite3_free`.
/// * `siphash24` (core/siphash/siphash.h) and `make_error`
///   (sys/err/cwist_err.h) are public helpers without the prefix.
/// * `free`: `cwist_metrics_render_prometheus` returns a `malloc` buffer
///   that its header says to release with the C library's `free`.
const EXTRA_FUNCTIONS: &[&str] = &[
    "cJSON_.*",
    "sqlite3_(prepare_v2|finalize|reset|clear_bindings|step|errmsg|errcode|changes|last_insert_rowid)",
    "sqlite3_(malloc64|free)",
    "sqlite3_bind_(int64|double|text|blob|null|parameter_count|parameter_index)",
    "sqlite3_column_(count|name|type|int64|double|text|blob|bytes)",
    "siphash24",
    "make_error",
    "free",
];

/// Handle types used only through pointers. Keeping them opaque keeps their
/// (large, internal) layouts out of the binding, so changes to them cannot
/// break it.
const OPAQUE: &[&str] = &[
    "cwist_app",
    "cwist_query_map",
    "cJSON",
    "sqlite3",
    "sqlite3_stmt",
    "cwist_async",
    "cwist_compress_backend",
    "cwist_scheduler_t",
    "cwist_arena_t",
    "cwist_orm",
    "cwist_orm_t",
];

/// Lowest supported libcwist, and the first major version that is not.
const MIN_VERSION: &str = "4.7";
const MAX_VERSION_EXCLUSIVE: &str = "5";

/// A Wave 2 function CWIST 4.7.0 added. Checking the generated bindings
/// ensures the installed headers declare the v4.7.0 APIs the safe wrapper
/// calls unconditionally. The check is skipped for the pre-generated copy.
const NEEDS_4_7_0: &str = "cwist_http_client_set_connect_timeout_ms";

/// Committed copy of the generated bindings, used where no libcwist is
/// installed: docs.rs builds (`DOCS_RS`) and `CWIST_SYS_PREGENERATED=1`.
/// Regenerate with `CWIST_SYS_WRITE_PREGENERATED=1 cargo build -p cwist-sys`.
const PREGENERATED: &str = "src/bindings_pregenerated.rs";

fn blocklist() -> impl Iterator<Item = &'static str> {
    BLOCKLIST
        .lines()
        .map(|line| line.split('#').next().unwrap_or("").trim())
        .filter(|name| !name.is_empty())
}

/// System libraries `cwist.pc` names as plain `-l` flags. Their own pkg-config
/// files supply the directory when it is not a default one (Homebrew), the
/// same way the CWIST Makefile finds them.
const SYSTEM_DEPS: &[&str] = &[
    "libzstd",
    "libbrotlienc",
    "libbrotlicommon",
    "libbrotlidec",
    "libcurl",
    "libnghttp2",
];

/// Emits the link search paths and libraries from `cwist.pc`. `libcwist.a` is
/// linked statically when present in `libdir`, and bundled third-party
/// archives are linked statically only when present in `depsdir`; everything
/// else is linked dynamically as a system library.
///
/// Checking `libdir` only for `cwist` prevents forcing static links of system
/// libraries such as `libm.a`, `libpthread.a`, or `libz.a` when `PREFIX=/usr`
/// (`libdir=/usr/lib`).
///
/// CWIST's own directories are searched first: they hold the bundled
/// BoringSSL `libssl.a`/`libcrypto.a`, and another OpenSSL installed next to
/// the system libraries (Homebrew's, for one) must not be picked instead.
///
/// `cwist.pc` names the C++ runtime `-lstdc++`, which Clang's driver maps to
/// libc++ on Apple platforms. rustc links with `-nodefaultlibs`, so the name
/// reaches the linker unchanged there; use `c++` directly instead.
fn emit_link_flags(cwist: &pkg_config::Library) {
    let apple = env::var("CARGO_CFG_TARGET_VENDOR").as_deref() == Ok("apple");
    let mut search: Vec<PathBuf> = cwist.link_paths.clone();
    for dep in SYSTEM_DEPS {
        // Optional: without a .pc file the library must be on a default path.
        if let Ok(lib) = pkg_config::Config::new().cargo_metadata(false).probe(dep) {
            for dir in lib.link_paths {
                if !search.contains(&dir) {
                    search.push(dir);
                }
            }
        }
    }
    for dir in &search {
        println!("cargo:rustc-link-search=native={}", dir.display());
    }
    let libdir: Vec<PathBuf> = pkg_config::get_variable("cwist", "libdir")
        .ok()
        .filter(|dir| !dir.is_empty())
        .map(PathBuf::from)
        .map(|dir| vec![dir])
        .unwrap_or_else(|| cwist.link_paths.clone());
    let depsdir: Vec<PathBuf> = pkg_config::get_variable("cwist", "depsdir")
        .ok()
        .filter(|dir| !dir.is_empty())
        .map(PathBuf::from)
        .into_iter()
        .collect();
    for lib in &cwist.libs {
        let lib = if apple && lib == "stdc++" {
            "c++"
        } else {
            lib.as_str()
        };
        let archive = format!("lib{lib}.a");
        let dirs = if lib == "cwist" { &libdir } else { &depsdir };
        let kind = if dirs.iter().any(|dir| dir.join(&archive).is_file()) {
            "static"
        } else {
            "dylib"
        };
        println!("cargo:rustc-link-lib={kind}={lib}");
    }
}

fn builder(cwist: Option<&pkg_config::Library>, layout_tests: bool) -> bindgen::Builder {
    let mut builder = bindgen::Builder::default()
        .header("wrapper.h")
        // C enums become integer constants, never Rust enums: a value the
        // C side adds later must not be undefined behaviour in Rust.
        .default_enum_style(bindgen::EnumVariation::Consts)
        .prepend_enum_name(false)
        .layout_tests(layout_tests)
        // Some system stdatomic.h headers define _Atomic as a type-qualifier
        // macro that does not accept parenthesised types. Treat _Atomic(T) as
        // _Atomic T so CWIST atomic pointer fields parse on every host.
        .clang_arg("-D_Atomic=_Atomic")
        .allowlist_function("cwist_.*")
        .allowlist_type("cwist_.*")
        .allowlist_var(
            "(CWIST|cwist)_.*|g_cwist_.*|SQLITE_(OK|ROW|DONE|INTEGER|FLOAT|TEXT|BLOB|NULL)",
        );
    for f in EXTRA_FUNCTIONS {
        builder = builder.allowlist_function(f);
    }
    for name in blocklist() {
        builder = builder
            .blocklist_function(name)
            .blocklist_type(name)
            .blocklist_var(name);
    }
    for t in OPAQUE {
        // opaque_type() only changes how a type is emitted; it must also be
        // allowlisted, or fields that point to it have nothing to refer to.
        builder = builder.allowlist_type(t).opaque_type(t);
    }
    if let Some(cwist) = cwist {
        for dir in &cwist.include_paths {
            builder = builder.clang_arg(format!("-I{}", dir.display()));
        }
        for (name, value) in &cwist.defines {
            builder = builder.clang_arg(match value {
                Some(v) => format!("-D{name}={v}"),
                None => format!("-D{name}"),
            });
        }
    }
    builder
}

fn main() {
    println!("cargo:rerun-if-changed=wrapper.h");
    println!("cargo:rerun-if-changed=blocklist.txt");
    println!("cargo:rerun-if-changed={PREGENERATED}");
    println!("cargo:rerun-if-env-changed=PKG_CONFIG_PATH");
    println!("cargo:rerun-if-env-changed=DOCS_RS");
    println!("cargo:rerun-if-env-changed=CWIST_SYS_PREGENERATED");
    println!("cargo:rerun-if-env-changed=CWIST_SYS_WRITE_PREGENERATED");

    let out = PathBuf::from(env::var("OUT_DIR").expect("OUT_DIR is set by cargo"));

    // docs.rs has no libcwist: document the committed bindings, link nothing.
    if env::var_os("DOCS_RS").is_some() || env::var_os("CWIST_SYS_PREGENERATED").is_some() {
        std::fs::copy(PREGENERATED, out.join("bindings.rs"))
            .expect("cwist-sys: could not copy the pre-generated bindings");
        return;
    }

    let cwist = pkg_config::Config::new()
        .range_version(MIN_VERSION..MAX_VERSION_EXCLUSIVE)
        .statik(true)
        // Link lines are emitted below, so the C++ runtime can be adjusted.
        .cargo_metadata(false)
        .probe("cwist")
        .unwrap_or_else(|err| {
            panic!(
                "cwist-sys: libcwist >= {MIN_VERSION}, < {MAX_VERSION_EXCLUSIVE} was not found \
                 through pkg-config ({err}).\n\
                 Build and install CWIST first, for example:\n    \
                 make && make install PREFIX=$HOME/.local\n\
                 then set PKG_CONFIG_PATH=$HOME/.local/lib/pkgconfig"
            )
        });

    emit_link_flags(&cwist);

    let bindings = builder(Some(&cwist), true)
        .parse_callbacks(Box::new(bindgen::CargoCallbacks::new()))
        .generate()
        .expect("cwist-sys: bindgen could not generate bindings from wrapper.h");
    // Without rustfmt the generated text keeps a space before the '('.
    let text = bindings.to_string();
    if !text.contains(&format!("fn {NEEDS_4_7_0}("))
        && !text.contains(&format!("fn {NEEDS_4_7_0} ("))
    {
        panic!(
            "cwist-sys: needs CWIST 4.7.0 or newer: the installed headers ({}) do not declare \
             {NEEDS_4_7_0}().\n\
             Build and install a current CWIST, then point PKG_CONFIG_PATH at it.",
            cwist.version
        );
    }
    bindings
        .write_to_file(out.join("bindings.rs"))
        .expect("cwist-sys: could not write bindings.rs");

    if env::var_os("CWIST_SYS_WRITE_PREGENERATED").is_some() {
        // Layout tests are left out: they hold for one target only, and the
        // pre-generated copy is used where no C compiler checked them.
        let manifest = PathBuf::from(env::var("CARGO_MANIFEST_DIR").expect("set by cargo"));
        builder(Some(&cwist), false)
            .generate()
            .expect("cwist-sys: bindgen could not generate bindings from wrapper.h")
            .write_to_file(manifest.join(PREGENERATED))
            .expect("cwist-sys: could not write the pre-generated bindings");
    }
}
