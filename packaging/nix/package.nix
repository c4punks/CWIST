# Nix derivation for CWIST. flake.nix calls it with the source tree and the
# vendored libraries at their submodule pins.
{
  lib,
  stdenv,
  cmake,
  perl,
  pkg-config,
  python3,
  brotli,
  curl,
  nghttp2,
  zlib,
  zstd,
  version,
  src,
  # Sources for lib/<name>, for a src without its submodules. Copied in name
  # order, so lsquic comes before lsquic/src/lshpack.
  vendored ? { },
}:

stdenv.mkDerivation (finalAttrs: {
  pname = "cwist";
  inherit version src;

  postUnpack = lib.concatStrings (
    lib.mapAttrsToList (name: tree: ''
      mkdir -p "$sourceRoot/lib/${name}"
      cp -r --no-preserve=mode,ownership ${tree}/. "$sourceRoot/lib/${name}/"
    '') vendored
  );

  nativeBuildInputs = [
    cmake
    perl # lsquic generates sources with it
    pkg-config
  ];

  # The Makefile drives cmake for the vendored libraries.
  dontUseCmakeConfigure = true;

  # The cwist CLI is a Python script.
  buildInputs = [ python3 ];

  # cwist.pc names these libraries, so programs that link CWIST need them.
  propagatedBuildInputs = [
    brotli
    curl
    nghttp2
    zlib
    zstd
  ];

  enableParallelBuilding = true;

  makeFlags = [
    "PREFIX=${placeholder "out"}"
    "VERSION=${finalAttrs.version}"
    "CWIST_SQLITE_FTS5=1"
  ];

  passthru.tests.smoke = stdenv.mkDerivation {
    name = "cwist-test-smoke";
    nativeBuildInputs = [ pkg-config ];
    buildInputs = [ finalAttrs.finalPackage ];
    buildCommand = ''
      cat > test.c << 'EOF'
      #include <cwist/app.h>
      static void hello(cwist_http_request *req, cwist_http_response *res) {
          (void)req;
          cwist_sstring_assign(res->body, "ok");
      }
      int main(void) {
          cwist_app *app = cwist_app_create();
          cwist_app_get(app, "/", hello);
          cwist_app_destroy(app);
          return 0;
      }
      EOF
      $CC -o test test.c $(pkg-config --cflags --libs cwist)
      ./test
      ${lib.getExe finalAttrs.finalPackage} --help > /dev/null
      touch $out
    '';
  };

  meta = {
    description = "C17 web framework and application server (HTTP/1.1, HTTP/2, HTTP/3, WebSocket, PQC TLS)";
    homepage = "https://github.com/c4punks/CWIST";
    license = with lib.licenses; [
      mit
      asl20
      bsd2
      bsd3
      publicDomain
    ];
    platforms = lib.platforms.linux ++ lib.platforms.darwin;
    mainProgram = "cwist";
  };
})
