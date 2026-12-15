# cwist-sys

Raw FFI bindings to [CWIST](https://github.com/c4punks/CWIST), a C17 web
framework and application server.

This crate uses `bindgen` to generate Rust bindings from the installed CWIST
headers and links `libcwist.a` through `pkg-config`. You must build and install
CWIST 4.4.12 or newer (from dev until a release carries the `_ex` API) separately before building this crate.

`bindgen` needs `libclang` at build time. On Debian or Ubuntu, install
`libclang-dev`. On macOS, use the Clang libraries provided by Xcode.

```sh
# Install CWIST first, for example:
make && make install PREFIX=$HOME/.local
export PKG_CONFIG_PATH=$HOME/.local/lib/pkgconfig

cargo add cwist-sys
```

See the top-level `bindings/rust/` workspace and the `cwist` crate for the safe
Rust wrapper.
