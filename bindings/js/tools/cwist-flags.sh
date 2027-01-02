#!/bin/sh
# Prints the compiler flags (cflags) or the linker flags (libs) binding.gyp
# needs, from `pkg-config --static cwist`. Set PKG_CONFIG_PATH when CWIST is
# installed outside the default search path.
set -eu
mode="${1:?usage: cwist-flags.sh cflags|libs}"
if ! pkg-config --exists 'cwist >= 4.7' 'cwist < 5'; then
    echo "cwist-flags.sh: CWIST 4.7+ not found by pkg-config (set PKG_CONFIG_PATH)" >&2
    exit 1
fi
case "$mode" in
    cflags)
        # _GNU_SOURCE matches how libcwist itself is compiled.
        echo "$(pkg-config --cflags cwist) -D_GNU_SOURCE"
        ;;
    libs)
        # cwist.pc names curl and nghttp2 as plain -l flags; their own
        # pkg-config files supply the directory when it is not a default one
        # (Homebrew on macOS). Optional: without them the library must be on
        # a default path. They come after the directories of CWIST: one that
        # also holds an OpenSSL must not replace the bundled BoringSSL.
        dirs=""
        for dep in libcurl libnghttp2; do
            if pkg-config --exists "$dep"; then
                dirs="$dirs $(pkg-config --libs-only-L "$dep")"
            fi
        done
        echo "$(pkg-config --static --libs cwist) $dirs"
        ;;
    *)
        echo "cwist-flags.sh: unknown mode $mode" >&2
        exit 2
        ;;
esac
