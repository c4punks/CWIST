#!/bin/sh
# Writes the compiler and linker response files dub.json reads, from
# `pkg-config --static cwist`. Run by dub (preGenerateCommands); set
# PKG_CONFIG_PATH when CWIST is installed outside the default search path.
set -eu
out="${1:?usage: cwist-flags.sh <output-dir>}"
mkdir -p "$out"
if ! pkg-config --exists 'cwist >= 4.3.8' 'cwist < 5'; then
    echo "cwist-flags.sh: CWIST 4.x not found by pkg-config (set PKG_CONFIG_PATH)" >&2
    exit 1
fi
# ImportC runs the C preprocessor: hand it the CWIST include paths and
# defines. _GNU_SOURCE matches how libcwist itself is compiled.
{
    for f in $(pkg-config --cflags cwist) -D_GNU_SOURCE; do
        printf '%s\n' "-P$f"
    done
} > "$out/cwist-dflags.rsp"
# Static link line. dub hands the file to the linker itself (ldc passes
# -L@file through), so it holds raw linker arguments.
{
    for f in $(pkg-config --static --libs cwist); do
        case "$f" in
            -pthread) printf '%s\n' -lpthread ;;
            *) printf '%s\n' "$f" ;;
        esac
    done
} > "$out/cwist-lflags.rsp"
