{
  "targets": [
    {
      "target_name": "cwist",
      "sources": ["src/addon.c", "src/app_realtime.c", "src/client.c", "src/cookie.c",
                  "src/core_extra.c", "src/db.c", "src/health.c", "src/http3.c", "src/jwt.c",
                  "src/messaging.c", "src/platform.c", "src/realtime.c", "src/schema.c",
                  "src/security.c", "src/server_extra.c", "src/template.c"],
      "defines": ["NAPI_VERSION=8"],
      "libraries": ["<!@(sh tools/cwist-flags.sh libs)"],
      "conditions": [
        ["OS=='linux'", {
          "cflags_c": ["-std=c17", "-Wall", "-Wextra", "<!@(sh tools/cwist-flags.sh cflags)"],
          # Node exports the symbols of its built-in OpenSSL. Bind the addon to
          # the BoringSSL linked into it, and do not export that one.
          "ldflags": ["-Wl,-Bsymbolic", "-Wl,--exclude-libs,ALL"]
        }],
        ["OS=='mac'", {
          "xcode_settings": {
            "OTHER_CFLAGS": ["-std=c17", "-Wall", "-Wextra", "<!@(sh tools/cwist-flags.sh cflags)"],
            "MACOSX_DEPLOYMENT_TARGET": "<!(sw_vers -productVersion | cut -d. -f1).0"
          }
        }]
      ]
    }
  ]
}
