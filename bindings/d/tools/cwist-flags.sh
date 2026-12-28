#!/bin/sh
# Writes the compiler and linker response files dub.json reads, from
# `pkg-config --static cwist`. Run by dub (preGenerateCommands); set
# PKG_CONFIG_PATH when CWIST is installed outside the default search path.
set -eu
out="${1:?usage: cwist-flags.sh <output-dir>}"
mkdir -p "$out"
if ! pkg-config --exists 'cwist >= 4.7' 'cwist < 5'; then
    echo "cwist-flags.sh: CWIST 4.7+ not found by pkg-config (set PKG_CONFIG_PATH)" >&2
    exit 1
fi
# The wrapper calls Wave 2 functions added in CWIST 4.7.0 unconditionally,
# so verify the installed headers declare them.
incdir="$(pkg-config --variable=includedir cwist)"
if [ -n "$incdir" ] && [ -f "$incdir/cwist/net/http/http_client.h" ] &&
    ! grep -q 'cwist_http_client_set_connect_timeout_ms' "$incdir/cwist/net/http/http_client.h"; then
    echo "cwist-flags.sh: the D binding needs CWIST 4.7.0 or newer (cwist_http_client_set_connect_timeout_ms is not declared in $incdir)" >&2
    exit 1
fi
# ImportC runs the C preprocessor: hand it the CWIST include paths and
# defines. _GNU_SOURCE matches how libcwist itself is compiled.
cflags="$(pkg-config --cflags cwist)"
(
    set -f
    for f in $cflags -D_GNU_SOURCE; do
        printf '%s\n' "-P$f"
    done
) > "$out/cwist-dflags.rsp"
# Static link line. dub hands the file to the linker itself (ldc passes
# -L@file through), so it holds raw linker arguments.
# cwist.pc names curl and nghttp2 as plain -l flags. Their own pkg-config
# files supply the directory when it is not a default one (Homebrew on
# macOS), as the CWIST Makefile and the Rust and Zig bindings do. Optional:
# without a .pc file the library must be on a default path.
deps_l=""
for dep in libzstd libbrotlienc libbrotlicommon libbrotlidec libcurl libnghttp2; do
    if pkg-config --exists "$dep"; then
        dep_l="$(pkg-config --libs-only-L "$dep")"
        deps_l="$deps_l $dep_l"
    fi
done
libs_L="$(pkg-config --static --libs-only-L cwist)"
libs_other="$(pkg-config --static --libs-only-l --libs-only-other cwist)"
(
    set -f
    for f in $libs_L $deps_l $libs_other; do
        case "$f" in
            -pthread) printf '%s\n' -lpthread ;;
            *) printf '%s\n' "$f" ;;
        esac
    done
) > "$out/cwist-lflags.rsp"
