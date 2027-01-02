# Cross-compilation: make CROSS_COMPILE=aarch64-linux-gnu- takes CC, CXX, AR
# and RANLIB from the triplet prefix unless they are set on the command line or
# in the environment, and hands the same toolchain to every vendored CMake
# build through CROSS_CMAKE_FLAGS.  `?=` cannot do this: make predefines CC and
# AR, so a conditional assignment never fires for them.
ifneq ($(CROSS_COMPILE),)
ifneq ($(filter default undefined,$(origin CC)),)
CC := $(CROSS_COMPILE)gcc
endif
ifneq ($(filter default undefined,$(origin CXX)),)
CXX := $(CROSS_COMPILE)g++
endif
ifneq ($(filter default undefined,$(origin AR)),)
AR := $(CROSS_COMPILE)ar
endif
RANLIB ?= $(CROSS_COMPILE)ranlib
PKG_CONFIG ?= $(CROSS_COMPILE)pkg-config
CROSS_CMAKE_FLAGS = -DCMAKE_SYSTEM_NAME=Linux \
                    -DCMAKE_SYSTEM_PROCESSOR=$(firstword $(subst -, ,$(CROSS_COMPILE))) \
                    -DCMAKE_AR=$(shell command -v $(AR)) \
                    -DCMAKE_RANLIB=$(shell command -v $(RANLIB))
endif
# Position-independent like the CWIST objects (-fPIC in COMMON_WARNINGS), so
# that libcwist.a and its archives can be linked into a shared library, such
# as a Node.js or Python extension.
VENDOR_CMAKE_FLAGS = -DCMAKE_POSITION_INDEPENDENT_CODE=ON $(CROSS_CMAKE_FLAGS)
CC ?= gcc
CXX ?= g++
RANLIB ?= ranlib
PKG_CONFIG ?= pkg-config
FUZZ_CC ?= clang

CURL_CFLAGS := $(shell $(PKG_CONFIG) --cflags libcurl 2>/dev/null)
NGHTTP2_CFLAGS := $(shell $(PKG_CONFIG) --cflags libnghttp2 2>/dev/null)
BROTLI_CFLAGS := $(shell $(PKG_CONFIG) --cflags libbrotlienc libbrotlicommon libbrotlidec 2>/dev/null)
LIBPQ_CFLAGS := $(shell $(PKG_CONFIG) --cflags libpq 2>/dev/null)
LIBPQ_LIBS := $(shell $(PKG_CONFIG) --libs libpq 2>/dev/null)
MYSQL_CFLAGS := $(shell $(PKG_CONFIG) --cflags mysqlclient 2>/dev/null || $(PKG_CONFIG) --cflags mariadb 2>/dev/null)
MYSQL_LIBS := $(shell $(PKG_CONFIG) --libs mysqlclient 2>/dev/null || $(PKG_CONFIG) --libs mariadb 2>/dev/null)

INCLUDE_PATHS = -I./include -I./lib -I./lib/libttak/include -I./lib/cjson -I./lib/sqlite3 -I./lib/uriparser/include -I./lib/cnats/src $(TLS_INCLUDE_PATHS) -I./$(LSQUIC_SRC_DIR)/include -I./lib/multipart-parser-c $(CURL_CFLAGS) $(NGHTTP2_CFLAGS) $(BROTLI_CFLAGS) $(ZSTD_CFLAGS) $(LIBPQ_CFLAGS) $(MYSQL_CFLAGS)
COMMON_DEFINES = -D_GNU_SOURCE -D_XOPEN_SOURCE=700 -D_REENTRANT -DSQLITE_ENABLE_DESERIALIZE
COMMON_WARNINGS = -std=c17 -Wall -pthread -fPIC
COMMON_CFLAGS = $(INCLUDE_PATHS) $(COMMON_WARNINGS) $(COMMON_DEFINES)

UNAME_S := $(shell uname -s)

# GNU ld and lld redirect symbol references through --wrap; Apple ld has no
# equivalent. On Darwin the failure-injection wrappers are compiled out and
# the affected test cases skip themselves.
ifeq ($(UNAME_S),Darwin)
wrap_flag =
TEST_WRAP_CFLAGS =
else
wrap_flag = -Wl,--wrap=$(1)
TEST_WRAP_CFLAGS = -DCWIST_TEST_WRAP
endif

CC_VERSION_OUTPUT := $(shell $(CC) --version 2>/dev/null)
IS_CLANG := $(strip $(findstring clang,$(notdir $(CC))) $(findstring Clang,$(CC_VERSION_OUTPUT)) $(findstring clang,$(CC_VERSION_OUTPUT)))
ifneq (,$(IS_CLANG))
    ifeq ($(origin CXX),default)
        CXX = clang++
    endif
endif

# Probe flag support instead of trusting compiler detection: Apple Clang
# reaches the GCC flag block (its --version says "Apple clang") and lacks
# -ffat-lto-objects, so only enable LTO where the flag actually compiles.
SUPPORTS_FAT_LTO := $(shell $(CC) -ffat-lto-objects -x c -c /dev/null -o /dev/null 2>/dev/null && echo 1)

BUILD_PROFILE = perf
ifneq (,$(findstring tcc,$(notdir $(CC))))
    BUILD_PROFILE = tcc
endif

TCC_STACK_FLAGS = -O3 -g \
                  -fno-inline \
                  -fno-omit-frame-pointer \
                  -fno-optimize-sibling-calls \
                  -fno-semantic-interposition \
                  -fno-trapping-math \
                  -falign-functions=32 \
                  -fno-plt \
                  -fno-math-errno

PERF_WARNINGS = -Wextra

# Clang-specific aggressive optimizations (Apple Clang and LLVM Clang compatible)
CLANG_STACK_FLAGS = -O3 -g \
                    -falign-functions=32 \
                    -fomit-frame-pointer \
                    -finline-functions \
                    -fvectorize \
                    -fslp-vectorize \
                    -fstrict-aliasing \
                    -funroll-loops
ifeq ($(UNAME_S),Linux)
    CLANG_STACK_FLAGS += -fno-plt -fno-semantic-interposition
endif

# GCC-specific aggressive optimizations
# -flto=auto lets the final link inline across TUs (event loop <-> handlers);
# -ffat-lto-objects keeps plain code in the objects so a link without -flto
# (or a consumer that just unpacks libcwist.a) still works unchanged.
# Only probed-in (see SUPPORTS_FAT_LTO): Apple Clang lacks the fat flag.
GCC_STACK_FLAGS = -O3 -g \
                  $(if $(SUPPORTS_FAT_LTO),-flto=auto -ffat-lto-objects) \
                  -fno-plt \
                  -falign-functions=32 \
                  -falign-loops=32 \
                  -falign-jumps=32 \
                  -falign-labels=32 \
                  -fno-semantic-interposition \
                  -fomit-frame-pointer \
                  -finline-functions \
                  -fstrict-aliasing \
                  -funroll-loops

ifeq ($(BUILD_PROFILE),tcc)
    CFLAGS = $(COMMON_CFLAGS) $(TCC_STACK_FLAGS) -ftls-model=global-dynamic
else ifneq (,$(IS_CLANG))
    CFLAGS = $(COMMON_CFLAGS) $(PERF_WARNINGS) $(CLANG_STACK_FLAGS)
else
    CFLAGS = $(COMMON_CFLAGS) $(PERF_WARNINGS) $(GCC_STACK_FLAGS)
endif

URIPARSER_DIR = lib/uriparser
URIPARSER_BUILD_DIR = $(URIPARSER_DIR)/build
URIPARSER_LIB = $(URIPARSER_BUILD_DIR)/liburiparser.a
URIPARSER_CMAKE_FLAGS = -DCMAKE_BUILD_TYPE=Release \
                        -DBUILD_SHARED_LIBS=OFF \
                        -DURIPARSER_SHARED_LIBS=OFF \
                        -DURIPARSER_BUILD_DOCS=OFF \
                        -DURIPARSER_BUILD_TESTS=OFF \
                        -DURIPARSER_BUILD_FUZZERS=OFF \
                        -DURIPARSER_BUILD_TOOLS=OFF

BORINGSSL_DIR = lib/boringssl
BORINGSSL_BUILD_DIR = $(BORINGSSL_DIR)/build
BORINGSSL_SSL_LIB = $(BORINGSSL_BUILD_DIR)/libssl.a
BORINGSSL_CRYPTO_LIB = $(BORINGSSL_BUILD_DIR)/libcrypto.a

MBEDTLS_DIR = lib/mbedtls
MBEDTLS_BUILD_DIR = $(MBEDTLS_DIR)/build
MBEDTLS_TLS_LIB = $(MBEDTLS_BUILD_DIR)/library/libmbedtls.a
MBEDTLS_X509_LIB = $(MBEDTLS_BUILD_DIR)/library/libmbedx509.a
MBEDTLS_CRYPTO_LIB = $(MBEDTLS_BUILD_DIR)/library/libmbedcrypto.a

# On dev, lib/lsquic is the c4punks/lsquic fork with the draft WebTransport
# API, unmodified at the pinned commit.  Fixes CWIST needs on top of it are
# kept as patches under patches/lsquic/ (see patches/README.md).  The build exports the submodule
# into $(LSQUIC_SRC_DIR), applies the patches there, and builds and compiles
# against that copy, so lib/lsquic itself is never modified.
LSQUIC_DIR = lib/lsquic
LSQUIC_PATCH_DIR = patches/lsquic
LSQUIC_PATCHES := $(sort $(wildcard $(LSQUIC_PATCH_DIR)/*.patch))
LSQUIC_WORK_DIR = build/lsquic
LSQUIC_SRC_DIR = $(LSQUIC_WORK_DIR)/src
LSQUIC_BUILD_DIR = $(LSQUIC_WORK_DIR)/build
LSQUIC_LIB = $(LSQUIC_BUILD_DIR)/src/liblsquic/liblsquic.a
LSQUIC_REV := $(if $(wildcard $(LSQUIC_DIR)/.git),$(shell git -C $(LSQUIC_DIR) rev-parse HEAD 2>/dev/null))
LSQUIC_PATCHES_SUM := $(if $(LSQUIC_PATCHES),$(firstword $(shell cat $(LSQUIC_PATCHES) | (sha256sum 2>/dev/null || shasum -a 256))),none)
LSQUIC_KEY := $(or $(LSQUIC_REV),unversioned)-$(LSQUIC_PATCHES_SUM)
LSQUIC_SRC_STAMP := $(LSQUIC_SRC_DIR)/.cwist_patched_$(LSQUIC_KEY)
LSQUIC_STAMP := $(LSQUIC_BUILD_DIR)/.lsquic_built_$(LSQUIC_KEY)

USRSCTP_DIR = lib/usrsctp
USRSCTP_BUILD_DIR = $(USRSCTP_DIR)/build
USRSCTP_LIB = $(USRSCTP_BUILD_DIR)/usrsctplib/libusrsctp.a

CURL_LIBS := $(shell $(PKG_CONFIG) --libs libcurl 2>/dev/null)
NGHTTP2_LIBS := $(shell $(PKG_CONFIG) --libs libnghttp2 2>/dev/null)
BROTLI_LIBS := $(shell $(PKG_CONFIG) --libs libbrotlienc libbrotlicommon libbrotlidec 2>/dev/null)
# zstd via pkg-config so Homebrew's non-standard lib path (-L/opt/homebrew/...)
# is picked up on macOS; fall back to a bare -lzstd elsewhere.
ZSTD_CFLAGS := $(shell $(PKG_CONFIG) --cflags libzstd 2>/dev/null)
ZSTD_LIBS := $(shell $(PKG_CONFIG) --libs libzstd 2>/dev/null)
ifeq ($(strip $(ZSTD_LIBS)),)
ZSTD_LIBS = -lzstd
endif

# $(CNATS_LIB) and $(LSQUIC_LIB) stay in their historical positions (before
# the system libraries: link order matters with --as-needed) but are gated on
# CWIST_NATS and CWIST_HTTP3; the TLS backend archives ($(TLS_VENDOR_LIBS):
# BoringSSL, or mbedTLS when CWIST_TLS=mbedtls) always stay (HTTPS/JWT
# sessions need them).  The knobs are assigned further down; LIBS is
# recursively expanded, so the filters see the final values.
LIBS = $(if $(filter 1,$(CWIST_NATS)),$(CNATS_LIB)) \
       $(LIBTTAK_LIB) \
       $(CJSON_LIB) \
       $(URIPARSER_LIB) \
       $(if $(filter 1,$(CWIST_HTTP3)),$(LSQUIC_LIB)) \
       $(TLS_VENDOR_LIBS) \
       $(CURL_LIBS) \
       $(NGHTTP2_LIBS) \
       $(BROTLI_LIBS) \
       $(if $(filter 1,$(CWIST_PG)),$(if $(LIBPQ_LIBS),$(LIBPQ_LIBS))) \
       $(if $(filter 1,$(CWIST_MYSQL)),$(if $(MYSQL_LIBS),$(MYSQL_LIBS))) \
       -pthread -ldl -lm -lstdc++ -lz $(ZSTD_LIBS)

# SQLite Automation (3.53.4 official SHA3-256: 628a44cfe82c66aed1ccbbe85a562d2e33ebe64b3288981ed76285612227934e)
SQLITE_YEAR = 2026
SQLITE_VER = 3530400
SQLITE_ZIP = sqlite-amalgamation-$(SQLITE_VER).zip
SQLITE_URL = https://www.sqlite.org/$(SQLITE_YEAR)/$(SQLITE_ZIP)
SQLITE_SHA256 = 1e71ddf93849c6a6ecf58b827c0692073d2dd7ee40196158068f7b29f422e87d
SQLITE_DIR = lib/sqlite3

# --- Compile-time feature trimming -------------------------------------------
# Embedded builds can drop whole subsystems at compile time to shrink
# libcwist.a and the fat archive.  A knob set to 0 removes the feature's
# sources from SRCS (and its vendored archive from the link) and compiles the
# app-level entry points as stubs that report the feature as unavailable,
# using the same err_i16 = -1 idiom the WASM builds use; public headers and
# the rest of the API surface are untouched.  CWIST_TINY=1 flips every
# default (including CWIST_WEBRTC and CWIST_WEBTRANSPORT below) to off; an
# individual feature can still be re-enabled by passing its knob explicitly,
# e.g. `make CWIST_TINY=1 CWIST_DB=1`.
CWIST_TINY ?= 0
CWIST_HTTP3 ?= $(if $(filter 1,$(CWIST_TINY)),0,1)
CWIST_WS ?= $(if $(filter 1,$(CWIST_TINY)),0,1)
CWIST_DB ?= $(if $(filter 1,$(CWIST_TINY)),0,1)
CWIST_PG ?= $(if $(filter 1,$(CWIST_TINY)),0,1)
CWIST_MYSQL ?= $(if $(filter 1,$(CWIST_TINY)),0,1)
CWIST_NATS ?= $(if $(filter 1,$(CWIST_TINY)),0,1)
CWIST_JWT ?= $(if $(filter 1,$(CWIST_TINY)),0,1)
CWIST_SQLITE_FTS5 ?= 0
ifneq ($(filter-out 0 1,$(CWIST_SQLITE_FTS5)),)
    $(error CWIST_SQLITE_FTS5: unknown value '$(CWIST_SQLITE_FTS5)' (use 0 or 1))
endif

# --- TLS backend selection ---------------------------------------------------
# CWIST_TLS picks the TLS/crypto backend:
#   boringssl (default) - the vendored BoringSSL; required for HTTP/3 (lsquic
#                         needs BoringSSL's QUIC API), WebRTC DataChannel
#                         (DTLS), ECH and the hybrid PQC group list
#   mbedtls             - the vendored mbedTLS 3.6 LTS (lib/mbedtls), reached
#                         through the internal backend seam in
#                         src/security/tls/ (shim/openssl headers +
#                         backend_mbedtls.c).  A CWIST_TLS=mbedtls archive
#                         contains no BoringSSL objects or symbols.
# Degradations under mbedtls (documented in docs/performance/tls-backends.md):
# Ed25519 JWT algs fail at runtime (HS256/ES256 work), the TLS session-
# resumption counter stays 0, AIA intermediate autoload is a no-op, ECH and
# the hybrid PQC groups are unavailable.
CWIST_TLS ?= boringssl
ifneq ($(filter $(CWIST_TLS),boringssl mbedtls),$(CWIST_TLS))
    $(error CWIST_TLS: unknown backend '$(CWIST_TLS)' (use boringssl or mbedtls))
endif
ifeq ($(CWIST_TLS),mbedtls)
    ifneq ($(CWIST_HTTP3),0)
        $(warning CWIST_TLS=mbedtls: HTTP/3 (lsquic) needs BoringSSL's QUIC API; forcing CWIST_HTTP3=0)
        CWIST_HTTP3 := 0
    endif
    # CWIST serves TLS from many threads per process (HTTPS pool, handshake
    # shepherd) sharing the SSL config, session cache, ticket context and
    # CTR-DRBG; the pthread threading layer serializes those.  Both the
    # vendored mbedTLS build ($(MBEDTLS_STAMP)) and every CWIST object must
    # see the same defines or the public struct layouts diverge.
    CFLAGS += -DCWIST_TLS_MBEDTLS -DMBEDTLS_THREADING_C -DMBEDTLS_THREADING_PTHREAD
    # The shim directory shadows <openssl/*.h>; it must precede any system
    # OpenSSL headers that pkg-config pulls in via CURL_CFLAGS.
    TLS_INCLUDE_PATHS = -I./src/security/tls/shim -I./lib/mbedtls/include
    TLS_VENDOR_LIBS = $(MBEDTLS_TLS_LIB) $(MBEDTLS_X509_LIB) $(MBEDTLS_CRYPTO_LIB)
else
    TLS_INCLUDE_PATHS = -I./lib/boringssl/include
    TLS_VENDOR_LIBS = $(BORINGSSL_SSL_LIB) $(BORINGSSL_CRYPTO_LIB)
endif

ifeq ($(CWIST_HTTP3),1)
    CFLAGS += -DCWIST_HTTP3
else
    # WebTransport rides on the HTTP/3 QUIC engine; without it there is
    # nothing to build, so force the role list empty.
    CWIST_WEBTRANSPORT := none
endif
ifeq ($(CWIST_WS),1)
    CFLAGS += -DCWIST_WS
endif
ifeq ($(CWIST_DB),1)
    CFLAGS += -DCWIST_DB
    ifeq ($(CWIST_PG),1)
        ifneq ($(LIBPQ_LIBS),)
            CFLAGS += -DCWIST_HAS_LIBPQ=1
        endif
    endif
    ifeq ($(CWIST_MYSQL),1)
        ifneq ($(MYSQL_LIBS),)
            CFLAGS += -DCWIST_HAS_MYSQL=1
        endif
    endif
endif
ifeq ($(CWIST_NATS),1)
    CFLAGS += -DCWIST_NATS
endif
ifeq ($(CWIST_JWT),1)
    CFLAGS += -DCWIST_JWT
endif

# WebTransport over HTTP/3, as a comma-separated list of roles:
#   CWIST_WEBTRANSPORT=server         the WebTransport server (main's default)
#   CWIST_WEBTRANSPORT=client,server  server and the experimental client (dev's
#                                     default)
#   CWIST_WEBTRANSPORT=none           neither (0 and 1 still mean none and
#                                     every role)
# The server builds on either lsquic. With lsquic_wt.h (LSQUIC PR #629) it
# uses that session API; otherwise it uses the client-bidi-stream support of
# stock lsquic (LSQUIC_WEBTRANSPORT_SERVER_SUPPORT), which cannot open server
# streams. The client needs lsquic_wt.h. Object files rebuild on a change.
CWIST_WEBTRANSPORT ?= $(if $(filter 1,$(CWIST_TINY)),none,client,server)
comma := ,
CWIST_WT_ROLES := $(strip $(subst $(comma), ,$(CWIST_WEBTRANSPORT)))
ifeq ($(CWIST_WT_ROLES),1)
    CWIST_WT_ROLES := client server
endif
ifneq ($(filter-out client server none 0,$(CWIST_WT_ROLES)),)
    $(error CWIST_WEBTRANSPORT: unknown role '$(filter-out client server none 0,$(CWIST_WT_ROLES))' (use server, client, client$(comma)server or none))
endif
CWIST_HAVE_LSQUIC_WT := $(if $(wildcard $(LSQUIC_DIR)/include/lsquic_wt.h),1,)
# liblsquic is configured with -DLSQUIC_WEBTRANSPORT=ON (see $(LSQUIC_STAMP)),
# which on stock lsquic adds fields to struct lsquic_engine_settings: every
# translation unit including lsquic.h must see the same layout.
CFLAGS += -DLSQUIC_WEBTRANSPORT_SERVER_SUPPORT=1
ifneq ($(filter server,$(CWIST_WT_ROLES)),)
    CFLAGS += -DCWIST_WEBTRANSPORT_SERVER
endif
ifneq ($(filter client,$(CWIST_WT_ROLES)),)
    ifneq ($(CWIST_HAVE_LSQUIC_WT),1)
        $(error CWIST_WEBTRANSPORT=client needs an lsquic with the WebTransport session API: $(LSQUIC_DIR)/include/lsquic_wt.h is missing)
    endif
    CFLAGS += -DCWIST_WEBTRANSPORT_CLIENT
endif
ifeq ($(CWIST_HAVE_LSQUIC_WT),1)
    CFLAGS += -DCWIST_HAVE_LSQUIC_WT
endif

# WebRTC DataChannel (src/net/webrtc/). DataChannel-only: SDP offer/answer,
# ICE-lite, DTLS via the vendored BoringSSL, and SCTP DataChannels (RFC 8831)
# through the lib/usrsctp submodule running in AF_CONN raw mode tunneled over
# DTLS. Set CWIST_WEBRTC=0 to leave it out.  CWIST_TINY=1 (above) defaults
# it to off as well.
CWIST_WEBRTC ?= $(if $(filter 1,$(CWIST_TINY)),0,1)
ifeq ($(CWIST_TLS),mbedtls)
    ifneq ($(CWIST_WEBRTC),0)
        $(warning CWIST_TLS=mbedtls: WebRTC DataChannel uses BoringSSL DTLS; forcing CWIST_WEBRTC=0)
    endif
    CWIST_WEBRTC := 0
endif
ifeq ($(CWIST_WEBRTC),1)
    CFLAGS += -DCWIST_WEBRTC -I$(USRSCTP_DIR)/usrsctplib
endif

# Detect OS
IO_SRC = src/sys/io/io_select.c # Default fallback

ifeq ($(UNAME_S),Linux)
    CFLAGS += -DCWIST_OS_LINUX
    # Hardening: stack canaries on risky frames, libc call checking, and
    # full RELRO + PIE on linked executables.  -U first so toolchains that
    # predefine _FORTIFY_SOURCE do not warn about the redefinition.
    CFLAGS += -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2
    LIBS += -Wl,-z,relro,-z,now -pie
    # io_queue.c is a lock-free job queue (unrelated to io_uring despite the history).
    IO_SRC = src/sys/io/io_queue.c
endif
ifeq ($(UNAME_S),Darwin)
    # _DARWIN_C_SOURCE: in-file strict _POSIX_C_SOURCE/_XOPEN_SOURCE would
    # otherwise hide BSD types (u_int, ...) and kqueue/sysctl declarations.
    CFLAGS += -DCWIST_OS_BSD -D_DARWIN_C_SOURCE
    IO_SRC = src/sys/io/kqueue.c
endif
ifeq ($(UNAME_S),FreeBSD)
    # _DEFAULT_SOURCE keeps BSD-visible types available under strict
    # _POSIX_C_SOURCE on FreeBSD (same class of issue as on Darwin).
    CFLAGS += -DCWIST_OS_BSD -D_DEFAULT_SOURCE
    IO_SRC = src/sys/io/kqueue.c
endif

# Sanitizer toggle: `make SANITIZE=address,undefined test check` builds the
# library and every test with the given sanitizers.  -fno-lto must come last
# so it wins over the LTO flags baked into the optimization profiles.
ifdef SANITIZE
    CFLAGS += -fsanitize=$(SANITIZE) -fno-lto -fno-omit-frame-pointer
    LIBS += -fsanitize=$(SANITIZE)
endif

# Werror toggle for CI: `make WERROR=1` turns every warning into an error.
# Vendored sources (multipart-parser-c) are exempt; they are not our code.
ifdef WERROR
    CFLAGS += -Werror
endif

lib/multipart-parser-c/multipart_parser.o: CFLAGS := $(filter-out -Werror,$(CFLAGS))
# sqlite3 also skips LTO: lto1 re-optimizing the amalgamation at link time
# trips a known -Wstringop-overread false positive (sqlite3Strlen30) that
# -Werror then promotes to a build failure.
lib/sqlite3/sqlite3.o: CFLAGS := $(filter-out -Werror -flto=auto -ffat-lto-objects,$(CFLAGS))
ifeq ($(CWIST_SQLITE_FTS5),1)
lib/sqlite3/sqlite3.o: CFLAGS += -DSQLITE_ENABLE_FTS5
endif

# Source Files
# Feature sources (HTTP/3, WebSocket, DB/ORM, NATS, JWT) are appended
# conditionally below, gated on their CWIST_* knobs.
SRCS = src/core/sstring/sstring.c \
       src/core/seq/seq.c \
       src/core/seq/seq_auth.c \
       src/sys/err/error.c \
       src/net/http/http.c \
       src/net/http/http_pool.c \
       src/net/http/http_async.c \
       src/net/http/http_parse.c \
       src/net/http/sse.c \
       src/net/graphql/graphql.c \
       src/net/livemsg/livemsg.c \
       src/net/http/http2.c \
       src/net/http/http2_hpack.c \
       src/net/http/http2_async.c \
       src/net/http/http2_frames.c \
       src/net/http/http2_flow_control.c \
       src/net/quic_flow_control.c \
       src/net/http/curl_global.c \
       src/net/http/http_client.c \
       src/net/http/http_client_file.c \
       src/net/proxy/proxy.c \
       src/net/proxy/transport.c \
       src/net/websocket/ws_utils.c \
       src/net/http/https.c \
       src/net/http/https_upgrade_hook.c \
       src/net/http/tls_chain.c \
       src/net/grpc/grpc.c \
       src/net/grpc/grpc_client.c \
       src/net/grpc/grpc_channel.c \
       src/net/grpc/protobuf.c \
       src/https/pqc_layer.c \
       src/net/http/mux.c \
       src/net/http/multipart.c \
       src/net/http/writer_fast.c \
       src/sys/io/uring_sqpoll.c \
       src/net/http/async_server.c \
       src/net/http/async.c src/net/http/async_tls.c src/core/mem/gc.c lib/libttak/src/mem/epoch.c src/sys/sys_info.c \
    lib/libttak/src/mem/mem.c lib/libttak/src/mem/fastpath.c \
    lib/libttak/src/mem/owner.c lib/libttak/src/mem/abstract.c \
       src/net/http/cookie.c \
       src/net/http/session.c \
       src/net/http/query.c \
       lib/multipart-parser-c/multipart_parser.c \
       src/sys/session/session_manager.c \
       src/sys/app/csrf.c \
       src/sys/app/waf.c \
       src/core/siphash/siphash.c \
       src/core/design/latin_square.c \
       src/sys/app/app.c \
       src/sys/app/app_static_mem.c \
       src/sys/app/app_routes.c \
       src/sys/app/app_multiport.c \
       src/core/utils/json_builder.c \
       src/core/utils/simd_dispatch.c \
       src/core/utils/json_heal.c \
       src/core/utils/zod.c \
       src/sys/app/middleware.c \
       src/sys/app/rate_limit_redis.c \
       src/sys/app/otel.c \
       src/sys/app/config.c \
       src/sys/app/logger.c \
       src/sys/app/log_async.c \
       src/sys/app/shutdown.c \
       src/sys/app/compress.c \
       src/sys/app/test_client.c \
       src/core/log/log.c lib/libttak/src/net/mols_control.c \
       src/sys/session/flash.c \
       src/core/template/template.c \
       src/core/html/builder.c \
       src/core/html/css_composer.c \
       src/core/html/component.c \
       src/net/http/html_response.c \
       src/sys/app/assets.c \
       src/sys/app/openapi.c \
       src/sys/app/big_dumb_reply.c \
       src/core/mem/alloc.c \
       src/core/mem/arena.c \
       src/security/tls/ech.c \
       src/net/redis/cwist_redis.c \
       src/core/validation/bind.c \
       src/sys/io/reactor.c \
       src/sys/job/scheduler.c \
       src/sys/job/durable_queue.c \
       src/sys/metrics/metrics.c \
       src/sys/health/healthz.c \
       $(IO_SRC)

# --- WASM core sources -------------------------------------------------------
# Socket-independent core shared by every WASI build below: app dispatch,
# mux/middleware, HTTP/1 parser/serializer, sstring/arena/mem, query, JSON,
# template, validation, sqlite.  Excluded: TLS/BoringSSL, QUIC/HTTP/3, gRPC
# (needs HTTP/2), WebSocket transport, threads/scheduler, compression and the
# database/sync clients.  The WASM section sits above `all` in this file;
# without an explicit default goal, bare `make` would build a WASI archive.
.DEFAULT_GOAL := all

NODE ?= node
RANLIB ?= ranlib
WASM_SRCS = src/core/sstring/sstring.c \
       src/core/seq/seq.c \
       src/core/seq/seq_auth.c \
       src/sys/err/error.c \
       src/net/http/http.c \
       src/net/http/http_pool.c \
       src/net/http/http_async.c \
       src/net/http/http_parse.c \
       src/net/http/async_tls.c \
       src/net/http/mux.c \
       src/net/http/query.c \
       src/net/http/cookie.c \
       src/net/http/session.c \
       src/sys/app/app.c \
       src/sys/app/app_static_mem.c \
       src/sys/app/app_routes.c \
       src/sys/app/app_multiport.c \
       src/sys/app/middleware.c \
       src/sys/app/config.c \
       src/sys/app/logger.c \
       src/sys/app/log_async.c \
       src/sys/app/shutdown.c \
       src/sys/app/big_dumb_reply.c \
       src/sys/app/test_client.c \
       src/core/siphash/siphash.c \
       src/core/utils/json_builder.c \
       src/core/utils/simd_dispatch.c \
       src/core/utils/json_heal.c \
       src/core/utils/zod.c \
       src/core/template/template.c \
       src/core/html/builder.c \
       src/core/html/css_composer.c \
       src/core/html/component.c \
       src/net/http/html_response.c \
       src/sys/app/assets.c \
       src/core/validation/bind.c \
       src/core/mem/alloc.c \
       src/core/mem/arena.c \
       src/core/db/db.c \
       lib/sqlite3/sqlite3.c \
       lib/cjson/cJSON.c
# Host pkg-config -I paths (curl/nghttp2/...) must NOT leak into the WASI
# sysroot, so the WASM builds use their own minimal include set.
WASM_INCLUDE_PATHS = -I./include -I./lib -I./lib/cjson -I./lib/boringssl/include -I./lib/libttak/include -I./lib/sqlite3

# --- WASI 0.2 (wasm32-wasip2) smoke ------------------------------------------------
# The WASM_SRCS core plus the WASI compat layer, built with wasi-sdk and run
# under a WASI host (wasmtime). The preview1 target was retired: 0.2 covers
# its use, and three WASM flavors cost more than they earn (issue #203).
# WASI_SDK / WASMTIME are shared with the component targets below.
WASI_SDK ?= $(HOME)/toolchains/wasi-sdk-25.0-x86_64-linux
WASMTIME ?= wasmtime
# Overridable to wasm32-wasip3 for the WASI 0.3 pipeline (issue #203): the
# whole section builds and links unchanged, and wasip3 runs under wasmtime
# 48+. See docs/api/wasm-component.md for the current runtime caveats.
WASIP2_TARGET = wasm32-wasip2
# wasi-sdk ships libwasi-emulated-pthread only for the p1/p2 sysroots; the
# wasip3 libc covers the pthread symbols itself (verified: no undefined
# symbols with the library dropped).
WASIP2_LDLIBS = $(if $(findstring wasip2,$(WASIP2_TARGET)),-lwasi-emulated-pthread,) \
	-lwasi-emulated-getpid
WASIP2_BUILD_DIR = .wasip2-build/$(WASIP2_TARGET)
WASIP2_ARCHIVE = libcwist_wasip2_$(WASIP2_TARGET).a
WASIP2_CFLAGS = -std=c17 -O2 -Wall -fvisibility=hidden \
	-D_WASI_EMULATED_GETPID \
	$(WASM_INCLUDE_PATHS) $(COMMON_DEFINES)
WASIP2_EXTRA_SRCS = src/sys/wasi/compat.c src/sys/metrics/metrics.c \
    src/net/http/writer_fast.c lib/libttak/src/net/lattice.c \
    lib/libttak/src/shared/shared.c lib/libttak/src/timing/deadline.c \
    src/core/log/log.c lib/libttak/src/net/mols_control.c \
    src/net/http/async.c src/core/mem/gc.c lib/libttak/src/mem/epoch.c src/sys/sys_info.c \
    lib/libttak/src/mem/mem.c lib/libttak/src/mem/fastpath.c \
    lib/libttak/src/mem/owner.c lib/libttak/src/mem/abstract.c
WASIP2_SRCS = $(WASM_SRCS) $(WASIP2_EXTRA_SRCS)
WASIP2_OBJS = $(WASIP2_SRCS:%.c=$(WASIP2_BUILD_DIR)/%.o)
WASIP2_PORT ?= 18099
# The socket request path (16KB read buffer + parse/route/serialize frames +
# sqlite) peaks near 96KB of stack; wasm-ld's 64KB default overflows into
# linear memory and silently corrupts adjacent objects (under wasip3 the first
# request after accept traps with an OOB read at a wild negative SP; see
# docs/api/wasm-component.md "Resolved: socket request path under wasip3").
WASIP2_STACK_BYTES ?= 1048576

$(WASIP2_BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(WASI_SDK)/bin/clang --target=$(WASIP2_TARGET) $(WASIP2_CFLAGS) -c -o $@ $<

$(WASIP2_ARCHIVE): $(WASIP2_OBJS)
	$(WASI_SDK)/bin/ar rcs $@ $(WASIP2_OBJS)

wasip2-smoke: $(WASIP2_ARCHIVE)
	$(WASI_SDK)/bin/clang --target=$(WASIP2_TARGET) $(WASIP2_CFLAGS) \
	    -DWASIP2_SMOKE_PORT=$(WASIP2_PORT) -o wasip2_smoke.wasm tests/wasip2_smoke.c \
	    $(WASIP2_ARCHIVE) $(WASIP2_LDLIBS) \
	    -Wl,--gc-sections -Wl,--allow-undefined -Wl,-z,stack-size=$(WASIP2_STACK_BYTES)
	@set -e; \
	LOG=/tmp/cwist_wasip2_smoke.$$$$.log; \
	if [ "$(findstring wasip3,$(WASIP2_TARGET))" = "" ]; then PREVIEW2="-S preview2=y"; else PREVIEW2=""; fi; \
	$(WASMTIME) run $$PREVIEW2 -S tcp=y -S inherit-network=y \
	    --env CWIST_C1M_MODE=0 wasip2_smoke.wasm >$$LOG 2>&1 & \
	WPID=$$!; \
	trap "kill -9 $$WPID 2>/dev/null || true" EXIT; \
	ok=0; \
	for i in $$(seq 1 30); do \
	    sleep 0.3; \
	    body=$$(curl -s -m 2 http://127.0.0.1:$(WASIP2_PORT)/hello || true); \
	    if [ "$$body" = "hello from WASI 0.2" ]; then ok=1; break; fi; \
	done; \
	if [ $$ok -eq 1 ]; then \
	    body=$$(curl -s -m 2 http://127.0.0.1:$(WASIP2_PORT)/hello || true); \
	    [ "$$body" = "hello from WASI 0.2" ] || ok=0; \
	fi; \
	cat $$LOG; rm -f $$LOG; \
	if [ $$ok -ne 1 ]; then echo "wasip2-smoke: curl probe failed"; exit 1; fi; \
	kill -9 $$WPID 2>/dev/null || true; \
	echo "wasip2-smoke: PASS (socket server served /hello over wasi:sockets)"

clean-wasip2:
	rm -rf .wasip2-build libcwist_wasip2_*.a wasip2_smoke.wasm wasm_abi_layout.wasm

# --- lwIP (vendored for the adapter tests, issue #447 Phase 3) ---------------------
# The core and IPv4 sources; tests/lwip/lwipopts.h turns off what the adapter
# tests do not use, so the extra files compile to nothing.
LWIP_DIR = lib/lwip
LWIP_CORE_SRCS = $(wildcard $(LWIP_DIR)/src/core/*.c $(LWIP_DIR)/src/core/ipv4/*.c)
LWIP_TEST_INCLUDES = -Itests/lwip -I$(LWIP_DIR)/src/include

# mbedTLS (lib/mbedtls, 3.6) for the lwIP TLS tests, configured by
# tests/lwip/cwist_test_mbedtls_config.h: a small TLS 1.2 server profile.
# Host and Cortex-M objects build in their own directories.
MBEDTLS_TEST_SRCS = $(wildcard $(MBEDTLS_DIR)/library/*.c)
MBEDTLS_TEST_CFLAGS = -DMBEDTLS_CONFIG_FILE='"cwist_test_mbedtls_config.h"' -Itests/lwip \
	-I$(MBEDTLS_DIR)/include -I$(MBEDTLS_DIR)/library
MBEDTLS_TEST_HOST_DIR = .mbedtls-test/host
MBEDTLS_TEST_HOST_LIB = $(MBEDTLS_TEST_HOST_DIR)/libmbedtls-test.a
MBEDTLS_TEST_HOST_OBJS = $(MBEDTLS_TEST_SRCS:$(MBEDTLS_DIR)/library/%.c=$(MBEDTLS_TEST_HOST_DIR)/%.o)

$(MBEDTLS_TEST_HOST_DIR)/%.o: $(MBEDTLS_DIR)/library/%.c tests/lwip/cwist_test_mbedtls_config.h
	@mkdir -p $(dir $@)
	$(CC) -std=c99 -O2 $(MBEDTLS_TEST_CFLAGS) -c -o $@ $<

$(MBEDTLS_TEST_HOST_LIB): $(MBEDTLS_TEST_HOST_OBJS)
	$(AR) rcs $@ $^

# --- Bare metal (arm-none-eabi / Cortex-M, issue #447) -------------------------
# The WASI core (WASM_SRCS + WASIP2_EXTRA_SRCS) minus sqlite/db, the test
# client and the WASI compat layer, built for a single-threaded firmware on
# newlib-nano.  Requests arrive through cwist_app_dispatch_memory() only.
# The -D_POSIX_* knobs make newlib declare the pthread/timer APIs that
# src/sys/port/baremetal.c implements; _Thread_local/__thread collapse to
# plain statics (one thread: no TLS block, no __aeabi_read_tp).  The
# firmware defines the <cwist/sys/port.h> hooks and links with --gc-sections.
BAREMETAL_CROSS ?= arm-none-eabi-
BAREMETAL_ARCH ?= -mcpu=cortex-m7 -mthumb -mfpu=fpv5-d16 -mfloat-abi=hard
BAREMETAL_BUILD_DIR = .baremetal-build
BAREMETAL_ARCHIVE = libcwist_baremetal.a
BAREMETAL_EXTRA_CFLAGS ?=
BAREMETAL_CFLAGS = -std=c17 -Os -Wall $(BAREMETAL_ARCH) --specs=nano.specs \
	-ffunction-sections -fdata-sections -DCWIST_BAREMETAL \
	-D_POSIX_THREADS=200809L -D_POSIX_READER_WRITER_LOCKS=200809L \
	-D_POSIX_TIMERS=200809L -D_POSIX_MONOTONIC_CLOCK=200809L \
	-D_POSIX_PRIORITY_SCHEDULING=200809L -D_Thread_local= -D__thread= \
	$(WASM_INCLUDE_PATHS) $(COMMON_DEFINES) $(BAREMETAL_EXTRA_CFLAGS)
BAREMETAL_SRCS = $(filter-out lib/sqlite3/sqlite3.c src/core/db/db.c src/sys/app/test_client.c,$(WASM_SRCS)) \
	$(filter-out src/sys/wasi/compat.c src/net/http/writer_fast.c,$(WASIP2_EXTRA_SRCS)) \
	src/sys/port/baremetal.c src/sys/port/baremetal_time.c
BAREMETAL_OBJS = $(BAREMETAL_SRCS:%.c=$(BAREMETAL_BUILD_DIR)/%.o)

CWIST_PLATFORM ?= hosted
DISTRIBUTION_SRCS = $(SRCS)
DISTRIBUTION_CFLAGS = $(CFLAGS)
DISTRIBUTION_ARCHIVE = $(LIB_NAME)
ifeq ($(CWIST_PLATFORM),baremetal)
BAREMETAL_CROSS = $(if $(CROSS_COMPILE),$(CROSS_COMPILE),arm-none-eabi-)
DISTRIBUTION_SRCS = $(BAREMETAL_SRCS)
DISTRIBUTION_CFLAGS = $(BAREMETAL_CFLAGS)
DISTRIBUTION_ARCHIVE = $(BAREMETAL_ARCHIVE)
else ifneq ($(CWIST_PLATFORM),hosted)
$(error CWIST_PLATFORM: unknown target '$(CWIST_PLATFORM)' (use hosted or baremetal))
endif
# qemu-arm (user mode) runs the Thumb-2 firmware with semihosting output; it
# is not a board model (no NVIC/SysTick), see tests/baremetal/board.c.
QEMU_ARM ?= qemu-arm
BAREMETAL_ALLOC_WRAP = -Wl,--wrap=malloc -Wl,--wrap=calloc -Wl,--wrap=realloc

$(BAREMETAL_BUILD_DIR)/%.o: %.c
	@mkdir -p $(dir $@)
	$(BAREMETAL_CROSS)gcc $(BAREMETAL_CFLAGS) -c -o $@ $<

$(BAREMETAL_ARCHIVE): $(BAREMETAL_OBJS)
	$(BAREMETAL_CROSS)ar rcs $@ $(BAREMETAL_OBJS)

baremetal: $(BAREMETAL_ARCHIVE)

# Hello firmware on an STM32H743-shaped memory map: routes, JSON, 404, the
# entropy hook and a heap/stack high-water report, all through in-memory
# dispatch.  hello.elf has no RTC (time() fails, so no Date header);
# hello-rtc.elf backs _gettimeofday and expects Date.
BAREMETAL_HELLO = $(BAREMETAL_BUILD_DIR)/hello.elf $(BAREMETAL_BUILD_DIR)/hello-rtc.elf
$(BAREMETAL_BUILD_DIR)/hello-rtc.elf: BOARD_FLAGS = -DBOARD_RTC
$(BAREMETAL_HELLO): $(BAREMETAL_ARCHIVE) tests/baremetal/hello.c tests/baremetal/board.c tests/baremetal/stm32h743.ld
	$(BAREMETAL_CROSS)gcc $(BAREMETAL_CFLAGS) $(BOARD_FLAGS) -DBOARD_QEMU_USER -nostartfiles \
	    --specs=nosys.specs -T tests/baremetal/stm32h743.ld -Wl,--gc-sections \
	    -Wl,--no-warn-rwx-segments $(BAREMETAL_ALLOC_WRAP) -Wl,-Map=$(@:.elf=.map) -o $@ \
	    tests/baremetal/hello.c tests/baremetal/board.c $(BAREMETAL_ARCHIVE) -lm
	$(BAREMETAL_CROSS)size $@

# The lwIP adapter on Cortex-M: CWIST + src/sys/port/lwip.c + the vendored
# lwIP core (tests/lwip/lwipopts.h), client and server over loopback.
BAREMETAL_LWIP_SRCS = tests/baremetal/hello_lwip.c tests/baremetal/board.c src/sys/port/lwip.c \
	tests/lwip/loop_client.c $(LWIP_CORE_SRCS)
$(BAREMETAL_BUILD_DIR)/hello-lwip.elf: $(BAREMETAL_ARCHIVE) $(BAREMETAL_LWIP_SRCS) tests/baremetal/stm32h743.ld \
	    tests/lwip/lwipopts.h tests/lwip/arch/cc.h tests/lwip/loop_client.h include/cwist/sys/port/lwip.h
	$(BAREMETAL_CROSS)gcc $(BAREMETAL_CFLAGS) $(LWIP_TEST_INCLUDES) -DBOARD_QEMU_USER -nostartfiles \
	    --specs=nosys.specs -T tests/baremetal/stm32h743.ld -Wl,--gc-sections \
	    -Wl,--no-warn-rwx-segments $(BAREMETAL_ALLOC_WRAP) -Wl,-Map=$(@:.elf=.map) -o $@ \
	    $(BAREMETAL_LWIP_SRCS) $(BAREMETAL_ARCHIVE) -lm
	$(BAREMETAL_CROSS)size $@

# HTTPS on Cortex-M: the adapter built with CWIST_LWIP_TLS, lwIP, and the
# vendored mbedTLS (tests/lwip/cwist_test_mbedtls_config.h) cross-compiled
# into its own archive, against the shared TLS test client.
BAREMETAL_MBEDTLS_DIR = $(BAREMETAL_BUILD_DIR)/mbedtls
BAREMETAL_MBEDTLS_LIB = $(BAREMETAL_MBEDTLS_DIR)/libmbedtls-test.a
BAREMETAL_MBEDTLS_OBJS = $(MBEDTLS_TEST_SRCS:$(MBEDTLS_DIR)/library/%.c=$(BAREMETAL_MBEDTLS_DIR)/%.o)
$(BAREMETAL_MBEDTLS_DIR)/%.o: $(MBEDTLS_DIR)/library/%.c tests/lwip/cwist_test_mbedtls_config.h
	@mkdir -p $(dir $@)
	$(BAREMETAL_CROSS)gcc -std=c99 -Os $(BAREMETAL_ARCH) --specs=nano.specs -ffunction-sections \
	    -fdata-sections $(MBEDTLS_TEST_CFLAGS) $(BAREMETAL_EXTRA_CFLAGS) -c -o $@ $<
$(BAREMETAL_MBEDTLS_LIB): $(BAREMETAL_MBEDTLS_OBJS)
	$(BAREMETAL_CROSS)ar rcs $@ $^
BAREMETAL_TLS_SRCS = tests/baremetal/hello_tls.c tests/baremetal/board.c src/sys/port/lwip.c \
	tests/lwip/loop_client.c tests/lwip/tls_client.c $(LWIP_CORE_SRCS)
$(BAREMETAL_BUILD_DIR)/hello-tls.elf: $(BAREMETAL_ARCHIVE) $(BAREMETAL_MBEDTLS_LIB) $(BAREMETAL_TLS_SRCS) \
	    tests/baremetal/stm32h743.ld tests/lwip/lwipopts.h tests/lwip/arch/cc.h tests/lwip/loop_client.h \
	    tests/lwip/tls_client.h tests/lwip/test_tls_cert.h include/cwist/sys/port/lwip.h
	$(BAREMETAL_CROSS)gcc $(BAREMETAL_CFLAGS) $(LWIP_TEST_INCLUDES) $(MBEDTLS_TEST_CFLAGS) -DCWIST_LWIP_TLS \
	    -DBOARD_QEMU_USER -nostartfiles --specs=nosys.specs -T tests/baremetal/stm32h743.ld \
	    -Wl,--gc-sections -Wl,--no-warn-rwx-segments $(BAREMETAL_ALLOC_WRAP) -Wl,-Map=$(@:.elf=.map) -o $@ \
	    $(BAREMETAL_TLS_SRCS) $(BAREMETAL_MBEDTLS_LIB) $(BAREMETAL_ARCHIVE) -lm
	$(BAREMETAL_CROSS)size $@

# Each run's output is kept next to its ELF (<name>.log): the size gate
# reads the heap/stack high-water marks from it.
BAREMETAL_FIRMWARE = hello hello-rtc hello-lwip hello-tls
baremetal-smoke: $(BAREMETAL_HELLO) $(BAREMETAL_BUILD_DIR)/hello-lwip.elf $(BAREMETAL_BUILD_DIR)/hello-tls.elf
	@set -e; for fw in $(BAREMETAL_FIRMWARE); do \
	    echo "$(QEMU_ARM) -cpu cortex-m7 $(BAREMETAL_BUILD_DIR)/$$fw.elf"; \
	    $(QEMU_ARM) -cpu cortex-m7 $(BAREMETAL_BUILD_DIR)/$$fw.elf > $(BAREMETAL_BUILD_DIR)/$$fw.log 2>&1 \
	        || { cat $(BAREMETAL_BUILD_DIR)/$$fw.log; exit 1; }; \
	    cat $(BAREMETAL_BUILD_DIR)/$$fw.log; \
	done

# Flash, static RAM and heap/stack high-water budgets for the smoke firmware
# (scripts/ci/baremetal-budget.txt). Run after baremetal-smoke.
baremetal-size-gate: baremetal-smoke
	$(PYTHON) scripts/ci/baremetal_size_gate.py --size $(BAREMETAL_CROSS)size \
	    --budget scripts/ci/baremetal-budget.txt \
	    $(foreach fw,$(BAREMETAL_FIRMWARE),$(BAREMETAL_BUILD_DIR)/$(fw).elf)

clean-baremetal:
	rm -rf $(BAREMETAL_BUILD_DIR) $(BAREMETAL_ARCHIVE)

# --- Component boundary (experimental, issue #203) --------------------------------
# wit/cwist.wit is the component-model counterpart of wasm_entry.h. Both
# worlds are validated wherever wit-bindgen is installed; a loud no-op
# elsewhere. CI pins the toolchain when this gate is promoted to a required
# job.
CWIST_WORLDS = cwist-guest cwist-guest-stream
wit-check:
	@if command -v wit-bindgen > /dev/null 2>&1; then \
	    rm -rf .wit-check && mkdir -p .wit-check && \
	    for world in $(CWIST_WORLDS); do \
	        wit-bindgen c wit/ --world $$world --out-dir .wit-check/$$world > /dev/null || exit 1; \
	    done && \
	    rm -rf .wit-check && echo "wit-check: OK"; \
	else \
	    echo "wit-check: wit-bindgen not installed, skipping"; \
	fi

# Spike for the component browser bundle (issue #203, stage 2): transpile the
# wasip2 guest component into JS with jco. Fetches @bytecodealliance/jco via
# npm exec on first use. The output is generated, never committed.
JCO_PKG ?= @bytecodealliance/jco@1.44.0
JCO_SHIM_P2 ?= @bytecodealliance/preview2-shim@0.32.3
JCO_SHIM_P3 ?= @bytecodealliance/preview3-shim@0.15.1
ESBUILD_PKG ?= esbuild@0.28.2

jco-transpile: wasip2-smoke
	npm exec -y --package=$(JCO_PKG) -- \
	    jco transpile wasip2_smoke.wasm --out-dir .jco-out

# --- Component dispatch guest (issue #203, stage 2) -----------------------------
# Same dispatch boundary as the Emscripten wrapper test, reached through the
# cwist-guest world (wit/cwist.wit) instead of the pointer ABI: wit-bindgen
# generates the canonical ABI shims, wasi-sdk compiles the guest core module
# for wasm32-wasip2, wasm-tools componentizes it, jco transpiles it to JS,
# and a node test drives it through wasm/npm/component.js.
# All artifacts are generated, never committed.
WIT_BINDINGS_DIR = .wit-bindings
COMPONENT_BUILD_DIR = .component-build/$(WASIP2_TARGET)
JCO_GUEST_DIR = .jco-guest/$(WASIP2_TARGET)
# Host shim satisfying the guest's WASI imports: preview2-shim for wasip2
# guests, preview3-shim for wasip3 (0.3) guests.
JCO_SHIM ?= $(JCO_SHIM_P2)
# Node needs --experimental-wasm-jspi for 0.3 components (JSPI drives the
# canonical-ABI async lowering); 0.2 guests link statically and pass nothing.
NODE_FLAGS ?=

# Bindings are generated per world (each world lowers its own imports; the
# stream world adds the async host import). Generated files keep the world
# name (cwist_guest.h/cwist_guest.c), so each world gets its own directory.
wit-bindings:
	@if command -v wit-bindgen > /dev/null 2>&1; then \
	    rm -rf $(WIT_BINDINGS_DIR) && mkdir -p $(WIT_BINDINGS_DIR) && \
	    for world in $(CWIST_WORLDS); do \
	        wit-bindgen c wit/ --world $$world --out-dir $(WIT_BINDINGS_DIR)/$$world > /dev/null || exit 1; \
	    done && \
	    echo "wit-bindings: OK"; \
	else \
	    echo "wit-bindings: wit-bindgen not installed, skipping"; \
	fi

$(COMPONENT_BUILD_DIR)/guest.o: tests/wasm_component_guest.c wit-bindings
	@mkdir -p $(COMPONENT_BUILD_DIR)
	$(WASI_SDK)/bin/clang --target=$(WASIP2_TARGET) $(WASIP2_CFLAGS) \
	    -I$(WIT_BINDINGS_DIR)/cwist-guest -c -o $@ $<

$(COMPONENT_BUILD_DIR)/cwist_guest.o: wit-bindings
	@mkdir -p $(COMPONENT_BUILD_DIR)
	$(WASI_SDK)/bin/clang --target=$(WASIP2_TARGET) $(WASIP2_CFLAGS) \
	    -I$(WIT_BINDINGS_DIR)/cwist-guest -c -o $@ $(WIT_BINDINGS_DIR)/cwist-guest/cwist_guest.c

# component embed merges the chosen world into wasi-sdk's component-type
# section and emits the final component in one step (wasm-tools >= 1.25).
# The world must be named explicitly once wit/ holds more than one.
$(COMPONENT_BUILD_DIR)/guest.component.wasm: $(COMPONENT_BUILD_DIR)/guest.o \
                                              $(COMPONENT_BUILD_DIR)/cwist_guest.o \
                                              libcwist_wasip2_$(WASIP2_TARGET).a
	$(WASI_SDK)/bin/clang --target=$(WASIP2_TARGET) $(WASIP2_CFLAGS) \
	    -o $(COMPONENT_BUILD_DIR)/guest.core.wasm \
	    $(COMPONENT_BUILD_DIR)/guest.o $(COMPONENT_BUILD_DIR)/cwist_guest.o \
	    $(WIT_BINDINGS_DIR)/cwist-guest/cwist_guest_component_type.o \
	    $(WASIP2_ARCHIVE) $(WASIP2_LDLIBS) \
	    -Wl,--gc-sections -Wl,--allow-undefined -Wl,-z,stack-size=$(WASIP2_STACK_BYTES)
	wasm-tools component embed wit/ --world cwist-guest \
	    $(COMPONENT_BUILD_DIR)/guest.core.wasm -o $@

component-guest: $(COMPONENT_BUILD_DIR)/guest.component.wasm

# --- Service-worker example (example/wasm-service-worker) ---------------------
# The example app as a cwist-guest component.  wasm-sw-example transpiles it
# twice: for node (smoke.js) and for the browser with async instantiation,
# because a service worker may not use top-level await, which jco's default
# self-instantiating output needs.  esbuild then bundles sw.js with the
# adapter and the preview2-shim browser imports into site/, which is what a
# static host serves.
SW_EXAMPLE_DIR = example/wasm-service-worker
SW_BUILD_DIR = $(SW_EXAMPLE_DIR)/build

$(SW_BUILD_DIR)/app.o: $(SW_EXAMPLE_DIR)/app.c wit-bindings
	@mkdir -p $(SW_BUILD_DIR)
	$(WASI_SDK)/bin/clang --target=$(WASIP2_TARGET) $(WASIP2_CFLAGS) \
	    -I$(WIT_BINDINGS_DIR)/cwist-guest -c -o $@ $<

$(SW_BUILD_DIR)/app.component.wasm: $(SW_BUILD_DIR)/app.o $(COMPONENT_BUILD_DIR)/cwist_guest.o \
                                    libcwist_wasip2_$(WASIP2_TARGET).a
	$(WASI_SDK)/bin/clang --target=$(WASIP2_TARGET) $(WASIP2_CFLAGS) \
	    -o $(SW_BUILD_DIR)/app.core.wasm \
	    $(SW_BUILD_DIR)/app.o $(COMPONENT_BUILD_DIR)/cwist_guest.o \
	    $(WIT_BINDINGS_DIR)/cwist-guest/cwist_guest_component_type.o \
	    $(WASIP2_ARCHIVE) $(WASIP2_LDLIBS) \
	    -Wl,--gc-sections -Wl,--allow-undefined -Wl,-z,stack-size=$(WASIP2_STACK_BYTES)
	wasm-tools component embed wit/ --world cwist-guest $(SW_BUILD_DIR)/app.core.wasm -o $@

wasm-sw-example: $(SW_BUILD_DIR)/app.component.wasm
	npm exec -y --package=$(JCO_PKG) -- \
	    jco transpile $(SW_BUILD_DIR)/app.component.wasm --out-dir $(SW_BUILD_DIR)/node
	npm install --prefix $(SW_BUILD_DIR)/node --no-save --no-fund --no-audit \
	    --silent $(JCO_SHIM_P2)
	npm exec -y --package=$(JCO_PKG) -- \
	    jco transpile $(SW_BUILD_DIR)/app.component.wasm --out-dir $(SW_BUILD_DIR)/browser \
	    --instantiation async --no-nodejs-compat
	mkdir -p $(SW_BUILD_DIR)/site
	npm exec -y --package=$(ESBUILD_PKG) -- esbuild $(SW_EXAMPLE_DIR)/sw.js \
	    --bundle --platform=browser --format=iife --conditions=browser \
	    --alias:@bytecodealliance/preview2-shim=./$(SW_BUILD_DIR)/node/node_modules/@bytecodealliance/preview2-shim/dist/browser/index.js \
	    --alias:node:fs/promises=$(abspath tests/wasm_component_browser_fs.js) \
	    --outfile=$(SW_BUILD_DIR)/site/sw.js
	cp $(SW_EXAMPLE_DIR)/index.html $(SW_BUILD_DIR)/browser/*.wasm $(SW_BUILD_DIR)/site/
	@echo "wasm-sw-example: serve $(SW_BUILD_DIR)/site/ over http://localhost"

# Node smoke of the example app: the same component through the same adapter
# the service worker uses (the worker itself needs a browser).
wasm-sw-smoke: wasm-sw-example
	SW_JCO_DIR=$(abspath $(SW_BUILD_DIR)/node) $(NODE) $(SW_EXAMPLE_DIR)/smoke.js

# Browser test of the service-worker example in headless Chromium via Playwright.
wasm-sw-browser-test: wasm-sw-example
	$(NODE) tests/browser/sw_example.mjs

# The struct layout contract (tests/abi_layout.h) on wasm32, where pointers
# are 4 bytes: the native test_abi_layout covers the 64-bit targets.
wasm-abi-layout:
	$(WASI_SDK)/bin/clang --target=$(WASIP2_TARGET) $(WASIP2_CFLAGS) \
	    -o wasm_abi_layout.wasm tests/test_abi_layout.c tests/abi_layout_legacy.c \
	    -lwasi-emulated-getpid
	$(WASMTIME) run wasm_abi_layout.wasm

# Versioned npm tarball of the cwist-wasm adapter (wasm/npm): packs it into
# dist/cwist-wasm-<version>.tgz once the component smoke has driven the same
# adapter; CI installs the tarball into a clean directory.
wasm-dist: component-smoke
	@mkdir -p dist; \
	tmpdir="$$(mktemp -d)" || exit 1; \
	trap 'rm -rf "$$tmpdir"' EXIT; \
	cp -R wasm/npm/. "$$tmpdir/"; \
	npm --prefix "$$tmpdir" pkg set version=$(VERSION) >/dev/null || exit 1; \
	npm pack "$$tmpdir" --pack-destination dist >/dev/null || exit 1; \
	echo "dist/$$(ls dist | grep cwist-wasm | tail -1)"

component-smoke: component-guest
	npm exec -y --package=$(JCO_PKG) -- \
	    jco transpile $(COMPONENT_BUILD_DIR)/guest.component.wasm --out-dir $(JCO_GUEST_DIR)
	npm install --prefix $(JCO_GUEST_DIR) --no-save --no-fund --no-audit \
	    --silent $(JCO_SHIM)
	JCO_DIR=$(JCO_GUEST_DIR) $(NODE) $(NODE_FLAGS) tests/wasm_component_test.js

# 0.3 variant of the component smoke (issue #203, stage 3 evaluation): same
# guest and assertions, built for wasm32-wasip3, hosted by preview3-shim under
# node's JSPI. Requires wasi-sdk >= 34; the probe fails loudly on older SDKs.
component-smoke-p3:
	@probe="$$(mktemp --suffix=.wasm 2>/dev/null || mktemp -t cwist_p3_probe.XXXXXX)" || exit 1; \
	trap 'rm -f "$$probe"' EXIT; \
	if ! printf 'int main(void){return 0;}\n' | \
	    $(WASI_SDK)/bin/clang --target=wasm32-wasip3 -x c - -o "$$probe" \
	    > /dev/null 2>&1; then \
	    echo "component-smoke-p3: $(WASI_SDK) has no wasip3 sysroot (needs wasi-sdk >= 34)"; \
	    exit 1; \
	fi
	$(MAKE) component-smoke WASIP2_TARGET=wasm32-wasip3 \
	    JCO_SHIM=$(JCO_SHIM_P3) NODE_FLAGS=--experimental-wasm-jspi

# --- Streaming dispatch guest (issue #203, stage 3) ---------------------------
# The cwist-guest-stream world adds the async host import send-chunk, which
# 0.2 components cannot lower, so this guest only builds for wasm32-wasip3.
# The node host supplies sendChunk through an esbuild alias, mirroring how a
# bundler consumer wires the import.
STREAM_JCO_DIR = .jco-guest-stream/$(WASIP2_TARGET)

$(COMPONENT_BUILD_DIR)/stream_guest.o: tests/wasm_component_stream_guest.c wit-bindings
	@mkdir -p $(COMPONENT_BUILD_DIR)
	$(WASI_SDK)/bin/clang --target=$(WASIP2_TARGET) $(WASIP2_CFLAGS) \
	    -I$(WIT_BINDINGS_DIR)/cwist-guest-stream -c -o $@ $<

$(COMPONENT_BUILD_DIR)/cwist_guest_stream.o: wit-bindings
	@mkdir -p $(COMPONENT_BUILD_DIR)
	$(WASI_SDK)/bin/clang --target=$(WASIP2_TARGET) $(WASIP2_CFLAGS) \
	    -I$(WIT_BINDINGS_DIR)/cwist-guest-stream -c -o $@ \
	    $(WIT_BINDINGS_DIR)/cwist-guest-stream/cwist_guest_stream.c

$(COMPONENT_BUILD_DIR)/stream_guest.component.wasm: $(COMPONENT_BUILD_DIR)/stream_guest.o \
                                                    $(COMPONENT_BUILD_DIR)/cwist_guest_stream.o \
                                                    libcwist_wasip2_$(WASIP2_TARGET).a
	$(WASI_SDK)/bin/clang --target=$(WASIP2_TARGET) $(WASIP2_CFLAGS) \
	    -o $(COMPONENT_BUILD_DIR)/stream_guest.core.wasm \
	    $(COMPONENT_BUILD_DIR)/stream_guest.o $(COMPONENT_BUILD_DIR)/cwist_guest_stream.o \
	    $(WIT_BINDINGS_DIR)/cwist-guest-stream/cwist_guest_stream_component_type.o \
	    $(WASIP2_ARCHIVE) $(WASIP2_LDLIBS) \
	    -Wl,--gc-sections -Wl,--allow-undefined -Wl,-z,stack-size=$(WASIP2_STACK_BYTES)
	wasm-tools component embed wit/ --world cwist-guest-stream \
	    $(COMPONENT_BUILD_DIR)/stream_guest.core.wasm -o $@

component-stream-smoke: $(COMPONENT_BUILD_DIR)/stream_guest.component.wasm
	npm exec -y --package=$(JCO_PKG) -- \
	    jco transpile $(COMPONENT_BUILD_DIR)/stream_guest.component.wasm --out-dir $(STREAM_JCO_DIR)
	npm install --prefix $(STREAM_JCO_DIR) --no-save --no-fund --no-audit \
	    --silent $(JCO_SHIM_P3)
	npm exec -y --package=$(ESBUILD_PKG) -- \
	    esbuild $(STREAM_JCO_DIR)/stream_guest.component.js \
	    --bundle --platform=node --format=esm \
	    --alias:c4punks:cwist/host=$(abspath tests/wasm_component_stream_host.js) \
	    --external:@bytecodealliance/jco-node-fs* \
	    --outfile=$(STREAM_JCO_DIR)/bundle.mjs
	# preview3-shim pulls in preview2-shim's io worker, which spawns
	# new Worker(new URL("./worker-thread.bundle.js", import.meta.url));
	# esbuild does not emit that file, so place it next to the bundle.
	cp $(STREAM_JCO_DIR)/node_modules/@bytecodealliance/preview2-shim/dist/io/worker-thread.bundle.js \
	    $(STREAM_JCO_DIR)/worker-thread.bundle.js
	BUNDLE=$(abspath $(STREAM_JCO_DIR)/bundle.mjs) \
	    $(NODE) --experimental-wasm-jspi tests/wasm_component_stream_test.js

component-stream-smoke-p3:
	@probe="$$(mktemp --suffix=.wasm 2>/dev/null || mktemp -t cwist_p3_probe.XXXXXX)" || exit 1; \
	trap 'rm -f "$$probe"' EXIT; \
	if ! printf 'int main(void){return 0;}\n' | \
	    $(WASI_SDK)/bin/clang --target=wasm32-wasip3 -x c - -o "$$probe" \
	    > /dev/null 2>&1; then \
	    echo "component-stream-smoke-p3: $(WASI_SDK) has no wasip3 sysroot (needs wasi-sdk >= 34)"; \
	    exit 1; \
	fi
	$(MAKE) component-stream-smoke WASIP2_TARGET=wasm32-wasip3

clean-component:
	rm -rf $(WIT_BINDINGS_DIR) .component-build .jco-guest .jco-guest-stream $(SW_BUILD_DIR)

# Packaging gate for the browser bundle (issue #203, stage 2 remainder): the
# transpiled component plus the cwist-wasm adapter must bundle for a browser
# with no node-only imports. esbuild resolves the shim's browser exports via
# --conditions=browser; --no-nodejs-compat selects fetch loading, and the fs
# alias replaces jco's dormant Node fallback with an explicit browser error.
# The esbuild exit code is the assertion: the browser bundle cannot execute
# under node (its loader fetches the wasm shards), so no runtime step here.
component-browser-smoke: component-smoke
	npm exec -y --package=$(JCO_PKG) -- \
	    jco transpile $(COMPONENT_BUILD_DIR)/guest.component.wasm \
	    --out-dir $(JCO_GUEST_DIR)/browser --no-nodejs-compat
	cp tests/wasm_component_browser_entry.js $(JCO_GUEST_DIR)/
	npm exec -y --package=$(ESBUILD_PKG) -- esbuild $(JCO_GUEST_DIR)/wasm_component_browser_entry.js \
	    --bundle --platform=browser --format=esm --conditions=browser \
	    --alias:cwist-guest-component=$(abspath $(JCO_GUEST_DIR)/browser/guest.component.js) \
	    --alias:node:fs/promises=$(abspath tests/wasm_component_browser_fs.js) \
	    --outfile=$(JCO_GUEST_DIR)/browser_bundle.js
	@echo "component-browser-smoke: PASS (esbuild bundled the guest + adapter for a browser with no node-only imports)" 

# Execute the WASI 0.2 bundle in a real browser, including negative controls.
# Install test dependencies and Chromium first (see docs/api/wasm-component.md).
.PHONY: component-browser-test webtransport-e2e
component-browser-test: component-browser-smoke
	$(NODE) tests/browser/run.mjs --self-test

# Object Files and Target
OBJS = $(SRCS:.c=.o)
LIB_NAME = libcwist.a

# Rebuild every object when the compile flags change.  CWIST_WEBTRANSPORT adds
# and removes struct members in http3.c, so flipping it without a clean left a
# library holding objects built both ways: the layouts disagreed and the result
# was a stack smash at runtime, not a compile error.  .build-flags records the
# flags and every object depends on it, so a changed flag forces a rebuild.
.build-flags: FORCE
	@printf '%s' '$(subst ','\'',$(CFLAGS))' | cmp -s - $@ || printf '%s' '$(subst ','\'',$(CFLAGS))' > $@
.build-sqlite-flags: FORCE
	@printf '%s' 'fts5=$(CWIST_SQLITE_FTS5)' | cmp -s - $@ || printf '%s' 'fts5=$(CWIST_SQLITE_FTS5)' > $@
lib/sqlite3/sqlite3.o: .build-sqlite-flags
# Records the CMake flags of the vendored libraries, so that an archive built
# with other flags is rebuilt.
.build-vendor-flags: FORCE
	@printf '%s' '$(subst ','\'',$(VENDOR_CMAKE_FLAGS))' | cmp -s - $@ || printf '%s' '$(subst ','\'',$(VENDOR_CMAKE_FLAGS))' > $@
# Records the fat-archive toggle so flipping CWIST_FAT re-archives libcwist.a
# without forcing a recompile of unchanged objects.
.build-fat: FORCE
	@printf '%s' 'fat=$(CWIST_FAT)' | cmp -s - $@ || printf '%s' 'fat=$(CWIST_FAT)' > $@
FORCE:
.PHONY: FORCE fat-dist
LIBTTAK_DIR = lib/libttak
LIBTTAK_LIB = $(LIBTTAK_DIR)/lib/libttak.a
LIBTTAK_EXTRA_CFLAGS =
ifeq ($(UNAME_S),Darwin)
    LIBTTAK_EXTRA_CFLAGS += -D_DARWIN_C_SOURCE
endif
# libttak tunes for the build host (-march=native) by default.  CWIST_PORTABLE=1
# drops the host tuning so the archive runs on any CPU of the target
# architecture (release assets are built this way); a cross build implies it
# and also hands libttak our compiler.
ifneq ($(CROSS_COMPILE),)
CWIST_PORTABLE ?= 1
endif
CWIST_PORTABLE ?= 0
ifeq ($(CWIST_PORTABLE),1)
    LIBTTAK_MAKE_FLAGS = CC="$(CC)" AR="$(AR)" \
        PERF_STACK_FLAGS="-O3 -pipe -fomit-frame-pointer -funroll-loops \
            -fstrict-aliasing -ffunction-sections -fdata-sections \
            -fvisibility=hidden -DNDEBUG"
endif
CJSON_DIR = lib/cjson
CJSON_LIB = $(CJSON_DIR)/libcjson.a
CNATS_DIR = lib/cnats
CNATS_LIB = $(CNATS_DIR)/build/lib/libnats_static.a

# Installation Paths
#
# libcwist.a is deliberately a thin archive: it contains CWIST objects only.
# Third-party static archives are installed side-by-side in DEPSDIR so a
# packaged installation neither duplicates their objects nor hides updates to
# individual dependencies.
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
LIBDIR ?= $(PREFIX)/lib
INCLUDEDIR ?= $(PREFIX)/include
PCDIR ?= $(LIBDIR)/pkgconfig
DEPSDIR ?= $(LIBDIR)/cwist

# Release version: latest git tag without the leading 'v'.
VERSION ?= $(shell (git describe --tags --abbrev=0 2>/dev/null || git tag --sort=-v:refname -l "v[0-9]*" 2>/dev/null | head -n 1) | sed 's/^v//')
ifeq ($(strip $(VERSION)),)
VERSION = 4.7.1
endif

PC_FILE = cwist.pc
VENDOR_INCLUDEDIR ?= $(INCLUDEDIR)/cwist/vendor

INSTALL_LIBDIR = $(DESTDIR)$(LIBDIR)
INSTALL_INCLUDEDIR = $(DESTDIR)$(INCLUDEDIR)
INSTALL_DEPSDIR = $(DESTDIR)$(DEPSDIR)
INSTALL_VENDOR_INCLUDEDIR = $(DESTDIR)$(VENDOR_INCLUDEDIR)
INSTALL_PCDIR = $(DESTDIR)$(PCDIR)

EXTERNAL_LIBS = $(URIPARSER_LIB) \
                $(CJSON_LIB) \
                $(LIBTTAK_LIB) \
                $(TLS_VENDOR_LIBS)

# Feature-gated sources and their vendored archives.  When a knob is 0 the
# objects stay out of libcwist.a (and out of the fat archive) entirely; the
# app-level public functions remain as compiled-in stubs (see src/sys/app).
ifeq ($(CWIST_TLS),mbedtls)
    SRCS += src/security/tls/backend_mbedtls.c
endif
ifeq ($(CWIST_HTTP3),1)
    SRCS += src/net/http/http3.c \
            src/net/http/http3_early_dgram.c \
            src/net/http/http3_wt.c \
            src/net/http/http3_tls.c \
            src/net/http/http3_client.c
    EXTERNAL_LIBS += $(LSQUIC_LIB)
endif

ifeq ($(CWIST_WS),1)
    SRCS += src/net/websocket/websocket.c \
            src/net/websocket/websocket_async.c \
            src/net/websocket/ws_tls.c \
            src/net/websocket/ws_deflate.c \
            src/net/graphql/graphql_ws.c
endif

ifeq ($(CWIST_DB),1)
    SRCS += lib/sqlite3/sqlite3.c \
            src/core/db/db.c \
            src/core/db/pool.c \
            src/core/db/pg.c \
            src/core/db/mysql.c \
            src/core/db/nuke_db.c \
            src/core/db/migrate.c \
            src/core/orm/orm.c \
            src/core/orm/orm_socket.c \
            src/core/orm/rdbms_auto_mount.c \
            src/net/db_sync/db_sync.c \
            src/security/db_crypt/db_crypt.c
endif

ifeq ($(CWIST_NATS),1)
    SRCS += src/net/nats/cwist_nats.c
    EXTERNAL_LIBS += $(CNATS_LIB)
endif

ifeq ($(CWIST_JWT),1)
    SRCS += src/security/jwt/jwt.c
endif

ifeq ($(CWIST_WEBRTC),1)
    SRCS += src/net/webrtc/webrtc.c \
            src/net/webrtc/ice.c \
            src/net/webrtc/sdp.c \
            src/net/webrtc/dtls.c \
            src/net/webrtc/sctp.c
    EXTERNAL_LIBS += $(USRSCTP_LIB)
    LIBS += $(USRSCTP_LIB)
endif

# Attach the flag-change rebuild guard here, after every feature append above:
# make expands $(OBJS) eagerly at this line, and an attachment placed before
# the appends would cover only the core sources, leaving feature objects
# (jwt.o, http3.o, ...) stale across knob flips such as CWIST_TLS.
$(OBJS): .build-flags

# --- Fat (embedded-friendly) build options -----------------------------------
# CWIST_FAT=1 folds every vendored static archive into libcwist.a, so copying
# the single archive plus the CWIST headers onto an embedded target is enough
# to link a server app; only system libraries stay external.
# CWIST_APP_FAT=1 builds the example apps against the fat archive alone (the
# vendored archives drop off their link line); it implies CWIST_FAT=1.
ifeq ($(CWIST_APP_FAT),1)
CWIST_FAT = 1
APP_LIBS = $(filter-out $(EXTERNAL_LIBS),$(LIBS))
else
APP_LIBS = $(LIBS)
endif

# --- Build Targets ---

all: $(LIBTTAK_LIB) $(CJSON_LIB) $(URIPARSER_LIB) $(if $(filter 1,$(CWIST_DB)),$(SQLITE_DIR)/sqlite3.c) $(if $(filter 1,$(CWIST_HTTP3)),$(LSQUIC_LIB)) $(LIB_NAME)

# SQLite Download & Extraction Rule
$(SQLITE_DIR)/sqlite3.c:
	@echo "Downloading SQLite..."
	@mkdir -p $(SQLITE_DIR)
	@tmpdir="$$(mktemp -d)" || exit 1; \
	trap 'rm -rf "$$tmpdir"' EXIT; \
	if command -v curl >/dev/null 2>&1; then \
		curl -fsSL "$(SQLITE_URL)" -o "$$tmpdir/$(SQLITE_ZIP)" || exit 1; \
	elif command -v wget >/dev/null 2>&1; then \
		wget -q "$(SQLITE_URL)" -O "$$tmpdir/$(SQLITE_ZIP)" || exit 1; \
	else \
		echo "error: curl or wget is required to download $(SQLITE_ZIP)" >&2; \
		exit 1; \
	fi; \
	if command -v sha256sum >/dev/null 2>&1; then \
		printf '%s  %s\n' "$(SQLITE_SHA256)" "$$tmpdir/$(SQLITE_ZIP)" | sha256sum -c - || exit 1; \
	elif command -v shasum >/dev/null 2>&1; then \
		printf '%s  %s\n' "$(SQLITE_SHA256)" "$$tmpdir/$(SQLITE_ZIP)" | shasum -a 256 -c - || exit 1; \
	else \
		echo "error: sha256sum or shasum is required to verify $(SQLITE_ZIP)" >&2; \
		exit 1; \
	fi; \
	echo "Extracting SQLite..."; \
	unzip -q -o -j "$$tmpdir/$(SQLITE_ZIP)" -d $(SQLITE_DIR) || exit 1; \
	echo "SQLite Ready."

ifeq ($(CWIST_HTTP3),1)
# Ensure the patched lsquic source (and so its headers) exists before
# compiling objects that include lsquic.h
$(OBJS): | $(LSQUIC_SRC_STAMP)
endif

ifeq ($(CWIST_TLS),mbedtls)
# Ensure the mbedTLS submodule is checked out before compiling objects that
# include its headers (backend_mbedtls.c, jwt.c).
$(OBJS): | $(MBEDTLS_DIR)/include/mbedtls/ssl.h

$(MBEDTLS_DIR)/include/mbedtls/ssl.h:
	@if [ ! -f "$@" ]; then \
		echo "Initializing mbedtls submodule..."; \
		git submodule update --init --recursive $(MBEDTLS_DIR); \
	fi
endif

ifeq ($(CWIST_WEBRTC),1)
$(OBJS): | $(USRSCTP_DIR)/usrsctplib/usrsctp.h

$(USRSCTP_DIR)/usrsctplib/usrsctp.h:
	@if [ ! -f "$@" ]; then \
		echo "Initializing usrsctp submodule..."; \
		git submodule update --init --recursive $(USRSCTP_DIR); \
	fi

USRSCTP_REV := $(if $(wildcard $(USRSCTP_DIR)/.git),$(shell git -C $(USRSCTP_DIR) rev-parse HEAD 2>/dev/null))
USRSCTP_STAMP = $(USRSCTP_BUILD_DIR)/.usrsctp_built_$(or $(USRSCTP_REV),unversioned)

$(USRSCTP_LIB): $(USRSCTP_STAMP)

$(USRSCTP_STAMP): .build-vendor-flags
	@echo "Building usrsctp..."
	@mkdir -p $(USRSCTP_BUILD_DIR)
	cmake -S $(USRSCTP_DIR) -B $(USRSCTP_BUILD_DIR) \
		-DCMAKE_C_COMPILER=$(CC) \
		-DCMAKE_BUILD_TYPE=Release \
		-DBUILD_SHARED_LIBS=OFF \
		-Dsctp_build_programs=OFF \
		-Dsctp_build_fuzzer=OFF $(VENDOR_CMAKE_FLAGS)
	cmake --build $(USRSCTP_BUILD_DIR) --target usrsctp
	@rm -f $(USRSCTP_BUILD_DIR)/.usrsctp_built_*
	@touch $@
endif

lib/lsquic/include/lsquic.h:
	@if [ ! -f "$@" ]; then \
		echo "Initializing lsquic submodule..."; \
		git submodule update --init --recursive $(LSQUIC_DIR); \
	fi

$(LIB_NAME): .build-fat $(EXTERNAL_LIBS) $(OBJS)
	@rm -f $@
	@if [ "$(CWIST_FAT)" = "1" ]; then \
	    echo "Creating fat static library (CWIST objects + vendored archives)..."; \
	    if [ "$(UNAME_S)" = "Darwin" ]; then \
	        libtool -static -o $@ $(sort $(OBJS)) $(EXTERNAL_LIBS); \
	    else \
	        { echo "CREATE $@"; \
	          for o in $(sort $(OBJS)); do echo "ADDMOD $$o"; done; \
	          for l in $(EXTERNAL_LIBS); do echo "ADDLIB $$l"; done; \
	          echo "SAVE"; echo "END"; } | $(AR) -M && $(RANLIB) $@; \
	    fi; \
	else \
	    echo "Creating static library..."; \
	    $(AR) rcs $@ $(OBJS); \
	fi

# The embedded bundle: the selected fat archive plus every header the public
# API pulls in, laid out as the compiler expects. Copy FAT_DIST_DIR onto the
# target and build apps with -I<dir>/include <dir>/lib/<archive>.
FAT_DIST_DIR ?= dist/cwist-fat
# The bundle stages every public-API header (including sqlite3.h, kept even
# when CWIST_DB=0 trims the objects), so make sure the amalgamation download
# has happened before the copies run.
fat-dist: CWIST_FAT = 1
fat-dist: $(SQLITE_DIR)/sqlite3.c $(DISTRIBUTION_ARCHIVE)
	rm -rf $(FAT_DIST_DIR)
	mkdir -p $(FAT_DIST_DIR)/lib $(FAT_DIST_DIR)/include/cjson
	cp $(DISTRIBUTION_ARCHIVE) $(FAT_DIST_DIR)/lib/
	cp -R include/cwist $(FAT_DIST_DIR)/include/
	cp $(CJSON_DIR)/cJSON.h $(FAT_DIST_DIR)/include/cjson/
	cp -R $(LIBTTAK_DIR)/include/ttak $(FAT_DIST_DIR)/include/
	@if [ "$(CWIST_TLS)" = "mbedtls" ]; then \
	    cp -R src/security/tls/shim/openssl $(FAT_DIST_DIR)/include/; \
	    cp -R $(MBEDTLS_DIR)/include/mbedtls $(FAT_DIST_DIR)/include/; \
	    cp -R $(MBEDTLS_DIR)/include/psa $(FAT_DIST_DIR)/include/; \
	else \
	    cp -R $(BORINGSSL_DIR)/include/openssl $(FAT_DIST_DIR)/include/; \
	fi
	cp $(SQLITE_DIR)/sqlite3.h $(FAT_DIST_DIR)/include/

# --- Amalgamated single-file distribution (issue #429) ----------------------
# `make amalgamation` stages a drop-in bundle in AMALGAMATION_DIR: cwist.c
# pastes every enabled translation unit (the knob-expanded SRCS, in order)
# into one file, and include/ carries the public headers plus every vendored
# and private header they pull in, laid out so that
#   gcc -O2 -std=gnu17 -Idist/amalgamation/include -c dist/amalgamation/cwist.c
# is the whole compile line.  The trim knobs (CWIST_TINY & friends) apply
# exactly as for libcwist.a; the vendored code itself still links from its
# static archives (see fat-dist).
AMALGAMATION_DIR ?= dist/amalgamation
AMALGAMATION_DEFINES = $(filter-out -D_FORTIFY_SOURCE=%,$(filter -D%,$(DISTRIBUTION_CFLAGS)))
AMALGAMATION_KNOBS = CWIST_PLATFORM=$(CWIST_PLATFORM) CWIST_TINY=$(CWIST_TINY) CWIST_TLS=$(CWIST_TLS) \
    CWIST_HTTP3=$(CWIST_HTTP3) CWIST_WS=$(CWIST_WS) CWIST_DB=$(CWIST_DB) \
    CWIST_PG=$(CWIST_PG) CWIST_MYSQL=$(CWIST_MYSQL) CWIST_NATS=$(CWIST_NATS) CWIST_JWT=$(CWIST_JWT) \
    CWIST_WEBRTC=$(CWIST_WEBRTC) CWIST_WEBTRANSPORT=$(CWIST_WEBTRANSPORT)

# Submodule header anchors the bundle stages.  Initializing submodules is a
# no-op once they are checked out, so a clean checkout works out of the box.
ifeq ($(CWIST_TLS),mbedtls)
AMALGAMATION_TLS_ANCHOR = $(MBEDTLS_DIR)/include/mbedtls/ssl.h
AMALGAMATION_HEADER_ANCHORS = $(CJSON_DIR)/cJSON.h \
                              $(LIBTTAK_DIR)/include/ttak/mem/mem.h \
                              lib/multipart-parser-c/multipart_parser.h
else
AMALGAMATION_TLS_ANCHOR =
AMALGAMATION_HEADER_ANCHORS = $(BORINGSSL_DIR)/include/openssl/ssl.h \
                              $(CJSON_DIR)/cJSON.h \
                              $(LIBTTAK_DIR)/include/ttak/mem/mem.h \
                              lib/multipart-parser-c/multipart_parser.h
endif
ifeq ($(CWIST_NATS),1)
AMALGAMATION_HEADER_ANCHORS += $(CNATS_DIR)/src/nats.h
endif

$(AMALGAMATION_HEADER_ANCHORS):
	@if [ ! -f "$@" ]; then \
	    echo "Initializing submodules..."; \
	    git submodule update --init --recursive; \
	fi

ifeq ($(CWIST_HTTP3),1)
AMALGAMATION_ORDER_ONLY = $(LSQUIC_SRC_STAMP)
endif
ifeq ($(CWIST_WEBRTC),1)
AMALGAMATION_ORDER_ONLY += $(USRSCTP_DIR)/usrsctplib/usrsctp.h
endif

amalgamation: $(SQLITE_DIR)/sqlite3.c $(AMALGAMATION_TLS_ANCHOR) $(AMALGAMATION_HEADER_ANCHORS) | $(AMALGAMATION_ORDER_ONLY)
	python3 scripts/gen_amalgamation.py --root . --out $(AMALGAMATION_DIR) \
	    --srcs "$(DISTRIBUTION_SRCS)" \
	    --defines "$(AMALGAMATION_DEFINES)" \
	    --knobs "$(AMALGAMATION_KNOBS)" \
	    --tls "$(CWIST_TLS)"

baremetal-dist-check:
	$(MAKE) CROSS_COMPILE=$(BAREMETAL_CROSS) CWIST_PLATFORM=baremetal CWIST_TINY=1 \
	    AMALGAMATION_DIR=$(BAREMETAL_BUILD_DIR)/amalgamation \
	    FAT_DIST_DIR=$(BAREMETAL_BUILD_DIR)/fat amalgamation fat-dist
	$(BAREMETAL_CROSS)gcc $(BAREMETAL_CFLAGS) -I$(BAREMETAL_BUILD_DIR)/amalgamation/include \
	    -c $(BAREMETAL_BUILD_DIR)/amalgamation/cwist.c -o $(BAREMETAL_BUILD_DIR)/amalgamation-cwist.o
	$(BAREMETAL_CROSS)ar t $(BAREMETAL_BUILD_DIR)/fat/lib/$(BAREMETAL_ARCHIVE)

.PHONY: amalgamation baremetal-dist-check

$(LIBTTAK_LIB):
	@echo "Building libttak..."
	$(MAKE) -C $(LIBTTAK_DIR) $(LIBTTAK_MAKE_FLAGS) EXTRA_CFLAGS="$(LIBTTAK_EXTRA_CFLAGS)"

CJSON_HARDEN_CFLAGS = $(if $(filter Linux,$(UNAME_S)),-fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2,)

# Without ENABLE_LOCALES cJSON calls strtod() and sprintf() but assumes '.', so a
# program that sets a decimal comma locale prints {"x":1,5} and cannot parse 0.25.
# Depends on the Makefile so that an archive built with other flags is rebuilt.
$(CJSON_LIB): Makefile
	@echo "Building cJSON..."
	$(CC) -O3 -fPIC $(CJSON_HARDEN_CFLAGS) -DENABLE_LOCALES -I$(CJSON_DIR) -c $(CJSON_DIR)/cJSON.c -o $(CJSON_DIR)/cJSON.o
	$(AR) rcs $@ $(CJSON_DIR)/cJSON.o
	@echo "cJSON Ready."

$(URIPARSER_LIB): .build-vendor-flags
	@echo "Configuring uriparser..."
	cmake -S $(URIPARSER_DIR) -B $(URIPARSER_BUILD_DIR) -DCMAKE_C_COMPILER=$(CC) $(URIPARSER_CMAKE_FLAGS) $(VENDOR_CMAKE_FLAGS)
	@echo "Building uriparser..."
	cmake --build $(URIPARSER_BUILD_DIR) --target uriparser
	@touch $@

BORINGSSL_REV := $(if $(wildcard $(BORINGSSL_DIR)/.git),$(shell git -C $(BORINGSSL_DIR) rev-parse HEAD 2>/dev/null))
BORINGSSL_STAMP = $(BORINGSSL_BUILD_DIR)/.boringssl_built_$(or $(BORINGSSL_REV),unversioned)

$(BORINGSSL_STAMP): .build-vendor-flags
	@echo "Building BoringSSL..."
	@mkdir -p $(BORINGSSL_BUILD_DIR)
	cmake -S $(BORINGSSL_DIR) -B $(BORINGSSL_BUILD_DIR) \
		-DCMAKE_C_COMPILER=$(CC) \
		-DCMAKE_CXX_COMPILER=$(CXX) \
		-DCMAKE_BUILD_TYPE=Release $(VENDOR_CMAKE_FLAGS)
	cmake --build $(BORINGSSL_BUILD_DIR) --target ssl crypto
	@rm -f $(BORINGSSL_BUILD_DIR)/.boringssl_built*
	@touch $@

$(BORINGSSL_SSL_LIB) $(BORINGSSL_CRYPTO_LIB): $(BORINGSSL_STAMP)

# Same stamp-file pattern as BoringSSL: keyed on the pinned submodule commit
# so moving the pin forces a rebuild.  The pthread threading layer defines
# must match the CWIST objects' CFLAGS (see the CWIST_TLS block above) or the
# mbedTLS public struct layouts diverge between library and callers.
MBEDTLS_CONFIG_DEFINES = -DMBEDTLS_THREADING_C -DMBEDTLS_THREADING_PTHREAD
MBEDTLS_REV := $(if $(wildcard $(MBEDTLS_DIR)/.git),$(shell git -C $(MBEDTLS_DIR) rev-parse HEAD 2>/dev/null))
MBEDTLS_STAMP = $(MBEDTLS_BUILD_DIR)/.mbedtls_built_$(or $(MBEDTLS_REV),unversioned)

$(MBEDTLS_TLS_LIB) $(MBEDTLS_X509_LIB) $(MBEDTLS_CRYPTO_LIB): $(MBEDTLS_STAMP)

$(MBEDTLS_STAMP): .build-vendor-flags
	@echo "Building mbedTLS..."
	@mkdir -p $(MBEDTLS_BUILD_DIR)
	cmake -S $(MBEDTLS_DIR) -B $(MBEDTLS_BUILD_DIR) \
		-DCMAKE_C_COMPILER=$(CC) \
		-DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_C_FLAGS="$(MBEDTLS_CONFIG_DEFINES)" \
		-DBUILD_SHARED_LIBS=OFF \
		-DENABLE_TESTING=OFF \
		-DENABLE_PROGRAMS=OFF $(VENDOR_CMAKE_FLAGS)
	cmake --build $(MBEDTLS_BUILD_DIR) --target mbedtls mbedx509 mbedcrypto
	@rm -f $(MBEDTLS_BUILD_DIR)/.mbedtls_built_*
	@touch $@

# The archive must follow the pinned lsquic commit, not just exist: lsquic's
# public structs (e.g. struct lsquic_stream_if) change layout between
# revisions, and an archive left over from a previous pin, linked against
# the current headers, reads callbacks from the wrong offsets (the HTTP/3
# thread then jumps to garbage when a peer closes a connection). The stamps
# are keyed on the submodule commit and on the patch set, so moving the pin
# or changing a patch re-exports the source and rebuilds the archive.
# (LSQUIC_KEY and the stamp names are set next to LSQUIC_DIR above.)

# Export lib/lsquic (with its nested submodules, without .git) into a fresh
# $(LSQUIC_SRC_DIR) and apply patches/lsquic/*.patch in order.  The copy is
# recreated from scratch whenever the key changes, so applying is
# idempotent.  A patch that does not apply stops the build.
$(LSQUIC_SRC_STAMP): $(LSQUIC_PATCHES) | lib/lsquic/include/lsquic.h
	@echo "Preparing lsquic source in $(LSQUIC_SRC_DIR) ($(words $(LSQUIC_PATCHES)) patches)..."
	@rm -rf $(LSQUIC_SRC_DIR) $(LSQUIC_SRC_DIR).tmp
	@mkdir -p $(LSQUIC_SRC_DIR).tmp
	@(cd $(LSQUIC_DIR) && tar cf - --exclude=.git --exclude=./build .) \
	    | (cd $(LSQUIC_SRC_DIR).tmp && tar xf -)
	@set -e; for p in $(abspath $(LSQUIC_PATCHES)); do \
	    echo "  applying $${p##*/}"; \
	    if ! (cd $(LSQUIC_SRC_DIR).tmp && \
	          export GIT_CEILING_DIRECTORIES="$(abspath $(LSQUIC_WORK_DIR))" && \
	          if command -v git >/dev/null 2>&1; then \
	              git apply --check "$$p" && git apply "$$p"; \
	          else \
	              patch -p1 -N -s --dry-run < "$$p" && patch -p1 -N -s < "$$p"; \
	          fi); then \
	        echo "error: $$p does not apply to $(LSQUIC_DIR) at $(or $(LSQUIC_REV),the bundled source)." >&2; \
	        echo "error: refresh the patch for the new pin, or delete it if upstream now has the fix (see patches/README.md)." >&2; \
	        rm -rf $(LSQUIC_SRC_DIR).tmp; \
	        exit 1; \
	    fi; \
	done
	@mv $(LSQUIC_SRC_DIR).tmp $(LSQUIC_SRC_DIR)
	@touch $@

$(LSQUIC_LIB): $(LSQUIC_STAMP)

$(LSQUIC_STAMP): .build-vendor-flags $(LSQUIC_SRC_STAMP) $(BORINGSSL_SSL_LIB) $(BORINGSSL_CRYPTO_LIB)
	@echo "Building lsquic..."
	@rm -rf $(LSQUIC_BUILD_DIR)
	@mkdir -p $(LSQUIC_BUILD_DIR)
	cmake -S $(LSQUIC_SRC_DIR) -B $(LSQUIC_BUILD_DIR) \
		-DCMAKE_C_COMPILER=$(CC) \
		-DCMAKE_BUILD_TYPE=Release \
		-DCMAKE_C_FLAGS="-Wno-unused-function" \
		-DBORINGSSL_DIR=$(abspath $(BORINGSSL_DIR)) \
		-DBORINGSSL_LIB_ssl=$(abspath $(BORINGSSL_SSL_LIB)) \
		-DBORINGSSL_LIB_crypto=$(abspath $(BORINGSSL_CRYPTO_LIB)) \
		-DBORINGSSL_INCLUDE=$(abspath $(BORINGSSL_DIR)/include) \
		-DLSQUIC_WEBTRANSPORT=ON \
		-DBUILD_SHARED_LIBS=OFF $(VENDOR_CMAKE_FLAGS)
	cmake --build $(LSQUIC_BUILD_DIR) --target lsquic
	@rm -f $(LSQUIC_BUILD_DIR)/.lsquic_built_*
	@touch $@

$(CNATS_LIB): .build-vendor-flags
	@echo "Building cnats..."
	@mkdir -p $(CNATS_DIR)/build
	cmake -S $(CNATS_DIR) -B $(CNATS_DIR)/build \
		-DCMAKE_C_COMPILER=$(CC) \
		-DCMAKE_BUILD_TYPE=Release \
		-DBUILD_SHARED_LIBS=OFF \
		-DNATS_BUILD_WITH_TLS=OFF \
		-DNATS_BUILD_STREAMING=OFF $(VENDOR_CMAKE_FLAGS)
	cmake --build $(CNATS_DIR)/build --target nats_static
	@touch $@

# --- Test Targets ---

TEST_TARGETS = test_worker_affinity \
               test_logger_config \
               test_log_async \
               test_protobuf \
               test_core_utils \
               test_template \
               test_config \
               test_simd_parser \
               test_simd_checkasm \
               test_orm \
               test_app_resource_limits \
               test_app_named_routes_and_error_handler \
               test_app_route_helpers \
               test_regression_batch \
               test_file_confine \
               test_redis_protocol \
               test_sctp_dcep \
               test_multipart_overflow \
               test_classic_pool_scaling \
               test_reactor_wake \
               test_reactor_cq_grace \
               test_reactor_timer \
               test_reactor_deferred_submit \
               test_rx_epoll \
               test_rx_pbuf \
               test_reactor_accept \
               test_reactor_drain_chunk \
               test_latency_probe \
               test_sstring \
               test_abi_layout \
               test_seq \
               test_seq_auth \
               test_sha256 \
               test_baremetal_port \
               test_lwip_adapter \
               test_lwip_tls \
               test_error \
               test_inline_exports \
               test_arena \
               test_baremetal_arena \
               test_wasm_stream \
               test_stream_producer \
               test_stream_socket \
               test_healthz \
               test_json_builder \
               test_flash \
               test_middleware_jwt \
               test_sse \
               test_graphql \
               test_graphql_subscriptions \
               test_graphql_ws_full_gc \
               test_core_hardening \
               test_https_full_gc \
               test_cwist \
               test_html_builder \
               test_html_component \
               test_html_response \
               test_bdr_privacy \
               test_bdr_learn \
               test_latin_square \
               test_assets \
               test_html_parity \
               test_http2_flow_control \
               test_quic_flow_control \
               test_idle_reaper \
               test_linux_writer_fast \
               test_orm_socket \
               test_orm_socket_sigpipe \
               test_webtransport \
               test_webtransport_client_api \
               test_http \
               test_http_uring_hammer \
               test_http_stringify \
               test_query \
               test_siphash \
               test_mux \
               test_mux_param \
               test_rdbms_auto_mount \
               stress_test \
               test_cors \
               test_websocket \
               test_websocket_async \
               test_websocket_app_modes \
               test_livemsg \
               test_livemsg_webrtc \
               test_webrtc \
               test_jwt \
               test_jwt_asym \
               test_migrate \
               test_json_heal \
               test_https \
               test_https_refresh \
               test_tls_hot_reload \
               test_https_park \
               test_https_reactor \
               test_https_reactor_full_gc \
               test_https_h2_fairness \
               test_https_park_full_gc \
               test_https_pool_queue \
               test_https_metrics \
               test_http2 \
               test_http2_prebuffer \
               test_http2_lifecycle \
               test_http2_dispatch \
               test_http2_holds \
               test_http2_h2c_pool \
               test_http3 \
               test_http3_defer \
               test_http3_app_request \
               test_http3_request_stream \
               test_http3_client_datagram \
               test_http3_datagram_channel \
               test_http3_client_latency \
               test_http3_version_rollback \
               test_shutdown \
               test_listen_signal_restore \
               test_listen_ex \
               test_idle_reap \
               test_worker_master_death \
               test_https_stalled_peer \
               test_socket_handoff \
               test_classic_shutdown \
               test_compress \
               test_compress_backends \
               test_builtin_mw_deferred \
               test_log \
               test_nuke_missing_user \
               test_bind \
               test_bind_write_error_response \
               test_metrics \
               test_metrics_workers \
               test_rate_limit_workers \
               test_access_log \
               test_rate_limit \
               test_rate_limit_redis \
               test_redis_timeout \
               test_redis_frame \
               test_cache \
               test_bdr \
               test_bdr_cache \
               test_secure_headers \
               test_profile \
               test_http_chunked \
               test_http_chunked_alloc_failure \
               test_http_client \
               test_static_and_range \
               test_static_disk \
               test_session \
               test_csrf \
               test_cookie \
               test_waf \
               test_db_pool \
               test_db_memory \
               test_db_sync \
               test_db_sync_deadline \
               test_pg \
               test_mysql \
               test_sqlite_fts5 \
               test_redis \
               test_scheduler \
               test_async_defer \
               test_proxy \
               test_proxy_transport \
               test_async_after_shutdown \
               test_async_listener_rearm \
               test_async_file_park \
               test_http_fairness \
               test_http_pipeline \
               test_test_client \
               test_openapi \
               test_otel \
               test_multiport \
               test_route_ctx \
               test_binding_api \
               test_binding_api_ext \
               test_middleware_ctx \
               test_builtin_mw_chain \
               test_grpc \
               test_grpc_append_error \
               test_grpc_route_alloc \
               test_grpc_health_alloc \
               test_grpc_stream \
               test_grpc_client \
               test_grpc_client_headers \
               test_grpc_client_padding \
               test_grpc_client_frame_limit \
               test_grpc_client_settings_ack \
               test_grpc_client_windows \
               test_grpc_channel \
               test_dispatch_memory \
               test_durable_queue \
               test_gc_ebr_release \
               test_full_gc_toggle_hardening \
               test_conn_registry \
               test_gc_job_handoff \
               test_full_gc_sweep \
               test_full_gc_tracking \
               test_io_queue_full_gc \
               test_io_queue_stop \
               test_full_gc_ownership_handoff \
               test_defer_free \
               test_malloc_intercept \
               test_proto_gen \
               test_proto_desc \
               test_css_composer \
               test_multipart \
               test_http_wave5 \
               test_tls_chain_ssrf \
               test_api_coverage_burn

FUZZ_TARGETS = fuzz_seq fuzz_http1 fuzz_http2 fuzz_http3 fuzz_websocket fuzz_proxy

.PHONY: all test tsan-test $(TEST_TARGETS) fuzz $(FUZZ_TARGETS) install uninstall dist clean rebuild examples clean-examples micro-examples examples-check wasm-abi-layout wasm-sw-example wasm-sw-smoke wasm-sw-browser-test wasm-dist wasip2-smoke clean-wasip2 baremetal baremetal-smoke baremetal-size-gate clean-baremetal wit-check jco-transpile wit-bindings component-guest component-smoke clean-component api-baseline api-check env-check docs-check

# Regenerate docs/api/v4.0-api-baseline.txt (the recorded v4.0 public API
# symbol surface). See CONTRIBUTING.md "Releases and patch releases".
api-baseline:
	./scripts/ci/api-baseline.sh

# CI gate: the public headers must match the committed baseline, and once the
# LTS tag v4 exists nothing it guarantees may be removed or changed.
api-check:
	python3 scripts/ci/check_api_baseline.py

# CI gate: every CWIST_* variable src/ reads is documented in
# docs/runtime-config.md (and its Korean mirror); see that page for statuses.
env-check:
	python3 scripts/ci/check_env_knobs.py

# CI gate: every page under docs/ has a Korean edition with the same
# structure, and the Korean pages contain no em dash or emoji; see
# docs/maintaining.md "Docs language".
docs-check:
	python3 scripts/ci/check_docs_ko_parity.py

# Run with e.g. `make fuzz FUZZ_RUNS=100000` or `make fuzz_http1 FUZZ_RUNS=50000`.
# These targets use a dedicated clang/libFuzzer toolchain and are not part of
# `make test`. On Linux, FUZZ_SYSINC skips /usr/local/include so a stale
# portable stdatomic.h never shadows Clang's native C11 <stdatomic.h>.
FUZZ_RUNS ?= 10000
FUZZ_SYSINC = $(if $(filter Linux,$(UNAME_S)),-nostdinc -isystem $(shell $(FUZZ_CC) -print-resource-dir)/include -isystem /usr/include/$(shell $(FUZZ_CC) -dumpmachine) -isystem /usr/include)
FUZZ_FEATURE_DEFINES = $(filter -D%,$(CFLAGS))
FUZZ_CFLAGS = $(FUZZ_SYSINC) $(INCLUDE_PATHS) $(COMMON_DEFINES) $(FUZZ_FEATURE_DEFINES) -std=c17 -g -O1 -fsanitize=fuzzer,address,undefined

fuzz: $(FUZZ_TARGETS)

fuzz_seq: $(LIB_NAME) tests/fuzz_seq.c src/core/seq/seq.c src/core/seq/seq_auth.c src/core/mem/alloc.c
	$(FUZZ_CC) $(FUZZ_CFLAGS) -o $@ tests/fuzz_seq.c \
		src/core/seq/seq.c src/core/seq/seq_auth.c src/core/mem/alloc.c \
		$(LIB_NAME) $(LIBS)
	./$@ -runs=$(FUZZ_RUNS)

fuzz_http1: $(LIB_NAME) tests/fuzz_http1.c src/net/http/http.c src/net/http/http_pool.c src/net/http/http_async.c src/net/http/http_parse.c src/net/http/query.c src/net/http/cookie.c src/net/http/multipart.c src/core/sstring/sstring.c src/core/mem/alloc.c
	$(FUZZ_CC) $(FUZZ_CFLAGS) -o $@ tests/fuzz_http1.c \
		src/net/http/http.c src/net/http/http_pool.c src/net/http/http_async.c src/net/http/http_parse.c src/net/http/query.c src/net/http/cookie.c \
		src/net/http/multipart.c lib/multipart-parser-c/multipart_parser.c \
		src/core/sstring/sstring.c src/core/mem/alloc.c \
		$(LIB_NAME) $(LIBS)
	./$@ -runs=$(FUZZ_RUNS)

fuzz_http2: $(LIB_NAME) tests/fuzz_http2.c src/net/http/http2.c src/net/http/http2_internal.h src/net/http/http2_hpack.c src/net/http/http2_async.c src/net/http/http2_frames.c src/net/http/http.c src/net/http/http_pool.c src/net/http/http_async.c src/net/http/http_parse.c src/core/sstring/sstring.c src/core/mem/alloc.c
	$(FUZZ_CC) $(FUZZ_CFLAGS) -o $@ tests/fuzz_http2.c \
		src/net/http/http.c src/net/http/http_pool.c src/net/http/http_async.c src/net/http/http_parse.c src/core/sstring/sstring.c src/core/mem/alloc.c \
		$(LIB_NAME) $(LIBS)
	./$@ -runs=$(FUZZ_RUNS)

ifeq ($(CWIST_HTTP3),1)
fuzz_http3: $(LIB_NAME) tests/fuzz_http3.c src/net/http/http3.c src/net/http/http3_internal.h src/net/http/http3_early_dgram.c src/net/http/http3_wt.c src/net/http/http3_tls.c src/net/http/http.c src/net/http/http_pool.c src/net/http/http_async.c src/net/http/http_parse.c src/core/sstring/sstring.c src/core/mem/alloc.c
	$(FUZZ_CC) $(FUZZ_CFLAGS) -o $@ tests/fuzz_http3.c \
		src/net/http/http.c src/net/http/http_pool.c src/net/http/http_async.c src/net/http/http_parse.c src/core/sstring/sstring.c src/core/mem/alloc.c \
		$(LIB_NAME) $(LIBS)
	./$@ -runs=$(FUZZ_RUNS)
else
fuzz_http3:
	@echo "CWIST_HTTP3=0: skipping $@"
endif

ifeq ($(CWIST_WS),1)
fuzz_websocket: $(LIB_NAME) tests/fuzz_websocket.c src/net/websocket/websocket_async.c src/net/websocket/websocket.c src/net/websocket/ws_utils.c src/net/http/http.c src/net/http/http_pool.c src/net/http/http_async.c src/net/http/http_parse.c src/core/sstring/sstring.c src/core/mem/alloc.c
	$(FUZZ_CC) $(FUZZ_CFLAGS) -o $@ tests/fuzz_websocket.c \
		src/net/websocket/websocket.c src/net/websocket/ws_utils.c \
		src/net/http/http.c src/net/http/http_pool.c src/net/http/http_async.c src/net/http/http_parse.c src/core/sstring/sstring.c src/core/mem/alloc.c \
		$(LIB_NAME) $(LIBS)
	./$@ -runs=$(FUZZ_RUNS)
else
fuzz_websocket:
	@echo "CWIST_WS=0: skipping $@"
endif

fuzz_proxy: $(LIB_NAME) tests/fuzz_proxy.c src/net/proxy/proxy.c src/net/http/http.c src/net/http/http_pool.c src/net/http/http_async.c src/net/http/http_parse.c src/core/sstring/sstring.c src/core/mem/alloc.c
	$(FUZZ_CC) $(FUZZ_CFLAGS) -o $@ tests/fuzz_proxy.c \
		src/net/http/http.c src/net/http/http_pool.c src/net/http/http_async.c src/net/http/http_parse.c src/core/sstring/sstring.c src/core/mem/alloc.c \
		$(LIB_NAME) $(LIBS)
	./$@ -runs=$(FUZZ_RUNS)

bench_security_pool: $(LIB_NAME) tests/bench_security_pool.c
	$(CC) $(CFLAGS) -o bench_security_pool tests/bench_security_pool.c $(LIB_NAME) $(LIBS)
	./bench_security_pool

# WebRTC DataChannel end-to-end test (see the test_webrtc rule below).
test: $(TEST_TARGETS)

# ThreadSanitizer run used by .github/workflows/tsan.yml: every test target
# except the ones below, each with the reason it cannot run cleanly under
# TSan yet. Build and run with SANITIZE=thread. Shrink this list as the
# open reports are fixed (tracked in issue #351).
TSAN_EXCLUDE = \
	stress_test \
	test_gc_ebr_release test_io_queue_full_gc \
	test_webrtc
# - stress_test: cwist_app_listen() forks prefork workers after the master
#   has started threads; TSan does not support starting threads after a
#   multi-threaded fork, so the workers die and ab intermittently sees
#   connection resets (run 38108375276).
# - test_gc_ebr_release, test_io_queue_full_gc: exercise epoch-based
#   reclamation, whose reader protection (ttak_epoch_enter/exit) and
#   lock-free retire lists TSan cannot model; intermittent reports in
#   ttak_epoch_reclaim().
# - test_webrtc: intermittent report of the reactor freeing a message that
#   another thread queued through conn->inbox (acq_rel CAS, then acq_rel
#   exchange); not explained yet, under investigation in #351.
TSAN_TEST_TARGETS = $(filter-out $(TSAN_EXCLUDE),$(TEST_TARGETS))

tsan-test: $(TSAN_TEST_TARGETS)

# HTTPS server for scripts/ci/rss_gate.sh (runs until SIGTERM; not a test).
rss_gate_server: $(LIB_NAME) tests/rss_gate_server.c
	$(CC) $(CFLAGS) -o $@ tests/rss_gate_server.c $(LIB_NAME) $(LIBS)

zero_alloc_server: $(LIB_NAME) tests/zero_alloc_server.c
	$(CC) $(CFLAGS) -o $@ tests/zero_alloc_server.c $(LIB_NAME) $(LIBS)

zero_alloc_shim.so: tests/zero_alloc_counter.c
	$(CC) -O2 -fPIC -shared -o $@ tests/zero_alloc_counter.c

# HTTPS C100k load client for scripts/ci/c100k_https.sh (needs a running
# server; not a test). Plain OpenSSL + epoll, no libcwist.
c100k_https_client: tests/c100k_https_client.c
	$(CC) -O2 -Wall -Wextra -std=gnu17 -o $@ tests/c100k_https_client.c -lssl -lcrypto -lpthread

src/sys/app/app.o: src/sys/app/worker_affinity.h

test_worker_affinity: tests/test_worker_affinity.c src/sys/app/worker_affinity.h
	$(CC) $(CFLAGS) -Isrc/sys/app -o $@ tests/test_worker_affinity.c
	./$@

test_app_resource_limits: $(LIB_NAME) tests/test_app_resource_limits.c src/sys/app/app.c src/sys/app/app_internal.h src/sys/app/app_static_mem.c src/sys/app/app_routes.c src/sys/app/app_multiport.c src/sys/app/worker_affinity.h
	$(CC) $(CFLAGS) -o $@ tests/test_app_resource_limits.c $(LIB_NAME) $(LIBS)
	./$@

test_app_named_routes_and_error_handler: $(LIB_NAME) tests/test_app_named_routes_and_error_handler.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_sstring_assign) -o $@ tests/test_app_named_routes_and_error_handler.c $(LIB_NAME) $(LIBS)
	./$@

test_app_route_helpers: $(LIB_NAME) tests/test_app_route_helpers.c
	$(CC) $(CFLAGS) -o $@ tests/test_app_route_helpers.c $(LIB_NAME) $(LIBS)
	./$@

test_regression_batch: $(LIB_NAME) tests/test_regression_batch.c
	$(CC) $(CFLAGS) -o $@ tests/test_regression_batch.c $(LIB_NAME) $(LIBS)
	./$@

test_file_confine: $(LIB_NAME) tests/test_file_confine.c
	$(CC) $(CFLAGS) -o $@ tests/test_file_confine.c $(LIB_NAME) $(LIBS)
	./$@

test_redis_protocol: $(LIB_NAME) tests/test_redis_protocol.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_sstring_append) -o $@ tests/test_redis_protocol.c $(LIB_NAME) $(LIBS)
	./$@

test_sctp_dcep: $(LIB_NAME) tests/test_sctp_dcep.c
	$(CC) $(CFLAGS) -o $@ tests/test_sctp_dcep.c $(LIB_NAME) $(LIBS)
	./$@

test_multipart_overflow: $(LIB_NAME) tests/test_multipart_overflow.c
	$(CC) $(CFLAGS) -o $@ tests/test_multipart_overflow.c $(LIB_NAME) $(LIBS)
	./$@

test_classic_pool_scaling: $(LIB_NAME) tests/test_classic_pool_scaling.c src/net/http/http.c src/net/http/http_internal.h src/net/http/http_pool.c src/net/http/http_async.c src/net/http/http_parse.c
	$(CC) $(CFLAGS) -o $@ tests/test_classic_pool_scaling.c $(LIB_NAME) $(LIBS)
	./$@ burst
	./$@ multi
	./$@ cap
	./$@ failure

# Kernel/queue contract test: use the real reactor with a test-only allocator,
# without pulling HTTP/TLS or libttak runtime state into the wake-up schedule.
test_reactor_wake: tests/test_reactor_wake.c src/sys/io/reactor.c
	$(CC) $(CFLAGS) -o $@ tests/test_reactor_wake.c -pthread
	./$@

# Parked re-arms reach the kernel before the CQ grace spin (#1643).
test_reactor_cq_grace: tests/test_reactor_cq_grace.c src/sys/io/reactor.c
	$(CC) $(CFLAGS) -o $@ tests/test_reactor_cq_grace.c -pthread
	./$@

# Reactor one-shot timers, on the default backend and on forced epoll.
test_reactor_timer: tests/test_reactor_timer.c src/sys/io/reactor.c
	$(CC) $(CFLAGS) -o $@ tests/test_reactor_timer.c -pthread
	./$@
ifeq ($(UNAME_S),Linux)
	CWIST_REACTOR_BACKEND=epoll ./$@
endif

# Deferred SQE submit failure (issue #1524): failing io_uring_enter must not
# close the owner's fd; the SQE is retried on the next round.
test_reactor_deferred_submit: tests/test_reactor_deferred_submit.c src/sys/io/reactor.c
	$(CC) $(CFLAGS) -o $@ tests/test_reactor_deferred_submit.c -pthread
	./$@

# RX-epoll receive path (reactor_rx.h) on a forced epoll reactor.
test_rx_epoll: tests/test_rx_epoll.c src/sys/io/reactor.c src/sys/io/reactor_rx.h
	$(CC) $(CFLAGS) -o $@ tests/test_rx_epoll.c -pthread
	./$@

test_rx_pbuf: tests/test_rx_pbuf.c src/sys/io/reactor.c src/sys/io/reactor_rx.h
	$(CC) $(CFLAGS) -o $@ tests/test_rx_pbuf.c -pthread
	./$@

# Multishot-accept contract test (issue #406): functional run on the default
# backend, the knob-off arm refusal, and the forced-epoll fallback.
test_reactor_accept: tests/test_reactor_accept.c src/sys/io/reactor.c src/sys/io/reactor_rx.h
	$(CC) $(CFLAGS) -o $@ tests/test_reactor_accept.c -pthread
	./$@
	./$@ off
ifeq ($(UNAME_S),Linux)
	CWIST_REACTOR_BACKEND=epoll ./$@
endif

# Cooperative-queuing correctness test (issue #25): CWIST_REACTOR_DRAIN_CHUNK
# interleaves foreign-thread post draining into a big CQE batch instead of
# only at the batch's end. See tests/bench_cooperative_queuing.c for the
# full before/after latency measurement.
test_reactor_drain_chunk: tests/test_reactor_drain_chunk.c src/sys/io/reactor.c
	$(CC) $(CFLAGS) -o $@ tests/test_reactor_drain_chunk.c -pthread
	./$@

# Latency probe test (issue #166): run twice per build, with the probe
# enabled (recorder must accumulate samples) and disabled (recorder must
# stay at zero). CWIST_LATENCY_PROBE must be set before reactor creation.
test_latency_probe: tests/test_latency_probe.c src/sys/io/reactor.c
	$(CC) $(CFLAGS) -o $@ tests/test_latency_probe.c -pthread
	CWIST_LATENCY_PROBE=1 ./$@
	./$@

bench_cooperative_queuing: tests/bench_cooperative_queuing.c src/sys/io/reactor.c
	$(CC) $(CFLAGS) -o $@ tests/bench_cooperative_queuing.c -pthread

# Epoll-backend twin of bench_cooperative_queuing: same measurement, but the
# binary bakes in CWIST_REACTOR_BACKEND=epoll (via -DCWIST_BENCH_EPOLL) so
# the backend is deterministic regardless of the surrounding environment.
bench_cooperative_queuing_epoll: tests/bench_cooperative_queuing.c src/sys/io/reactor.c
	$(CC) $(CFLAGS) -DCWIST_BENCH_EPOLL -o $@ tests/bench_cooperative_queuing.c -pthread

ifeq ($(CWIST_DB),1)
test_orm: $(LIB_NAME) tests/test_orm.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,recv) $(call wrap_flag,cwist_alloc) $(call wrap_flag,cJSON_PrintUnformatted) -o test_orm tests/test_orm.c $(LIB_NAME) $(LIBS)
	./test_orm
else
# CWIST_DB=0: the module and its test are compiled out.
test_orm:
	@echo "CWIST_DB=0: skipping $@"
endif

test_core_utils: $(LIB_NAME) tests/test_core_utils.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_alloc) -o test_core_utils tests/test_core_utils.c $(LIB_NAME) $(LIBS)
	./test_core_utils

test_template: $(LIB_NAME) tests/test_template.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_alloc) -o test_template tests/test_template.c $(LIB_NAME) $(LIBS)
	./test_template

test_config: $(LIB_NAME) tests/test_config.c
	$(CC) $(CFLAGS) -o test_config tests/test_config.c $(LIB_NAME) $(LIBS)
	./test_config

test_simd_parser: $(LIB_NAME) tests/test_simd_parser.c
	$(CC) $(CFLAGS) -o test_simd_parser tests/test_simd_parser.c $(LIB_NAME) $(LIBS)
	./test_simd_parser

test_simd_checkasm: $(LIB_NAME) tests/test_simd_checkasm.c
	$(CC) $(CFLAGS) -o test_simd_checkasm tests/test_simd_checkasm.c $(LIB_NAME) $(LIBS)
	./test_simd_checkasm

test_protobuf: $(LIB_NAME) tests/test_protobuf.c
	$(CC) $(CFLAGS) -o test_protobuf tests/test_protobuf.c $(LIB_NAME) $(LIBS)
	./test_protobuf

test_logger_config: $(LIB_NAME) tests/test_logger_config.c
	$(CC) $(CFLAGS) -o test_logger_config tests/test_logger_config.c $(LIB_NAME) $(LIBS)
	./test_logger_config

test_log_async: $(LIB_NAME) tests/test_log_async.c
	$(CC) $(CFLAGS) -o test_log_async tests/test_log_async.c $(LIB_NAME) $(LIBS)
	./test_log_async

test_sstring: $(LIB_NAME) tests/test_sstring.c
	$(CC) $(CFLAGS) -o test_sstring tests/test_sstring.c $(LIB_NAME) $(LIBS)
	./test_sstring

# Struct layout contract for bindings (tests/abi_layout.h). The checks are
# compile-time; the binary prints the layout and compares the legacy-header
# view. It needs no library code, only the headers $(LIB_NAME) prepares.
ABI_LAYOUT_SRCS = tests/test_abi_layout.c tests/abi_layout_legacy.c
test_abi_layout: $(LIB_NAME) $(ABI_LAYOUT_SRCS) tests/abi_layout.h
	$(CC) $(CFLAGS) -o test_abi_layout $(ABI_LAYOUT_SRCS)
	./test_abi_layout

test_seq: $(LIB_NAME) tests/test_seq.c
	$(CC) $(CFLAGS) -o test_seq tests/test_seq.c $(LIB_NAME) $(LIBS)
	./test_seq

test_seq_auth: $(LIB_NAME) tests/test_seq_auth.c
	$(CC) $(CFLAGS) -o test_seq_auth tests/test_seq_auth.c $(LIB_NAME) $(LIBS)
	./test_seq_auth

test_sha256: tests/test_sha256.c include/cwist/core/crypto/sha256.h
	$(CC) $(CFLAGS) -o $@ tests/test_sha256.c
	./$@

# lwIP adapter (src/sys/port/lwip.c) on the host: the vendored lwIP core in
# NO_SYS mode with tests/lwip/lwipopts.h, client and server over loopback.
test_lwip_adapter: $(LIB_NAME) tests/test_lwip_adapter.c src/sys/port/lwip.c include/cwist/sys/port/lwip.h \
	    tests/lwip/loop_client.c tests/lwip/loop_client.h tests/lwip/lwipopts.h tests/lwip/arch/cc.h
	$(CC) $(CFLAGS) $(LWIP_TEST_INCLUDES) -o $@ tests/test_lwip_adapter.c src/sys/port/lwip.c \
	    tests/lwip/loop_client.c $(LWIP_CORE_SRCS) $(LIB_NAME) $(LIBS)
	./$@

# HTTPS through the lwIP adapter (CWIST_LWIP_TLS) on the host. Under
# CWIST_TLS=mbedtls libcwist already links the vendored mbedTLS (default
# config), so the test uses that copy instead of a second one.
ifeq ($(CWIST_TLS),mbedtls)
LWIP_TLS_TEST_MBEDTLS_CFLAGS =
LWIP_TLS_TEST_MBEDTLS_LIB =
else
LWIP_TLS_TEST_MBEDTLS_CFLAGS = $(MBEDTLS_TEST_CFLAGS)
LWIP_TLS_TEST_MBEDTLS_LIB = $(MBEDTLS_TEST_HOST_LIB)
endif
test_lwip_tls: $(LIB_NAME) $(LWIP_TLS_TEST_MBEDTLS_LIB) tests/test_lwip_tls.c src/sys/port/lwip.c \
	    include/cwist/sys/port/lwip.h tests/lwip/loop_client.c tests/lwip/tls_client.c tests/lwip/tls_client.h tests/lwip/test_tls_cert.h
	$(CC) $(CFLAGS) $(LWIP_TEST_INCLUDES) $(LWIP_TLS_TEST_MBEDTLS_CFLAGS) -DCWIST_LWIP_TLS -o $@ \
	    tests/test_lwip_tls.c src/sys/port/lwip.c tests/lwip/loop_client.c tests/lwip/tls_client.c $(LWIP_CORE_SRCS) \
	    $(LWIP_TLS_TEST_MBEDTLS_LIB) $(LIB_NAME) $(LIBS)
	./$@

# Bare-metal port layer on the host: siphash.c and baremetal_time.c built as
# CWIST_BAREMETAL (no libcwist.a), with baremetal_time.c's libc names renamed
# so they do not collide with the host's.
BAREMETAL_PORT_TEST_RENAMES = -Dclock_gettime=cwist_bm_clock_gettime \
	-Dnanosleep=cwist_bm_nanosleep -Dtimegm=cwist_bm_timegm
test_baremetal_port: tests/test_baremetal_port.c src/core/siphash/siphash.c src/sys/port/baremetal_time.c include/cwist/sys/port.h
	$(CC) -std=c17 -Wall -Wextra -g -I./include $(COMMON_DEFINES) -DCWIST_BAREMETAL -c -o $@.siphash.o src/core/siphash/siphash.c
	$(CC) -std=c17 -Wall -Wextra -g -I./include $(COMMON_DEFINES) -DCWIST_BAREMETAL $(BAREMETAL_PORT_TEST_RENAMES) \
	    -c -o $@.time.o src/sys/port/baremetal_time.c
	$(CC) -std=c17 -Wall -Wextra -g -I./include $(COMMON_DEFINES) -o $@ tests/test_baremetal_port.c \
	    $@.siphash.o $@.time.o
	rm -f $@.siphash.o $@.time.o
	./$@

test_error: $(LIB_NAME) tests/test_error.c
	$(CC) $(CFLAGS) -o test_error tests/test_error.c $(LIB_NAME) $(LIBS)
	./test_error

# Out-of-line wrappers for public static inline helpers: same results as the
# inline versions, and defined global symbols in the archive and in a program
# linked against it (what a binding generated from the headers links to).
INLINE_EXPORT_SYMBOLS = cwist_error_is_ok_extern cwist_endpoint_has_extern
test_inline_exports: $(LIB_NAME) tests/test_inline_exports.c
	$(CC) $(CFLAGS) -rdynamic -o test_inline_exports tests/test_inline_exports.c $(LIB_NAME) $(LIBS)
	./test_inline_exports
	@for sym in $(INLINE_EXPORT_SYMBOLS); do \
		for obj in $(LIB_NAME) test_inline_exports; do \
			nm -g $$obj 2>/dev/null | grep -Eq " T _?$$sym$$" || \
				{ echo "FAIL: $$sym is not a defined global symbol in $$obj"; exit 1; }; \
		done; \
		echo "Passed $$sym is a defined global symbol in $(LIB_NAME) and test_inline_exports"; \
	done

test_arena: $(LIB_NAME) tests/test_arena.c
	$(CC) $(CFLAGS) -o test_arena tests/test_arena.c $(LIB_NAME) $(LIBS)
	./test_arena

test_baremetal_arena: tests/test_baremetal_arena.c src/core/mem/arena.c
	$(CC) -std=c17 -Wall -Wextra -I./include -DCWIST_BAREMETAL \
	    -DCWIST_ARENA_DEFAULT_GENERATION_BYTES=64 -o $@ $^
	./$@

test_healthz: $(LIB_NAME) tests/test_healthz.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_alloc) $(call wrap_flag,cwist_sstring_assign) -o test_healthz tests/test_healthz.c $(LIB_NAME) $(LIBS)
	./test_healthz

test_wasm_stream: $(LIB_NAME) tests/test_wasm_stream.c
	$(CC) $(CFLAGS) -o test_wasm_stream tests/test_wasm_stream.c $(LIB_NAME) $(LIBS)
	./test_wasm_stream

test_stream_producer: $(LIB_NAME) tests/test_stream_producer.c
	$(CC) $(CFLAGS) -o test_stream_producer tests/test_stream_producer.c $(LIB_NAME) $(LIBS)
	./test_stream_producer

test_stream_socket: $(LIB_NAME) tests/test_stream_socket.c
	$(CC) $(CFLAGS) -o test_stream_socket tests/test_stream_socket.c $(LIB_NAME) $(LIBS)
	./test_stream_socket

test_json_builder: $(LIB_NAME) tests/test_json_builder.c
	$(CC) $(CFLAGS) -o test_json_builder tests/test_json_builder.c $(LIB_NAME) $(LIBS)
	./test_json_builder

test_flash: $(LIB_NAME) tests/test_flash.c
	$(CC) $(CFLAGS) -o test_flash tests/test_flash.c $(LIB_NAME) $(LIBS)
	./test_flash

ifeq ($(CWIST_JWT),1)
test_middleware_jwt: $(LIB_NAME) tests/test_middleware_jwt.c
	$(CC) $(CFLAGS) -o test_middleware_jwt tests/test_middleware_jwt.c $(LIB_NAME) $(LIBS)
	./test_middleware_jwt
else
# CWIST_JWT=0: the module and its test are compiled out.
test_middleware_jwt:
	@echo "CWIST_JWT=0: skipping $@"
endif

test_http: $(LIB_NAME) tests/test_http.c
	$(CC) $(CFLAGS) -o test_http tests/test_http.c $(LIB_NAME) $(LIBS)
	./test_http

# HTTP/1.1 keep-alive hammer on the async server (issue #406): default
# backend accepts through the multishot IORING_OP_ACCEPT path where the
# kernel supports it; the epoll and knob-off runs exercise the fallback.
test_http_uring_hammer: $(LIB_NAME) tests/test_http_uring_hammer.c
	$(CC) $(CFLAGS) -o $@ tests/test_http_uring_hammer.c $(LIB_NAME) $(LIBS)
	./$@
ifeq ($(UNAME_S),Linux)
	CWIST_ACCEPT_URING=0 ./$@
	CWIST_REACTOR_BACKEND=epoll ./$@
endif

test_http_stringify: $(LIB_NAME) tests/test_http_stringify.c
	$(CC) $(CFLAGS) -o test_http_stringify tests/test_http_stringify.c $(LIB_NAME) $(LIBS)
	./test_http_stringify

test_query: $(LIB_NAME) tests/test_query.c
	$(CC) $(CFLAGS) -o test_query tests/test_query.c $(LIB_NAME) $(LIBS)
	./test_query

test_siphash: $(LIB_NAME) tests/test_siphash.c
	$(CC) $(CFLAGS) -o test_siphash tests/test_siphash.c $(LIB_NAME) $(LIBS)
	./test_siphash

test_mux: $(LIB_NAME) tests/test_mux.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_http_header_add) -o test_mux tests/test_mux.c $(LIB_NAME) $(LIBS)
	./test_mux

test_mux_param: $(LIB_NAME) tests/test_mux_param.c
	$(CC) $(CFLAGS) -o test_mux_param tests/test_mux_param.c $(LIB_NAME) $(LIBS)
	./test_mux_param

ifeq ($(CWIST_JWT),1)
test_jwt: $(LIB_NAME) tests/test_jwt.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cJSON_AddStringToObject) $(call wrap_flag,cJSON_AddNumberToObject) -o test_jwt tests/test_jwt.c $(LIB_NAME) $(LIBS)
	./test_jwt

test_jwt_asym: $(LIB_NAME) tests/test_jwt_asym.c
	$(CC) $(CFLAGS) -o $@ tests/test_jwt_asym.c $(LIB_NAME) $(LIBS)
	./$@
else
# CWIST_JWT=0: the module and its tests are compiled out.
test_jwt test_jwt_asym:
	@echo "CWIST_JWT=0: skipping $@"
endif

ifeq ($(CWIST_DB),1)
test_migrate: $(LIB_NAME) tests/test_migrate.c
	$(CC) $(CFLAGS) -o test_migrate tests/test_migrate.c $(LIB_NAME) $(LIBS)
	./test_migrate
else
# CWIST_DB=0: the module and its test are compiled out.
test_migrate:
	@echo "CWIST_DB=0: skipping $@"
endif

ifeq ($(CWIST_DB),1)
test_json_heal: $(LIB_NAME) tests/test_json_heal.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_realloc) $(call wrap_flag,cJSON_AddItemToObject) $(call wrap_flag,cJSON_AddItemToArray) $(call wrap_flag,cJSON_Duplicate) $(call wrap_flag,cJSON_ReplaceItemInObjectCaseSensitive) -o test_json_heal tests/test_json_heal.c $(LIB_NAME) $(LIBS)
	./test_json_heal
else
# CWIST_DB=0: json_heal's DB round-trip path is compiled out with the module.
test_json_heal:
	@echo "CWIST_DB=0: skipping $@"
endif

test_https: $(LIB_NAME) tests/test_https.c
	$(CC) $(CFLAGS) -o test_https tests/test_https.c $(LIB_NAME) $(LIBS)
	./test_https

test_https_refresh: $(LIB_NAME) tests/test_https_refresh.c
	$(CC) $(CFLAGS) -o $@ tests/test_https_refresh.c $(LIB_NAME) $(LIBS)
	./$@
	./$@ --full-gc

test_http_wave5: $(LIB_NAME) tests/test_http_wave5.c
	$(CC) $(CFLAGS) -o test_http_wave5 tests/test_http_wave5.c $(LIB_NAME) $(LIBS)
	./test_http_wave5

test_api_coverage_burn: $(LIB_NAME) tests/test_api_coverage_burn.c
	$(CC) $(CFLAGS) -o test_api_coverage_burn tests/test_api_coverage_burn.c $(LIB_NAME) $(LIBS)
	./test_api_coverage_burn

ifneq ($(CWIST_TLS),mbedtls)
test_tls_chain_ssrf: $(LIB_NAME) tests/test_tls_chain_ssrf.c
	$(CC) $(CFLAGS) -o test_tls_chain_ssrf tests/test_tls_chain_ssrf.c $(LIB_NAME) $(LIBS)
	./test_tls_chain_ssrf
else
# CWIST_TLS=mbedtls: tls_chain.c AIA fetching is compiled out.
test_tls_chain_ssrf:
	@echo "CWIST_TLS=mbedtls: skipping $@"
endif

ifeq ($(CWIST_HTTP3),1)
test_tls_hot_reload: $(LIB_NAME) tests/test_tls_hot_reload.c
	$(CC) $(CFLAGS) -o test_tls_hot_reload tests/test_tls_hot_reload.c $(LIB_NAME) $(LIBS)
	./test_tls_hot_reload
else
# CWIST_HTTP3=0: the test drives the HTTP/3 context reload path directly.
test_tls_hot_reload:
	@echo "CWIST_HTTP3=0: skipping $@"
endif

test_https_park: $(LIB_NAME) tests/test_https_park.c
	$(CC) $(CFLAGS) -o test_https_park tests/test_https_park.c $(LIB_NAME) $(LIBS)
	./test_https_park

test_https_reactor: $(LIB_NAME) tests/test_https_reactor.c
	$(CC) $(CFLAGS) -o $@ tests/test_https_reactor.c $(LIB_NAME) $(LIBS)
	./$@

test_https_reactor_full_gc: $(LIB_NAME) tests/test_https_reactor.c
	$(CC) $(CFLAGS) -DTEST_HTTPS_REACTOR_FULL_GC=1 -o $@ tests/test_https_reactor.c $(LIB_NAME) $(LIBS)
	./$@

test_https_h2_fairness: $(LIB_NAME) tests/test_https_h2_fairness.c
	$(CC) $(CFLAGS) -o $@ tests/test_https_h2_fairness.c $(LIB_NAME) $(LIBS)
	./$@

test_https_pool_queue: $(LIB_NAME) tests/test_https_pool_queue.c
	$(CC) $(CFLAGS) -o test_https_pool_queue tests/test_https_pool_queue.c $(LIB_NAME) $(LIBS)
	./test_https_pool_queue

test_https_park_full_gc: $(LIB_NAME) tests/test_https_park_full_gc.c tests/test_https_park.c
	$(CC) $(CFLAGS) -o test_https_park_full_gc tests/test_https_park_full_gc.c $(LIB_NAME) $(LIBS)
	./test_https_park_full_gc

ifeq ($(CWIST_TLS),mbedtls)
# CWIST_TLS=mbedtls: the test asserts resumed-handshake counters, but mbedTLS
# exposes no per-connection resumption flag, so the counter stays 0 (see
# docs/performance/tls-backends.md).
test_https_metrics:
	@echo "CWIST_TLS=mbedtls: skipping $@"
else
test_https_metrics: $(LIB_NAME) tests/test_https_metrics.c
	$(CC) $(CFLAGS) -o test_https_metrics tests/test_https_metrics.c $(LIB_NAME) $(LIBS)
	./test_https_metrics
endif

test_http2: $(LIB_NAME) tests/test_http2.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_sstring_assign_len) $(call wrap_flag,cwist_http_header_add) $(call wrap_flag,SSL_write) $(call wrap_flag,SSL_get_error) $(call wrap_flag,poll) -o test_http2 tests/test_http2.c $(LIB_NAME) $(LIBS)
	./test_http2

test_http2_prebuffer: $(LIB_NAME) tests/test_http2_prebuffer.c
	$(CC) $(CFLAGS) -o test_http2_prebuffer tests/test_http2_prebuffer.c $(LIB_NAME) $(LIBS)
	./test_http2_prebuffer

test_http2_lifecycle: $(LIB_NAME) tests/test_http2_lifecycle.c
	$(CC) $(CFLAGS) -o test_http2_lifecycle tests/test_http2_lifecycle.c $(LIB_NAME) $(LIBS)
	./test_http2_lifecycle

test_http2_dispatch: $(LIB_NAME) tests/test_http2_dispatch.c
	$(CC) $(CFLAGS) -o test_http2_dispatch tests/test_http2_dispatch.c $(LIB_NAME) $(LIBS)
	./test_http2_dispatch

test_http2_holds: $(LIB_NAME) tests/test_http2_holds.c src/net/http/http2.c src/net/http/http2_internal.h src/net/http/http2_hpack.c src/net/http/http2_async.c src/net/http/http2_frames.c
	$(CC) $(CFLAGS) -o $@ tests/test_http2_holds.c $(LIB_NAME) $(LIBS)
	./$@

test_http2_h2c_pool: $(LIB_NAME) tests/test_http2_h2c_pool.c
	$(CC) $(CFLAGS) -o test_http2_h2c_pool tests/test_http2_h2c_pool.c $(LIB_NAME) $(LIBS)
	./test_http2_h2c_pool

# Server for the protocol conformance runs (scripts/ci/conformance.sh): h2c,
# HTTP/3 and WebSocket echo in one process; build-only, not part of `make test`.
conformance-server: $(LIB_NAME) tests/conformance_server.c
	$(CC) $(CFLAGS) -o conformance-server tests/conformance_server.c $(LIB_NAME) $(LIBS)

# Wire-level cases ported from external suites (Http11Probe, cispa
# http-conformance, websockets/ws, Envoy, Kestrel, HTTP3ConformanceTests,
# aioquic, wpt) into one Go program, tests/conformance; needs Go. `make
# conformance-ported` builds both and runs it against conformance-server.
GO ?= go
CWIST_CONFORMANCE_SRCS := $(wildcard tests/conformance/*.go) tests/conformance/go.mod tests/conformance/go.sum
cwist-conformance: $(CWIST_CONFORMANCE_SRCS)
	cd tests/conformance && $(GO) build -o ../../cwist-conformance .

conformance-ported: conformance-server cwist-conformance
	scripts/ci/conformance.sh ported

.PHONY: conformance-ported

ifeq ($(CWIST_HTTP3),1)
test_http3: $(LIB_NAME) tests/test_http3.c
	$(CC) $(CFLAGS) -o test_http3 tests/test_http3.c $(LIB_NAME) $(LIBS)
	./test_http3

# Includes src/net/http/http3.c with the lsquic stream calls replaced by a
# scripted stream, like fuzz_http3.
test_http3_request_stream: $(LIB_NAME) tests/test_http3_request_stream.c src/net/http/http3.c src/net/http/http3_internal.h src/net/http/http3_early_dgram.c src/net/http/http3_wt.c src/net/http/http3_tls.c
	$(CC) $(CFLAGS) -o $@ tests/test_http3_request_stream.c $(LIB_NAME) $(LIBS)
	./$@

test_http3_defer: $(LIB_NAME) tests/test_http3_defer.c
	$(CC) $(CFLAGS) -o test_http3_defer tests/test_http3_defer.c $(LIB_NAME) $(LIBS)
	./test_http3_defer
	CWIST_C1M_MODE=0 ./test_http3_defer

test_http3_app_request: $(LIB_NAME) tests/test_http3_app_request.c
	$(CC) $(CFLAGS) -o test_http3_app_request tests/test_http3_app_request.c $(LIB_NAME) $(LIBS)
	./test_http3_app_request

test_http3_client_datagram: $(LIB_NAME) tests/test_http3_client_datagram.c
	$(CC) $(CFLAGS) -o $@ tests/test_http3_client_datagram.c $(LIB_NAME) $(LIBS)
	./$@

test_http3_client_latency: $(LIB_NAME) tests/test_http3_client_latency.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,malloc) $(call wrap_flag,cwist_http_header_add) $(call wrap_flag,cwist_sstring_assign) $(call wrap_flag,cwist_sstring_assign_len) -o $@ tests/test_http3_client_latency.c $(LIB_NAME) $(LIBS)
	./$@

# A forged packet in another QUIC version does not break the client (#1652).
test_http3_version_rollback: $(LIB_NAME) tests/test_http3_version_rollback.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,lsquic_engine_new) -o $@ tests/test_http3_version_rollback.c $(LIB_NAME) $(LIBS)
	./$@
else
# CWIST_HTTP3=0: the module and its tests are compiled out.
test_http3 test_http3_request_stream test_http3_client_datagram test_http3_client_latency test_http3_version_rollback:
	@echo "CWIST_HTTP3=0: skipping $@"
endif

ifeq ($(CWIST_DB),1)
test_rdbms_auto_mount: $(LIB_NAME) tests/test_rdbms_auto_mount.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,send) $(call wrap_flag,recv) -o test_rdbms_auto_mount tests/test_rdbms_auto_mount.c $(LIB_NAME) $(LIBS)
	./test_rdbms_auto_mount
else
# CWIST_DB=0: the module and its test are compiled out.
test_rdbms_auto_mount:
	@echo "CWIST_DB=0: skipping $@"
endif

stress_test: $(LIB_NAME) tests/stress_test.c
	$(CC) $(CFLAGS) -o stress_test tests/stress_test.c $(LIB_NAME) $(LIBS)
	./stress_test

test_cors: $(LIB_NAME) tests/test_cors.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_http_header_add) -o test_cors tests/test_cors.c $(LIB_NAME) $(LIBS)
	./test_cors

ifeq ($(CWIST_WS),1)
test_websocket: $(LIB_NAME) tests/test_websocket.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_http_header_add) -o test_websocket tests/test_websocket.c $(LIB_NAME) $(LIBS)
	./test_websocket

test_websocket_async: $(LIB_NAME) tests/test_websocket_async.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_alloc) -o test_websocket_async tests/test_websocket_async.c $(LIB_NAME) $(LIBS)
	./test_websocket_async

test_websocket_app_modes: $(LIB_NAME) tests/test_websocket_app_modes.c
	$(CC) $(CFLAGS) -o test_websocket_app_modes tests/test_websocket_app_modes.c $(LIB_NAME) $(LIBS)
	./test_websocket_app_modes

test_livemsg: $(LIB_NAME) tests/test_livemsg.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_sstring_assign) -o test_livemsg tests/test_livemsg.c $(LIB_NAME) $(LIBS)
	./test_livemsg
else
# CWIST_WS=0: the module and its tests are compiled out.
test_websocket test_websocket_async test_websocket_app_modes test_livemsg:
	@echo "CWIST_WS=0: skipping $@"
endif

test_shutdown: $(LIB_NAME) tests/test_shutdown.c
	$(CC) $(CFLAGS) -o test_shutdown tests/test_shutdown.c $(LIB_NAME) $(LIBS)
	./test_shutdown

test_listen_signal_restore: $(LIB_NAME) tests/test_listen_signal_restore.c
	$(CC) $(CFLAGS) -o test_listen_signal_restore tests/test_listen_signal_restore.c $(LIB_NAME) $(LIBS)
	./test_listen_signal_restore

test_listen_ex: $(LIB_NAME) tests/test_listen_ex.c
	$(CC) $(CFLAGS) -o test_listen_ex tests/test_listen_ex.c $(LIB_NAME) $(LIBS)
	./test_listen_ex

test_idle_reap: $(LIB_NAME) tests/test_idle_reap.c
	$(CC) $(CFLAGS) -o test_idle_reap tests/test_idle_reap.c $(LIB_NAME) $(LIBS)
	./test_idle_reap

test_https_stalled_peer: $(LIB_NAME) tests/test_https_stalled_peer.c
	$(CC) $(CFLAGS) -o test_https_stalled_peer tests/test_https_stalled_peer.c $(LIB_NAME) $(LIBS)
	./test_https_stalled_peer

test_worker_master_death: $(LIB_NAME) tests/test_worker_master_death.c
	$(CC) $(CFLAGS) -o test_worker_master_death tests/test_worker_master_death.c $(LIB_NAME) $(LIBS)
	./test_worker_master_death

test_socket_handoff: $(LIB_NAME) tests/test_socket_handoff.c
	$(CC) $(CFLAGS) -o test_socket_handoff tests/test_socket_handoff.c $(LIB_NAME) $(LIBS)
	./test_socket_handoff

test_classic_shutdown: $(LIB_NAME) tests/test_classic_shutdown.c
	$(CC) $(CFLAGS) -o test_classic_shutdown tests/test_classic_shutdown.c $(LIB_NAME) $(LIBS)
	./test_classic_shutdown

test_compress: $(LIB_NAME) tests/test_compress.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_sstring_assign_len) $(call wrap_flag,cwist_malloc) $(call wrap_flag,cwist_realloc) -o test_compress tests/test_compress.c $(LIB_NAME) $(LIBS)
	./test_compress

test_compress_backends: $(LIB_NAME) tests/test_compress_backends.c
	$(CC) $(CFLAGS) -o $@ tests/test_compress_backends.c $(LIB_NAME) $(LIBS)
	./$@

test_builtin_mw_deferred: $(LIB_NAME) tests/test_builtin_mw_deferred.c
	$(CC) $(CFLAGS) -o test_builtin_mw_deferred tests/test_builtin_mw_deferred.c $(LIB_NAME) $(LIBS)
	./test_builtin_mw_deferred

test_log: $(LIB_NAME) tests/test_log.c
	$(CC) $(CFLAGS) -o test_log tests/test_log.c $(LIB_NAME) $(LIBS)
	./test_log

ifeq ($(CWIST_DB),1)
test_nuke_missing_user: $(LIB_NAME) tests/test_nuke_missing_user.c
	$(CC) $(CFLAGS) -o test_nuke_missing_user tests/test_nuke_missing_user.c $(LIB_NAME) $(LIBS)
	./test_nuke_missing_user
else
# CWIST_DB=0: the module and its test are compiled out.
test_nuke_missing_user:
	@echo "CWIST_DB=0: skipping $@"
endif

test_bind: $(LIB_NAME) tests/test_bind.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_alloc) -o test_bind tests/test_bind.c $(LIB_NAME) $(LIBS)
	./test_bind

test_bind_write_error_response: $(LIB_NAME) tests/test_bind_write_error_response.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_sstring_assign) -o test_bind_write_error_response tests/test_bind_write_error_response.c $(LIB_NAME) $(LIBS)
	./test_bind_write_error_response

test_metrics: $(LIB_NAME) tests/test_metrics.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_sstring_assign) -o test_metrics tests/test_metrics.c $(LIB_NAME) $(LIBS)
	./test_metrics

test_metrics_workers: $(LIB_NAME) tests/test_metrics_workers.c
	$(CC) $(CFLAGS) -o test_metrics_workers tests/test_metrics_workers.c $(LIB_NAME) $(LIBS)
	./test_metrics_workers

test_rate_limit_workers: $(LIB_NAME) tests/test_rate_limit_workers.c
	$(CC) $(CFLAGS) -o test_rate_limit_workers tests/test_rate_limit_workers.c $(LIB_NAME) $(LIBS)
	./test_rate_limit_workers

test_access_log: $(LIB_NAME) tests/test_access_log.c
	$(CC) $(CFLAGS) -o test_access_log tests/test_access_log.c $(LIB_NAME) $(LIBS)
	./test_access_log

test_secure_headers: $(LIB_NAME) tests/test_secure_headers.c
	$(CC) $(CFLAGS) -o test_secure_headers tests/test_secure_headers.c $(LIB_NAME) $(LIBS)
	./test_secure_headers

test_profile: $(LIB_NAME) tests/test_profile.c
	$(CC) $(CFLAGS) -o test_profile tests/test_profile.c $(LIB_NAME) $(LIBS)
	./test_profile

test_rate_limit: $(LIB_NAME) tests/test_rate_limit.c
	$(CC) $(CFLAGS) -o test_rate_limit tests/test_rate_limit.c $(LIB_NAME) $(LIBS)
	./test_rate_limit

test_rate_limit_redis: $(LIB_NAME) tests/test_rate_limit_redis.c
	$(CC) $(CFLAGS) -o $@ tests/test_rate_limit_redis.c $(LIB_NAME) $(LIBS)
	./$@

test_redis_timeout: $(LIB_NAME) tests/test_redis_timeout.c
	$(CC) $(CFLAGS) -o $@ tests/test_redis_timeout.c $(LIB_NAME) $(LIBS)
	./$@

src/net/redis/cwist_redis.o: src/net/redis/redis_frame_internal.h

test_redis_frame: tests/test_redis_frame.c src/net/redis/redis_frame_internal.h
	$(CC) $(CFLAGS) -o $@ tests/test_redis_frame.c
	./$@

.PHONY: redis-rate-limit-e2e
redis-rate-limit-e2e: $(LIB_NAME) tests/test_rate_limit_redis.c
	$(CC) $(CFLAGS) -o test_rate_limit_redis tests/test_rate_limit_redis.c $(LIB_NAME) $(LIBS)
	$(PYTHON) scripts/ci/redis_rate_limit_e2e.py ./test_rate_limit_redis

test_cache: $(LIB_NAME) tests/test_cache.c
	$(CC) $(CFLAGS) -o test_cache tests/test_cache.c $(LIB_NAME) $(LIBS)
	./test_cache

ifeq ($(CWIST_DB),1)
test_bdr: $(LIB_NAME) tests/test_bdr.c
	$(CC) $(CFLAGS) -o test_bdr tests/test_bdr.c $(LIB_NAME) $(LIBS)
	./test_bdr

test_bdr_cache: $(LIB_NAME) tests/test_bdr_cache.c
	$(CC) $(CFLAGS) -o $@ tests/test_bdr_cache.c $(LIB_NAME) $(LIBS)
	./$@
else
# CWIST_DB=0: the BDR disk fallback is compiled out, so its tests are skipped.
test_bdr test_bdr_cache:
	@echo "CWIST_DB=0: skipping $@"
endif

install: $(if $(filter 1,$(CWIST_DB)),$(SQLITE_DIR)/sqlite3.c) $(LIB_NAME) $(PC_FILE)
	@echo "Installing CWIST library to $(LIBDIR)..."
	install -d $(INSTALL_LIBDIR)
	install -m 644 $(LIB_NAME) $(INSTALL_LIBDIR)/
	@echo "Installing external archives to $(DEPSDIR)..."
	install -d $(INSTALL_DEPSDIR)
	install -m 644 $(EXTERNAL_LIBS) $(INSTALL_DEPSDIR)/
	@echo "Installing CWIST headers to $(INCLUDEDIR)/cwist..."
	install -d $(INSTALL_INCLUDEDIR)/cwist
	cp -R include/cwist/. $(INSTALL_INCLUDEDIR)/cwist/
	find $(INSTALL_INCLUDEDIR)/cwist -type d -exec chmod 755 {} \;
	find $(INSTALL_INCLUDEDIR)/cwist -type f -exec chmod 644 {} \;
	@echo "Installing bundled dependency headers to $(VENDOR_INCLUDEDIR)..."
	install -d $(INSTALL_VENDOR_INCLUDEDIR)/cjson $(INSTALL_VENDOR_INCLUDEDIR)/ttak $(INSTALL_VENDOR_INCLUDEDIR)/uriparser
	install -m 644 $(CJSON_DIR)/cJSON.h $(INSTALL_VENDOR_INCLUDEDIR)/cjson/
	cp -R $(LIBTTAK_DIR)/include/ttak/. $(INSTALL_VENDOR_INCLUDEDIR)/ttak/
	@if [ "$(CWIST_TLS)" = "mbedtls" ]; then \
		install -d $(INSTALL_VENDOR_INCLUDEDIR)/openssl $(INSTALL_VENDOR_INCLUDEDIR)/mbedtls $(INSTALL_VENDOR_INCLUDEDIR)/psa; \
		cp -R src/security/tls/shim/openssl/. $(INSTALL_VENDOR_INCLUDEDIR)/openssl/; \
		cp -R $(MBEDTLS_DIR)/include/mbedtls/. $(INSTALL_VENDOR_INCLUDEDIR)/mbedtls/; \
		cp -R $(MBEDTLS_DIR)/include/psa/. $(INSTALL_VENDOR_INCLUDEDIR)/psa/; \
	else \
		install -d $(INSTALL_VENDOR_INCLUDEDIR)/openssl; \
		cp -R $(BORINGSSL_DIR)/include/openssl/. $(INSTALL_VENDOR_INCLUDEDIR)/openssl/; \
	fi
	@if [ "$(CWIST_HTTP3)" = "1" ]; then \
		install -d $(INSTALL_VENDOR_INCLUDEDIR)/lsquic; \
		install -m 644 $(LSQUIC_SRC_DIR)/include/lsquic.h $(INSTALL_VENDOR_INCLUDEDIR)/lsquic/; \
	fi
	cp -R $(URIPARSER_DIR)/include/uriparser/. $(INSTALL_VENDOR_INCLUDEDIR)/uriparser/
ifeq ($(CWIST_DB),1)
	install -m 644 $(SQLITE_DIR)/sqlite3.h $(SQLITE_DIR)/sqlite3ext.h $(INSTALL_VENDOR_INCLUDEDIR)/
endif
	find $(INSTALL_VENDOR_INCLUDEDIR) -type d -exec chmod 755 {} \;
	find $(INSTALL_VENDOR_INCLUDEDIR) -type f -exec chmod 644 {} \;
	@echo "Installing pkg-config file to $(PCDIR)..."
	install -d $(INSTALL_PCDIR)
	install -m 644 $(PC_FILE) $(INSTALL_PCDIR)/
	@echo "Installing license documentation to $(PREFIX)/share/doc/cwist..."
	install -d $(DESTDIR)$(PREFIX)/share/doc/cwist/licenses
	install -m 644 LICENSE NOTICE.md $(DESTDIR)$(PREFIX)/share/doc/cwist/
	@set -e; for spec in \
		"$(BORINGSSL_DIR)/LICENSE:boringssl:LICENSE" \
		"$(MBEDTLS_DIR)/LICENSE:mbedtls:LICENSE" \
		"$(LSQUIC_DIR)/LICENSE:lsquic:LICENSE" \
		"$(LSQUIC_DIR)/LICENSE.chrome:lsquic:LICENSE.chrome" \
		"$(LIBTTAK_DIR)/LICENSE:libttak:LICENSE" \
		"$(CJSON_DIR)/LICENSE:cjson:LICENSE" \
		"lib/cnats/LICENSE:cnats:LICENSE" \
		"$(URIPARSER_DIR)/COPYING.BSD-3-Clause:uriparser:COPYING.BSD-3-Clause" \
		"$(USRSCTP_DIR)/LICENSE.md:usrsctp:LICENSE.md"; do \
		src="$${spec%%:*}"; rest="$${spec#*:}"; comp="$${rest%%:*}"; \
		if [ -f "$$src" ]; then \
			install -d $(DESTDIR)$(PREFIX)/share/doc/cwist/licenses/$$comp; \
			install -m 644 "$$src" $(DESTDIR)$(PREFIX)/share/doc/cwist/licenses/$$comp/; \
		fi; \
	done
	@echo "Installing cwist CLI to $(BINDIR)..."
	install -d $(DESTDIR)$(BINDIR)
	install -m 755 tools/cli/cwist $(DESTDIR)$(BINDIR)/cwist
	@echo "Installation complete.  Compile with: pkg-config --cflags --libs cwist"

# Feature-gated vendored archives and TLS backend flags for cwist.pc.
PC_WEBRTC_LIBS = $(if $(filter 1,$(CWIST_WEBRTC)),-lusrsctp,)
PC_NATS_LIBS = $(if $(filter 1,$(CWIST_NATS)),-lnats_static,)
PC_HTTP3_LIBS = $(if $(filter 1,$(CWIST_HTTP3)),-llsquic,)
PC_TLS_LIBS = $(if $(filter mbedtls,$(CWIST_TLS)),-lmbedtls -lmbedx509 -lmbedcrypto,-lssl -lcrypto)
# libpq and the MySQL/MariaDB client are linked into libcwist.a when they were
# found at build time (CWIST_HAS_LIBPQ / CWIST_HAS_MYSQL); list them in Libs
# so programs that reach the PostgreSQL or MySQL code link.
PC_DB_LIBS = $(strip $(if $(and $(filter 1,$(CWIST_DB)),$(filter 1,$(CWIST_PG))),$(LIBPQ_LIBS)) \
             $(if $(and $(filter 1,$(CWIST_DB)),$(filter 1,$(CWIST_MYSQL))),$(MYSQL_LIBS)))

PC_LIBDIR = $(if $(filter $(PREFIX)/lib,$(LIBDIR)),$${exec_prefix}/lib,$(LIBDIR))
PC_INCLUDEDIR = $(if $(filter $(PREFIX)/include,$(INCLUDEDIR)),$${prefix}/include,$(INCLUDEDIR))
PC_DEPSDIR = $(if $(filter $(LIBDIR)/cwist,$(DEPSDIR)),$${libdir}/cwist,$(DEPSDIR))
PC_EXTRA_LIBDIRS = $(strip $(sort $(filter -L%,$(CURL_LIBS) $(NGHTTP2_LIBS))))
PC_STATIC_CURL_DEPS ?= 0
PC_LIBS_PRIVATE = $(if $(filter 1,$(PC_STATIC_CURL_DEPS)),$(strip $(filter-out -L% -lcurl -lnghttp2,$(shell $(PKG_CONFIG) --libs --static libcurl libnghttp2 2>/dev/null))),)

PC_FLAGS_KEY = PREFIX=$(PREFIX)|LIBDIR=$(PC_LIBDIR)|INCLUDEDIR=$(PC_INCLUDEDIR)|DEPSDIR=$(PC_DEPSDIR)|EXTRA_LIBDIRS=$(PC_EXTRA_LIBDIRS)|LIBS_PRIVATE=$(PC_LIBS_PRIVATE)|VERSION=$(VERSION)|WEBRTC=$(PC_WEBRTC_LIBS)|NATS=$(PC_NATS_LIBS)|HTTP3=$(PC_HTTP3_LIBS)|TLS=$(PC_TLS_LIBS)|DB=$(PC_DB_LIBS)
.build-pc-flags: FORCE
	@printf '%s' '$(subst ','\'',$(PC_FLAGS_KEY))' | cmp -s - $@ || printf '%s' '$(subst ','\'',$(PC_FLAGS_KEY))' > $@

$(PC_FILE): cwist.pc.in .build-pc-flags
	@PC_PREFIX='$(subst ','\'',$(PREFIX))' \
	 PC_LIBDIR='$(subst ','\'',$(PC_LIBDIR))' \
	 PC_INCLUDEDIR='$(subst ','\'',$(PC_INCLUDEDIR))' \
	 PC_DEPSDIR='$(subst ','\'',$(PC_DEPSDIR))' \
	 PC_EXTRA_LIBDIRS='$(subst ','\'',$(PC_EXTRA_LIBDIRS))' \
	 PC_LIBS_PRIVATE='$(subst ','\'',$(PC_LIBS_PRIVATE))' \
	 PC_VERSION='$(subst ','\'',$(VERSION))' \
	 PC_WEBRTC_LIBS='$(subst ','\'',$(PC_WEBRTC_LIBS))' \
	 PC_NATS_LIBS='$(subst ','\'',$(PC_NATS_LIBS))' \
	 PC_HTTP3_LIBS='$(subst ','\'',$(PC_HTTP3_LIBS))' \
	 PC_TLS_LIBS='$(subst ','\'',$(PC_TLS_LIBS))' \
	 PC_DB_LIBS='$(subst ','\'',$(PC_DB_LIBS))' \
	 awk 'function repl(s, pat, val,    pos, plen) { \
	     plen = length(pat); \
	     while ((pos = index(s, pat)) > 0) { \
	         s = substr(s, 1, pos - 1) val substr(s, pos + plen); \
	     } \
	     return s; \
	 } \
	 { \
	     line = $$0; \
	     line = repl(line, "@PREFIX@", ENVIRON["PC_PREFIX"]); \
	     line = repl(line, "@LIBDIR@", ENVIRON["PC_LIBDIR"]); \
	     line = repl(line, "@INCLUDEDIR@", ENVIRON["PC_INCLUDEDIR"]); \
	     line = repl(line, "@DEPSDIR@", ENVIRON["PC_DEPSDIR"]); \
	     line = repl(line, "@EXTRA_LIBDIRS@ ", ENVIRON["PC_EXTRA_LIBDIRS"] == "" ? "" : ENVIRON["PC_EXTRA_LIBDIRS"] " "); \
	     line = repl(line, " @LIBS_PRIVATE@", ENVIRON["PC_LIBS_PRIVATE"] == "" ? "" : " " ENVIRON["PC_LIBS_PRIVATE"]); \
	     line = repl(line, "@VERSION@", ENVIRON["PC_VERSION"]); \
	     line = repl(line, "@WEBRTC_LIBS@ ", ENVIRON["PC_WEBRTC_LIBS"] == "" ? "" : ENVIRON["PC_WEBRTC_LIBS"] " "); \
	     line = repl(line, "@NATS_LIBS@ ", ENVIRON["PC_NATS_LIBS"] == "" ? "" : ENVIRON["PC_NATS_LIBS"] " "); \
	     line = repl(line, "@HTTP3_LIBS@ ", ENVIRON["PC_HTTP3_LIBS"] == "" ? "" : ENVIRON["PC_HTTP3_LIBS"] " "); \
	     line = repl(line, "@TLS_LIBS@ ", ENVIRON["PC_TLS_LIBS"] == "" ? "" : ENVIRON["PC_TLS_LIBS"] " "); \
	     line = repl(line, " @DB_LIBS@", ENVIRON["PC_DB_LIBS"] == "" ? "" : " " ENVIRON["PC_DB_LIBS"]); \
	     print line; \
	 }' cwist.pc.in > $@

uninstall:
	@echo "Uninstalling cwist..."
	rm -f $(DESTDIR)$(LIBDIR)/$(LIB_NAME)
	rm -f $(DESTDIR)$(DEPSDIR)/liburiparser.a $(DESTDIR)$(DEPSDIR)/libcjson.a $(DESTDIR)$(DEPSDIR)/libttak.a $(DESTDIR)$(DEPSDIR)/libnats_static.a $(DESTDIR)$(DEPSDIR)/liblsquic.a $(DESTDIR)$(DEPSDIR)/libssl.a $(DESTDIR)$(DEPSDIR)/libcrypto.a $(DESTDIR)$(DEPSDIR)/libmbedtls.a $(DESTDIR)$(DEPSDIR)/libmbedx509.a $(DESTDIR)$(DEPSDIR)/libmbedcrypto.a $(DESTDIR)$(DEPSDIR)/libusrsctp.a
	rmdir $(DESTDIR)$(DEPSDIR) 2>/dev/null || true
	rm -rf $(DESTDIR)$(INCLUDEDIR)/cwist
	rm -f $(INSTALL_PCDIR)/$(PC_FILE)
	rm -f $(DESTDIR)$(BINDIR)/cwist
	rm -rf $(DESTDIR)$(PREFIX)/share/doc/cwist
	@echo "Uninstallation complete."

# Source release tarball with all vendored submodule sources, so the
# archive builds on a machine without git submodule access. The SQLite
# amalgamation is still downloaded by the build itself when absent.
DIST_DIR = dist
DIST_NAME = cwist-$(VERSION)

dist:
	@echo "Creating $(DIST_DIR)/$(DIST_NAME).tar.gz (with vendored sources)..."
	@mkdir -p $(DIST_DIR)
	@rm -rf $(DIST_DIR)/$(DIST_NAME)
	@mkdir -p $(DIST_DIR)/$(DIST_NAME)
	git ls-files --recurse-submodules | tar cf - -T - | (cd $(DIST_DIR)/$(DIST_NAME) && tar xf -)
	tar czf $(DIST_DIR)/$(DIST_NAME).tar.gz -C $(DIST_DIR) $(DIST_NAME)
	@rm -rf $(DIST_DIR)/$(DIST_NAME)
	@echo "Done: $(DIST_DIR)/$(DIST_NAME).tar.gz"

clean:
	@echo "Cleaning up build artifacts..."
	rm -f $(OBJS) $(LIB_NAME) $(PC_FILE)
	rm -f .build-flags .build-sqlite-flags .build-vendor-flags .build-fat .build-pc-flags
	rm -rf include/cwist/vendor
	rm -f $(TEST_TARGETS) http3_migration_server conformance-server cwist-conformance
	rm -rf $(TUTORIALS_BUILD_DIR)
	rm -f $(CJSON_DIR)/cJSON.o $(CJSON_LIB)
	rm -rf $(URIPARSER_BUILD_DIR)
	@rm -rf $(CNATS_DIR)/build
	@rm -rf $(BORINGSSL_BUILD_DIR)
	@rm -rf $(MBEDTLS_BUILD_DIR)
	@rm -rf $(USRSCTP_BUILD_DIR)
	@rm -rf $(LSQUIC_WORK_DIR)
	-@$(MAKE) -C $(LIBTTAK_DIR) clean || true

rebuild: clean all

# ------------------------------------------------------------------
# Examples
# ------------------------------------------------------------------

EXAMPLE_BINS = example/simple-server/simple-server \
               example/http/step-1-hello-world/hello-world \
               example/http/step-2-mux-router/mux-router \
               example/http/step-3-query-params/query-params \
               example/http/step-4-json-api/json-api \
               example/cde-json-viewer/cde-json-viewer \
               example/rps-showcase/rps-showcase

# Feature-dependent examples link against module-level symbols that are
# compiled out when the matching knob is 0, so they only build in
# full-feature configurations (the app-level stubs keep hello-style apps
# linkable; these call the modules directly).
ifeq ($(CWIST_JWT),1)
EXAMPLE_BINS += example/jwt/step-2-http-auth/jwt-auth
endif
ifeq ($(CWIST_WS),1)
EXAMPLE_BINS += example/livemsg-websocket/livemsg-websocket
endif
ifeq ($(CWIST_WEBRTC),1)
EXAMPLE_BINS += example/livemsg-webrtc/livemsg-webrtc
endif
ifeq ($(CWIST_DB),1)
EXAMPLE_BINS += example/db/step-1-open-query/open-query \
                example/db/step-2-migrations/migrations \
                example/db/step-4-json-insert/json-insert
endif

examples: $(EXAMPLE_BINS)

example/simple-server/simple-server: $(LIB_NAME) example/simple-server/main.c
	$(CC) $(CFLAGS) -o $@ example/simple-server/main.c $(LIB_NAME) $(APP_LIBS)

example/http/step-1-hello-world/hello-world: $(LIB_NAME) example/http/step-1-hello-world/main.c
	$(CC) $(CFLAGS) -o $@ example/http/step-1-hello-world/main.c $(LIB_NAME) $(APP_LIBS)

example/http/step-2-mux-router/mux-router: $(LIB_NAME) example/http/step-2-mux-router/main.c
	$(CC) $(CFLAGS) -o $@ example/http/step-2-mux-router/main.c $(LIB_NAME) $(APP_LIBS)

example/http/step-3-query-params/query-params: $(LIB_NAME) example/http/step-3-query-params/main.c
	$(CC) $(CFLAGS) -o $@ example/http/step-3-query-params/main.c $(LIB_NAME) $(APP_LIBS)

example/http/step-4-json-api/json-api: $(LIB_NAME) example/http/step-4-json-api/main.c
	$(CC) $(CFLAGS) -o $@ example/http/step-4-json-api/main.c $(LIB_NAME) $(APP_LIBS)

example/jwt/step-2-http-auth/jwt-auth: $(LIB_NAME) example/jwt/step-2-http-auth/main.c
	$(CC) $(CFLAGS) -o $@ example/jwt/step-2-http-auth/main.c $(LIB_NAME) $(APP_LIBS)

example/cde-json-viewer/cde-json-viewer: $(LIB_NAME) example/cde-json-viewer/main.c
	$(CC) $(CFLAGS) -o $@ example/cde-json-viewer/main.c $(LIB_NAME) $(APP_LIBS)

example/db/step-1-open-query/open-query: $(LIB_NAME) example/db/step-1-open-query/main.c
	$(CC) $(CFLAGS) -o $@ example/db/step-1-open-query/main.c $(LIB_NAME) $(APP_LIBS)

example/db/step-2-migrations/migrations: $(LIB_NAME) example/db/step-2-migrations/main.c
	$(CC) $(CFLAGS) -o $@ example/db/step-2-migrations/main.c $(LIB_NAME) $(APP_LIBS)

example/db/step-4-json-insert/json-insert: $(LIB_NAME) example/db/step-4-json-insert/main.c
	$(CC) $(CFLAGS) -o $@ example/db/step-4-json-insert/main.c $(LIB_NAME) $(APP_LIBS)

example/rps-showcase/rps-showcase: $(LIB_NAME) example/rps-showcase/main.c
	$(CC) $(CFLAGS) -o $@ example/rps-showcase/main.c $(LIB_NAME) $(APP_LIBS)

example/livemsg-websocket/livemsg-websocket: $(LIB_NAME) example/livemsg-websocket/main.c
	$(CC) $(CFLAGS) -o $@ example/livemsg-websocket/main.c $(LIB_NAME) $(APP_LIBS)

example/livemsg-webrtc/livemsg-webrtc: $(LIB_NAME) example/livemsg-webrtc/main.c
	$(CC) $(CFLAGS) -o $@ example/livemsg-webrtc/main.c $(LIB_NAME) $(APP_LIBS)

# Micro examples
MICRO_BINS = example/micro/01-hello/hello \
             example/micro/02-routes/routes \
             example/micro/03-path-params/path-params \
             example/micro/04-query-params/query-params \
             example/micro/05-json/json \
             example/micro/09-html-builder/html-builder \
             example/micro/10-static-files/static-files \
             example/micro/12-middleware/middleware \
             example/micro/15-pqc-tls/pqc-tls \
             example/micro/18-https-hello/https-hello

ifeq ($(CWIST_DB),1)
MICRO_BINS += example/micro/06-orm-insert/orm-insert \
              example/micro/07-orm-query/orm-query \
              example/micro/08-orm-update-delete/orm-update-delete \
              example/micro/13-nuke-db/nuke-db \
              example/micro/16-rdbms-auto/rdbms-auto \
              example/micro/17-blog-crud/blog-crud
endif
ifeq ($(CWIST_JWT),1)
MICRO_BINS += example/micro/11-jwt-auth/jwt-auth
endif
ifeq ($(CWIST_WS),1)
MICRO_BINS += example/micro/14-websocket/websocket
endif

micro-examples: $(MICRO_BINS)

# Examples that ship their own Makefile instead of a rule here. They are
# built through those Makefiles so a broken per-directory link line fails
# the check, not only a broken main.c.
STANDALONE_EXAMPLE_DIRS = example/db/step-3-zod-validate \
                          example/html/step-1-builder \
                          example/json-builder/step-1-basic \
                          example/mem/step-1-alloc \
                          example/mem/step-2-gc \
                          example/siphash/simple-hashing \
                          example/sstring/step-1-getting-started \
                          example/sstring/step-2-compare-copy \
                          example/sstring/step-3-substr-append \
                          example/template/step-1-render

ifeq ($(CWIST_DB),1)
STANDALONE_EXAMPLE_DIRS += example/db-crypt/step-1-seal-open
endif
ifeq ($(CWIST_JWT),1)
STANDALONE_EXAMPLE_DIRS += example/jwt/step-1-sign-verify
endif

# These link the whole library and take their flags from the two targets
# below (see example/common.mk).
STANDALONE_EXAMPLE_DIRS += example/cde-json-viewer \
                           example/rps-showcase \
                           example/simple-server
ifeq ($(CWIST_DB)$(CWIST_WS),11)
STANDALONE_EXAMPLE_DIRS += example/othello-web
endif
ifeq ($(CWIST_WEBRTC),1)
STANDALONE_EXAMPLE_DIRS += example/webrtc
endif
ifeq ($(CWIST_HTTP3),1)
ifneq ($(filter server,$(CWIST_WT_ROLES)),)
STANDALONE_EXAMPLE_DIRS += example/webtransport/server
endif
ifneq ($(filter client,$(CWIST_WT_ROLES)),)
STANDALONE_EXAMPLE_DIRS += example/webtransport/native-client
endif
endif

# Print the flags with paths that work from any directory.
.PHONY: example-cflags example-libs
example-cflags:
	@printf '%s\n' '$(patsubst -Ilib/%,-I$(CURDIR)/lib/%,$(patsubst -I./%,-I$(CURDIR)/%,$(CFLAGS)))'
example-libs:
	@printf '%s\n' '$(patsubst lib/%,$(CURDIR)/lib/%,$(patsubst build/%,$(CURDIR)/build/%,$(patsubst ./%,$(CURDIR)/%,$(CURDIR)/$(LIB_NAME) $(APP_LIBS))))'

# Build-only (nothing is run): every example must keep building against the
# current library. Under SANITIZE the standalone Makefiles get the same
# sanitizer flags so they can link the instrumented archive.
examples-check: $(LIB_NAME) $(EXAMPLE_BINS) $(MICRO_BINS)
	@set -e; for d in $(STANDALONE_EXAMPLE_DIRS); do \
		$(MAKE) -C $$d CC="$(CC)$(if $(SANITIZE), -fsanitize=$(SANITIZE))"; \
	done

example/micro/01-hello/hello: $(LIB_NAME) example/micro/01-hello/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/01-hello/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/02-routes/routes: $(LIB_NAME) example/micro/02-routes/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/02-routes/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/03-path-params/path-params: $(LIB_NAME) example/micro/03-path-params/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/03-path-params/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/04-query-params/query-params: $(LIB_NAME) example/micro/04-query-params/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/04-query-params/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/05-json/json: $(LIB_NAME) example/micro/05-json/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/05-json/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/06-orm-insert/orm-insert: $(LIB_NAME) example/micro/06-orm-insert/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/06-orm-insert/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/07-orm-query/orm-query: $(LIB_NAME) example/micro/07-orm-query/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/07-orm-query/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/08-orm-update-delete/orm-update-delete: $(LIB_NAME) example/micro/08-orm-update-delete/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/08-orm-update-delete/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/09-html-builder/html-builder: $(LIB_NAME) example/micro/09-html-builder/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/09-html-builder/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/10-static-files/static-files: $(LIB_NAME) example/micro/10-static-files/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/10-static-files/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/11-jwt-auth/jwt-auth: $(LIB_NAME) example/micro/11-jwt-auth/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/11-jwt-auth/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/12-middleware/middleware: $(LIB_NAME) example/micro/12-middleware/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/12-middleware/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/13-nuke-db/nuke-db: $(LIB_NAME) example/micro/13-nuke-db/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/13-nuke-db/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/14-websocket/websocket: $(LIB_NAME) example/micro/14-websocket/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/14-websocket/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/15-pqc-tls/pqc-tls: $(LIB_NAME) example/micro/15-pqc-tls/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/15-pqc-tls/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/18-https-hello/https-hello: $(LIB_NAME) example/micro/18-https-hello/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/18-https-hello/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/16-rdbms-auto/rdbms-auto: $(LIB_NAME) example/micro/16-rdbms-auto/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/16-rdbms-auto/main.c $(LIB_NAME) $(APP_LIBS)

example/micro/17-blog-crud/blog-crud: $(LIB_NAME) example/micro/17-blog-crud/main.c
	$(CC) $(CFLAGS) -o $@ example/micro/17-blog-crud/main.c $(LIB_NAME) $(APP_LIBS)

clean-examples:
	rm -f $(EXAMPLE_BINS) $(MICRO_BINS)

test_http_chunked: $(LIB_NAME) tests/test_http_chunked.c
	$(CC) $(CFLAGS) -o test_http_chunked tests/test_http_chunked.c $(LIB_NAME) $(LIBS)
	./test_http_chunked

# Fails one realloc() inside libcwist via the linker's --wrap, so it needs
# ld/lld (Linux); on Apple ld the test is built unwrapped and reports a skip.
# -fno-lto keeps LTO from resolving realloc() before the wrap applies.
ifeq ($(UNAME_S),Darwin)
CHUNKED_ALLOC_WRAP =
else
CHUNKED_ALLOC_WRAP = -fno-lto -DCWIST_TEST_WRAP_REALLOC $(call wrap_flag,realloc)
endif
test_http_chunked_alloc_failure: $(LIB_NAME) tests/test_http_chunked_alloc_failure.c
	$(CC) $(CFLAGS) $(CHUNKED_ALLOC_WRAP) -o test_http_chunked_alloc_failure tests/test_http_chunked_alloc_failure.c $(LIB_NAME) $(LIBS)
	./test_http_chunked_alloc_failure

test_http_client: $(LIB_NAME) tests/test_http_client.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_sstring_assign_len) $(call wrap_flag,cwist_http_header_add) -o test_http_client tests/test_http_client.c $(LIB_NAME) $(LIBS)
	./test_http_client

test_static_and_range: $(LIB_NAME) tests/test_static_and_range.c
	$(CC) $(CFLAGS) -o test_static_and_range tests/test_static_and_range.c $(LIB_NAME) $(LIBS)
	./test_static_and_range

# Static files the RAM cache refuses stream from disk (#1576); the startup
# scan does not follow directory symlinks (#1580). Both server modes.
test_static_disk: $(LIB_NAME) tests/test_static_disk.c
	$(CC) $(CFLAGS) -o test_static_disk tests/test_static_disk.c $(LIB_NAME) $(LIBS)
	./test_static_disk
	CWIST_C1M_MODE=0 ./test_static_disk

test_session: $(LIB_NAME) tests/test_session.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,read) $(call wrap_flag,cwist_alloc) $(call wrap_flag,cJSON_AddStringToObject) -o test_session tests/test_session.c $(LIB_NAME) $(LIBS)
	./test_session

test_csrf: $(LIB_NAME) tests/test_csrf.c
	$(CC) $(CFLAGS) -o test_csrf tests/test_csrf.c $(LIB_NAME) $(LIBS)
	./test_csrf

test_cookie: $(LIB_NAME) tests/test_cookie.c
	$(CC) $(CFLAGS) -o test_cookie tests/test_cookie.c $(LIB_NAME) $(LIBS)
	./test_cookie

test_multipart: $(LIB_NAME) tests/test_multipart.c
	$(CC) $(CFLAGS) -o test_multipart tests/test_multipart.c $(LIB_NAME) $(LIBS)
	./test_multipart

ifeq ($(CWIST_WEBRTC),1)
test_webrtc: $(LIB_NAME) $(USRSCTP_LIB) tests/test_webrtc.c
	$(CC) $(CFLAGS) -o test_webrtc tests/test_webrtc.c $(LIB_NAME) $(LIBS)
	./test_webrtc

test_livemsg_webrtc: $(LIB_NAME) $(USRSCTP_LIB) tests/test_livemsg_webrtc.c
	$(CC) $(CFLAGS) -o test_livemsg_webrtc tests/test_livemsg_webrtc.c $(LIB_NAME) $(LIBS)
	./test_livemsg_webrtc

# Loopback DataChannel benchmark: idle cost, throughput, RTT. Not part of
# `make test`; run ./bench_webrtc [small_count] [large_count] after building.
bench_webrtc: $(LIB_NAME) $(USRSCTP_LIB) tests/bench_webrtc.c
	$(CC) $(CFLAGS) -o bench_webrtc tests/bench_webrtc.c $(LIB_NAME) $(LIBS)

# Real-browser interop: starts example/webrtc and drives headless Chromium
# against it (tests/browser/webrtc_chromium.mjs). Needs chromium and Node >= 22;
# not part of `make test`. Uses port 8080.
test_webrtc_browser: $(LIB_NAME) $(USRSCTP_LIB)
	$(MAKE) -C example/webrtc
	@(cd example/webrtc && exec env CWIST_WORKERS=1 ./webrtc-server > /dev/null 2>&1) & pid=$$!; \
	sleep 1; \
	node tests/browser/webrtc_chromium.mjs http://localhost:8080/; rc=$$?; \
	kill $$pid 2>/dev/null; wait $$pid 2>/dev/null; \
	exit $$rc

.PHONY: test_webrtc test_livemsg_webrtc bench_webrtc test_webrtc_browser
else
# CWIST_WEBRTC=0: the module and its test are compiled out.
test_webrtc test_livemsg_webrtc bench_webrtc test_webrtc_browser:
	@echo "CWIST_WEBRTC=0: skipping $@"

.PHONY: test_webrtc test_livemsg_webrtc bench_webrtc test_webrtc_browser
endif

test_waf: $(LIB_NAME) tests/test_waf.c
	$(CC) $(CFLAGS) -o test_waf tests/test_waf.c $(LIB_NAME) $(LIBS)
	./test_waf

ifeq ($(CWIST_DB),1)
test_db_pool: $(LIB_NAME) tests/test_db_pool.c
	$(CC) $(CFLAGS) -o test_db_pool tests/test_db_pool.c $(LIB_NAME) $(LIBS)
	./test_db_pool

test_db_memory: $(LIB_NAME) tests/test_db_memory.c
	$(CC) $(CFLAGS) -o test_db_memory tests/test_db_memory.c $(LIB_NAME) $(LIBS)
	./test_db_memory

test_db_sync: $(LIB_NAME) tests/test_db_sync.c
	$(CC) $(CFLAGS) -o test_db_sync tests/test_db_sync.c $(LIB_NAME) $(LIBS)
	./test_db_sync

test_db_sync_deadline: $(LIB_NAME) tests/test_db_sync_deadline.c
	$(CC) $(CFLAGS) -o test_db_sync_deadline tests/test_db_sync_deadline.c $(LIB_NAME) $(LIBS)
	./test_db_sync_deadline

test_pg: $(LIB_NAME) tests/test_pg.c
	$(CC) $(CFLAGS) -o test_pg tests/test_pg.c $(LIB_NAME) $(LIBS)
	./test_pg

test_mysql: $(LIB_NAME) tests/test_mysql.c
	$(CC) $(CFLAGS) -o test_mysql tests/test_mysql.c $(LIB_NAME) $(LIBS)
	./test_mysql
else
# CWIST_DB=0: the module and its tests are compiled out.
test_db_pool test_db_memory test_db_sync test_db_sync_deadline test_pg test_mysql:
	@echo "CWIST_DB=0: skipping $@"
endif

ifeq ($(CWIST_DB)$(CWIST_SQLITE_FTS5),11)
test_sqlite_fts5: $(LIB_NAME) tests/test_sqlite_fts5.c
	$(CC) $(CFLAGS) -o test_sqlite_fts5 tests/test_sqlite_fts5.c $(LIB_NAME) $(LIBS)
	./test_sqlite_fts5
else
test_sqlite_fts5:
	@echo "CWIST_DB=0 or CWIST_SQLITE_FTS5=0: skipping $@"
endif

test_redis: $(LIB_NAME) tests/test_redis.c
	$(CC) $(CFLAGS) -o test_redis tests/test_redis.c $(LIB_NAME) $(LIBS)
	./test_redis

test_sse: $(LIB_NAME) tests/test_sse.c
	$(CC) $(CFLAGS) -o test_sse tests/test_sse.c $(LIB_NAME) $(LIBS)
	./test_sse
	CWIST_C1M_MODE=0 ./test_sse

test_graphql: $(LIB_NAME) tests/test_graphql.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cJSON_AddItemToObject) $(call wrap_flag,cJSON_ReplaceItemViaPointer) $(call wrap_flag,cwist_sstring_assign) $(call wrap_flag,cwist_sstring_assign_len) -o test_graphql tests/test_graphql.c $(LIB_NAME) $(LIBS)
	./test_graphql

ifeq ($(CWIST_WS),1)
test_graphql_subscriptions: $(LIB_NAME) tests/test_graphql_subscriptions.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cJSON_AddItemToObject) $(call wrap_flag,cJSON_AddStringToObject) $(call wrap_flag,cwist_http_header_add) -o test_graphql_subscriptions tests/test_graphql_subscriptions.c $(LIB_NAME) $(LIBS)
	./test_graphql_subscriptions

test_graphql_ws_full_gc: $(LIB_NAME) tests/test_graphql_ws_full_gc.c
	$(CC) $(CFLAGS) -o test_graphql_ws_full_gc tests/test_graphql_ws_full_gc.c $(LIB_NAME) $(LIBS)
	./test_graphql_ws_full_gc
else
# CWIST_WS=0: graphql_ws.c rides on websocket_async, so its test is compiled out.
test_graphql_subscriptions:
	@echo "CWIST_WS=0: skipping $@"

test_graphql_ws_full_gc:
	@echo "CWIST_WS=0: skipping $@"
endif

test_core_hardening: $(LIB_NAME) tests/test_core_hardening.c
	$(CC) $(CFLAGS) -o test_core_hardening tests/test_core_hardening.c $(LIB_NAME) $(LIBS)
	./test_core_hardening

cli:
	chmod +x tools/cli/cwist
	@echo "CLI ready: ./tools/cli/cwist"

test_scheduler: $(LIB_NAME) tests/test_scheduler.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_alloc) $(call wrap_flag,cwist_realloc) -o test_scheduler tests/test_scheduler.c $(LIB_NAME) $(LIBS)
	./test_scheduler

ifeq ($(CWIST_NATS),1)
test_durable_queue: $(LIB_NAME) tests/test_durable_queue.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_strndup) -o test_durable_queue tests/test_durable_queue.c $(LIB_NAME) $(LIBS)
	./test_durable_queue
else
# CWIST_NATS=0: the NATS backend and its test are compiled out.
test_durable_queue:
	@echo "CWIST_NATS=0: skipping $@"
endif

# --wrap of the monotonic clock drives the async receive deadlines (#1520);
# without ld --wrap (Apple ld) those checks report a skip.
test_http_pipeline: $(LIB_NAME) tests/test_http_pipeline.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_fast_monotonic_sec) -o $@ tests/test_http_pipeline.c $(LIB_NAME) $(LIBS)
	./$@

test_http_fairness: $(LIB_NAME) tests/test_http_fairness.c
	$(CC) $(CFLAGS) -o $@ tests/test_http_fairness.c $(LIB_NAME) $(LIBS)
	./$@
	CWIST_TEST_HALF_CLOSE=1 ./$@
	CWIST_TEST_HALF_CLOSE=1 CWIST_TEST_TRUNCATED=1 ./$@
	CWIST_TEST_DESTROY_PENDING=1 ./$@

test_proxy: $(LIB_NAME) tests/test_proxy.c
	$(CC) $(CFLAGS) -o test_proxy tests/test_proxy.c $(LIB_NAME) $(LIBS)
	./test_proxy
	CWIST_C1M_MODE=0 ./test_proxy

test_proxy_transport: $(LIB_NAME) tests/test_proxy_transport.c
	$(CC) $(CFLAGS) -o test_proxy_transport tests/test_proxy_transport.c $(LIB_NAME) $(LIBS)
	./test_proxy_transport

test_async_defer: $(LIB_NAME) tests/test_async_defer.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_sstring_assign) $(call wrap_flag,cwist_sstring_assign_len) -o test_async_defer tests/test_async_defer.c $(LIB_NAME) $(LIBS)
	./test_async_defer
	CWIST_C1M_MODE=0 ./test_async_defer

test_async_after_shutdown: $(LIB_NAME) tests/test_async_after_shutdown.c
	$(CC) $(CFLAGS) -o test_async_after_shutdown tests/test_async_after_shutdown.c $(LIB_NAME) $(LIBS)
	./test_async_after_shutdown

test_async_listener_rearm: $(LIB_NAME) tests/test_async_listener_rearm.c
	$(CC) $(CFLAGS) -ffunction-sections -fdata-sections -fno-lto -Wl,--gc-sections \
	    -o test_async_listener_rearm tests/test_async_listener_rearm.c $(LIB_NAME) $(LIBS)
	./test_async_listener_rearm

test_async_file_park: $(LIB_NAME) tests/test_async_file_park.c
	$(CC) $(CFLAGS) -o test_async_file_park tests/test_async_file_park.c $(LIB_NAME) $(LIBS)
	./test_async_file_park

test_test_client: $(LIB_NAME) tests/test_test_client.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_sstring_assign) $(call wrap_flag,ftell) -o test_test_client tests/test_test_client.c $(LIB_NAME) $(LIBS)
	./test_test_client

test_openapi: $(LIB_NAME) tests/test_openapi.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_sstring_assign) -o test_openapi tests/test_openapi.c $(LIB_NAME) $(LIBS)
	./test_openapi

test_otel: $(LIB_NAME) tests/test_otel.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_http_header_add) -o test_otel tests/test_otel.c $(LIB_NAME) $(LIBS)
	./test_otel

test_multiport: $(LIB_NAME) tests/test_multiport.c
	$(CC) $(CFLAGS) -o test_multiport tests/test_multiport.c $(LIB_NAME) $(LIBS)
	./test_multiport

test_route_ctx: $(LIB_NAME) tests/test_route_ctx.c
	$(CC) $(CFLAGS) -o test_route_ctx tests/test_route_ctx.c $(LIB_NAME) $(LIBS)
	./test_route_ctx

test_binding_api: $(LIB_NAME) tests/test_binding_api.c
	$(CC) $(CFLAGS) -o test_binding_api tests/test_binding_api.c $(LIB_NAME) $(LIBS)
	./test_binding_api

test_binding_api_ext: $(LIB_NAME) tests/test_binding_api_ext.c
	$(CC) $(CFLAGS) -o test_binding_api_ext tests/test_binding_api_ext.c $(LIB_NAME) $(LIBS)
	./test_binding_api_ext

test_middleware_ctx: $(LIB_NAME) tests/test_middleware_ctx.c
	$(CC) $(CFLAGS) -o test_middleware_ctx tests/test_middleware_ctx.c $(LIB_NAME) $(LIBS)
	./test_middleware_ctx

ifeq ($(CWIST_JWT),1)
test_builtin_mw_chain: $(LIB_NAME) tests/test_builtin_mw_chain.c
	$(CC) $(CFLAGS) -o test_builtin_mw_chain tests/test_builtin_mw_chain.c $(LIB_NAME) $(LIBS)
	./test_builtin_mw_chain
else
# CWIST_JWT=0: the chain test signs tokens with the compiled-out jwt module.
test_builtin_mw_chain:
	@echo "CWIST_JWT=0: skipping $@"
endif

test_grpc: $(LIB_NAME) tests/test_grpc.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_sstring_assign_len) $(call wrap_flag,cwist_alloc) $(call wrap_flag,cwist_http_header_add) -o test_grpc tests/test_grpc.c $(LIB_NAME) $(LIBS)
	./test_grpc

test_grpc_append_error: $(LIB_NAME) tests/test_grpc_append_error.c
	$(CC) $(CFLAGS) -o test_grpc_append_error tests/test_grpc_append_error.c $(LIB_NAME) $(LIBS)
	./test_grpc_append_error

test_grpc_route_alloc: $(LIB_NAME) tests/test_grpc_route_alloc.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) $(call wrap_flag,cwist_alloc) -o test_grpc_route_alloc tests/test_grpc_route_alloc.c $(LIB_NAME) $(LIBS)
	./test_grpc_route_alloc

test_grpc_health_alloc: CFLAGS += -fno-lto
test_grpc_health_alloc: $(LIB_NAME) tests/test_grpc_health_alloc.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_alloc) -o test_grpc_health_alloc tests/test_grpc_health_alloc.c $(LIB_NAME) $(LIBS)
	./test_grpc_health_alloc

test_grpc_stream: $(LIB_NAME) tests/test_grpc_stream.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_alloc) -o test_grpc_stream tests/test_grpc_stream.c $(LIB_NAME) $(LIBS)
	./test_grpc_stream

test_grpc_client: $(LIB_NAME) tests/test_grpc_client.c
	$(CC) $(CFLAGS) -o test_grpc_client tests/test_grpc_client.c $(LIB_NAME) $(LIBS)
	./test_grpc_client

test_grpc_client_headers: $(LIB_NAME) tests/test_grpc_client_headers.c
	$(CC) $(CFLAGS) -o test_grpc_client_headers tests/test_grpc_client_headers.c $(LIB_NAME) $(LIBS)
	./test_grpc_client_headers

test_grpc_client_padding: $(LIB_NAME) tests/test_grpc_client_padding.c
	$(CC) $(CFLAGS) -o test_grpc_client_padding tests/test_grpc_client_padding.c $(LIB_NAME) $(LIBS)
	./test_grpc_client_padding

test_grpc_client_frame_limit: $(LIB_NAME) tests/test_grpc_client_frame_limit.c
	$(CC) $(CFLAGS) -o test_grpc_client_frame_limit tests/test_grpc_client_frame_limit.c $(LIB_NAME) $(LIBS)
	./test_grpc_client_frame_limit

test_grpc_client_settings_ack: $(LIB_NAME) tests/test_grpc_client_settings_ack.c
	$(CC) $(CFLAGS) -o test_grpc_client_settings_ack tests/test_grpc_client_settings_ack.c $(LIB_NAME) $(LIBS)
	./test_grpc_client_settings_ack

test_grpc_client_windows: $(LIB_NAME) tests/test_grpc_client_windows.c
	$(CC) $(CFLAGS) -o test_grpc_client_windows tests/test_grpc_client_windows.c $(LIB_NAME) $(LIBS)
	./test_grpc_client_windows

test_grpc_channel: $(LIB_NAME) tests/test_grpc_channel.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_alloc) -o test_grpc_channel tests/test_grpc_channel.c $(LIB_NAME) $(LIBS)
	./test_grpc_channel

test_dispatch_memory: $(LIB_NAME) tests/test_dispatch_memory.c
	$(CC) $(CFLAGS) -o test_dispatch_memory tests/test_dispatch_memory.c $(LIB_NAME) $(LIBS)
	./test_dispatch_memory

test_gc_ebr_release: $(LIB_NAME) tests/test_gc_ebr_release.c
	$(CC) $(CFLAGS) -o test_gc_ebr_release tests/test_gc_ebr_release.c $(LIB_NAME) $(LIBS)
	./test_gc_ebr_release

test_full_gc_toggle_hardening: $(LIB_NAME) tests/test_full_gc_toggle_hardening.c
	$(CC) $(CFLAGS) -o test_full_gc_toggle_hardening tests/test_full_gc_toggle_hardening.c $(LIB_NAME) $(LIBS)
	./test_full_gc_toggle_hardening

test_gc_job_handoff: $(LIB_NAME) tests/test_gc_job_handoff.c
	$(CC) $(CFLAGS) -o $@ tests/test_gc_job_handoff.c $(LIB_NAME) $(LIBS)
	./$@
	./$@ nogc
	./$@ runtime
	$(CC) $(CFLAGS) -DNDEBUG -o $@ tests/test_gc_job_handoff.c $(LIB_NAME) $(LIBS)
	./$@
	./$@ nogc

test_conn_registry: $(LIB_NAME) tests/test_conn_registry.c
	$(CC) $(CFLAGS) -o test_conn_registry tests/test_conn_registry.c $(LIB_NAME) $(LIBS)
	./test_conn_registry

test_https_full_gc: $(LIB_NAME) tests/test_https_full_gc.c
	$(CC) $(CFLAGS) -o test_https_full_gc tests/test_https_full_gc.c $(LIB_NAME) $(LIBS)
	./test_https_full_gc

test_full_gc_sweep: $(LIB_NAME) tests/test_full_gc_sweep.c
	$(CC) $(CFLAGS) -o test_full_gc_sweep tests/test_full_gc_sweep.c $(LIB_NAME) $(LIBS)
	./test_full_gc_sweep

test_full_gc_tracking: $(LIB_NAME) tests/test_full_gc_tracking.c
	$(CC) $(CFLAGS) -o test_full_gc_tracking tests/test_full_gc_tracking.c $(LIB_NAME) $(LIBS)
	./test_full_gc_tracking

test_io_queue_full_gc: $(LIB_NAME) tests/test_io_queue_full_gc.c
	$(CC) $(CFLAGS) -o test_io_queue_full_gc tests/test_io_queue_full_gc.c $(LIB_NAME) $(LIBS)
	./test_io_queue_full_gc

test_io_queue_stop: $(LIB_NAME) tests/test_io_queue_stop.c
	$(CC) $(CFLAGS) -o $@ tests/test_io_queue_stop.c $(LIB_NAME) $(LIBS)
	./$@

# Manual short-lived-worker probe (not part of `make test`).
bench_io_queue_threads: $(LIB_NAME) tests/bench_io_queue_threads.c
	$(CC) $(CFLAGS) -o $@ tests/bench_io_queue_threads.c $(LIB_NAME) $(LIBS)

test_full_gc_ownership_handoff: $(LIB_NAME) tests/test_full_gc_ownership_handoff.c
	$(CC) $(CFLAGS) -o test_full_gc_ownership_handoff tests/test_full_gc_ownership_handoff.c $(LIB_NAME) $(LIBS)
	./test_full_gc_ownership_handoff

test_defer_free: $(LIB_NAME) tests/test_defer_free.c
	$(CC) $(CFLAGS) -o test_defer_free tests/test_defer_free.c $(LIB_NAME) $(LIBS)
	./test_defer_free

test_malloc_intercept: $(LIB_NAME) tests/test_malloc_intercept.c
	$(CC) $(CFLAGS) -o test_malloc_intercept tests/test_malloc_intercept.c $(LIB_NAME) $(LIBS)
	./test_malloc_intercept

# Manual throughput probe (not part of `make test`): quantifies the cost of
# CWIST_INTERCEPT_MALLOC's fallback path against a plain, unshimmed
# malloc/free baseline, with full-GC both off and on. See the file's
# header comment for how to read the numbers.
bench_malloc_intercept: $(LIB_NAME) tests/bench_malloc_intercept.c
	$(CC) $(CFLAGS) -o bench_malloc_intercept tests/bench_malloc_intercept.c $(LIB_NAME) $(LIBS)

bench_malloc_intercept_baseline: tests/bench_malloc_intercept.c
	$(CC) $(CFLAGS) -DBASELINE -o bench_malloc_intercept_baseline tests/bench_malloc_intercept.c

# Full-GC pending-set cost vs live-set size and thread count (issue #65).
# Manual probe, not part of `make test`: ./bench_full_gc_tracking on|off [iterations]
bench_full_gc_tracking: $(LIB_NAME) tests/bench_full_gc_tracking.c
	$(CC) $(CFLAGS) -o bench_full_gc_tracking tests/bench_full_gc_tracking.c $(LIB_NAME) $(LIBS)

test_proto_gen: $(LIB_NAME) tests/test_proto_gen.c tests/test_proto_gen_sample.proto
	./tools/cli/cwist proto tests/test_proto_gen_sample.proto --output tests/test_proto_gen_sample.cwist.pb.h
	$(CC) $(CFLAGS) -Itests -o test_proto_gen tests/test_proto_gen.c $(LIB_NAME) $(LIBS)
	./test_proto_gen

# Descriptor-set input: hand-encode a FileDescriptorSet (no protoc needed in
# CI), generate from it, and prove byte-identical output against the text path
# plus a full encode/decode round trip of the generated code.
test_proto_desc: $(LIB_NAME) tests/test_proto_gen.c tests/make_sample_descriptor.py
	python3 tests/make_sample_descriptor.py tests/test_proto_gen_sample.pb
	./tools/cli/cwist proto tests/test_proto_gen_sample.pb --output tests/test_proto_gen_desc_sample.cwist.pb.h
	./tools/cli/cwist proto tests/test_proto_gen_sample.proto --output tests/test_proto_gen_sample.cwist.pb.h
	diff tests/test_proto_gen_sample.cwist.pb.h tests/test_proto_gen_desc_sample.cwist.pb.h
	$(CC) $(CFLAGS) -Itests -DPROTO_GEN_SAMPLE_HEADER='"test_proto_gen_desc_sample.cwist.pb.h"' -o test_proto_desc tests/test_proto_gen.c $(LIB_NAME) $(LIBS)
	./test_proto_desc

test_css_composer: $(LIB_NAME) tests/test_css_composer.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_alloc) -o test_css_composer tests/test_css_composer.c $(LIB_NAME) $(LIBS)
	./test_css_composer

# The following seven had a tests/test_*.c file with no Makefile rule at
# all (so no CI coverage, ever) until scripts/ci/check_test_wiring.py
# caught the gap - all seven build and pass as-is, just never wired in.
test_cwist: $(LIB_NAME) tests/test_cwist.c
	$(CC) $(CFLAGS) -o test_cwist tests/test_cwist.c $(LIB_NAME) $(LIBS)
	./test_cwist

test_html_builder: $(LIB_NAME) tests/test_html_builder.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cwist_alloc) -o test_html_builder tests/test_html_builder.c $(LIB_NAME) $(LIBS)
	./test_html_builder

test_html_component: $(LIB_NAME) tests/test_html_component.c
	$(CC) $(CFLAGS) -o test_html_component tests/test_html_component.c $(LIB_NAME) $(LIBS)
	./test_html_component

test_html_response: $(LIB_NAME) tests/test_html_response.c
	$(CC) $(CFLAGS) -o test_html_response tests/test_html_response.c $(LIB_NAME) $(LIBS)
	./test_html_response

test_latin_square: $(LIB_NAME) tests/test_latin_square.c src/core/design/latin_square.c src/core/design/latin_square.h
	$(CC) $(CFLAGS) -o $@ tests/test_latin_square.c $(LIB_NAME) $(LIBS)
	./$@

test_bdr_privacy: $(LIB_NAME) tests/test_bdr_privacy.c src/core/design/latin_square.h
	$(CC) $(CFLAGS) -o $@ tests/test_bdr_privacy.c $(LIB_NAME) $(LIBS)
	./$@

test_bdr_learn: $(LIB_NAME) tests/test_bdr_learn.c
	$(CC) $(CFLAGS) -o $@ tests/test_bdr_learn.c $(LIB_NAME) $(LIBS)
	./$@

test_assets: $(LIB_NAME) tests/test_assets.c
	$(CC) $(CFLAGS) -o test_assets tests/test_assets.c $(LIB_NAME) $(LIBS)
	./test_assets

test_html_parity: $(LIB_NAME) tests/test_html_parity.c tests/html_views_shared.h
	$(CC) $(CFLAGS) -o test_html_parity tests/test_html_parity.c $(LIB_NAME) $(LIBS)
	./test_html_parity

test_http2_flow_control: $(LIB_NAME) tests/test_http2_flow_control.c
	$(CC) $(CFLAGS) -o test_http2_flow_control tests/test_http2_flow_control.c $(LIB_NAME) $(LIBS)
	./test_http2_flow_control

test_quic_flow_control: $(LIB_NAME) tests/test_quic_flow_control.c
	$(CC) $(CFLAGS) -o test_quic_flow_control tests/test_quic_flow_control.c $(LIB_NAME) $(LIBS)
	./test_quic_flow_control

test_idle_reaper: $(LIB_NAME) tests/test_idle_reaper.c
	$(CC) $(CFLAGS) -o test_idle_reaper tests/test_idle_reaper.c $(LIB_NAME) $(LIBS)
	./test_idle_reaper

test_linux_writer_fast: $(LIB_NAME) tests/test_linux_writer_fast.c
	$(CC) $(CFLAGS) -o test_linux_writer_fast tests/test_linux_writer_fast.c $(LIB_NAME) $(LIBS)
	./test_linux_writer_fast

ifeq ($(CWIST_DB),1)
test_orm_socket: $(LIB_NAME) tests/test_orm_socket.c
	$(CC) $(CFLAGS) $(TEST_WRAP_CFLAGS) -fno-lto $(call wrap_flag,cJSON_AddItemToObject) $(call wrap_flag,cJSON_AddObjectToObject) $(call wrap_flag,cJSON_AddNumberToObject) $(call wrap_flag,cJSON_AddStringToObject) -o test_orm_socket tests/test_orm_socket.c $(LIB_NAME) $(LIBS)
	./test_orm_socket

test_orm_socket_sigpipe: $(LIB_NAME) tests/test_orm_socket_sigpipe.c
	$(CC) $(CFLAGS) -o $@ tests/test_orm_socket_sigpipe.c $(LIB_NAME) $(LIBS)
	./$@
else
# CWIST_DB=0: the module and its tests are compiled out.
test_orm_socket test_orm_socket_sigpipe:
	@echo "CWIST_DB=0: skipping $@"
endif

ifeq ($(CWIST_HTTP3),1)
test_webtransport: $(LIB_NAME) tests/test_webtransport.c
	$(CC) $(CFLAGS) -o test_webtransport tests/test_webtransport.c $(LIB_NAME) $(LIBS)
	./test_webtransport

test_webtransport_client_api: $(LIB_NAME) tests/test_webtransport_client_api.c
	$(CC) $(CFLAGS) -o $@ tests/test_webtransport_client_api.c $(LIB_NAME) $(LIBS)
	./$@
else
# CWIST_HTTP3=0: WebTransport rides on HTTP/3, so its tests are compiled out.
test_webtransport test_webtransport_client_api:
	@echo "CWIST_HTTP3=0: skipping $@"
endif

# Raw datagrams next to WebTransport on one client connection (#604): needs
# both WebTransport roles on the session-API lsquic.
ifeq ($(CWIST_HTTP3)$(CWIST_HAVE_LSQUIC_WT)$(if $(filter client,$(CWIST_WT_ROLES)),c)$(if $(filter server,$(CWIST_WT_ROLES)),s),11cs)
test_http3_datagram_channel: $(LIB_NAME) tests/test_http3_datagram_channel.c
	$(CC) $(CFLAGS) -o $@ tests/test_http3_datagram_channel.c $(LIB_NAME) $(LIBS)
	./$@
else
test_http3_datagram_channel:
	@echo "needs HTTP/3 with both WebTransport roles: skipping $@"
endif

# WebTransport server end to end: tests/webtransport_echo_server driven by
# an aioquic client (pip install aioquic). Needs CWIST_WEBTRANSPORT=server and
# runs on the stock lsquic backend (main's pin).
ifeq ($(CWIST_HTTP3),1)
webtransport_echo_server: $(LIB_NAME) tests/webtransport_echo_server.c
	$(CC) $(CFLAGS) -o $@ tests/webtransport_echo_server.c $(LIB_NAME) $(LIBS)
else
# CWIST_HTTP3=0: WebTransport rides on HTTP/3, so the echo server is compiled out.
webtransport_echo_server:
	@echo "CWIST_HTTP3=0: skipping $@"
endif

PYTHON ?= python3
HTTP3_MIGRATION_ARGS ?=
.PHONY: http3-migration-e2e
ifeq ($(CWIST_HTTP3),1)
http3_migration_server: $(LIB_NAME) tests/http3_migration_server.c
	$(CC) $(CFLAGS) -o $@ tests/http3_migration_server.c $(LIB_NAME) $(LIBS)

http3-migration-e2e: http3_migration_server
	$(PYTHON) scripts/ci/http3_migration_e2e.py ./http3_migration_server $(HTTP3_MIGRATION_ARGS)
else
http3-migration-e2e:
	@echo "CWIST_HTTP3=0: skipping $@"
endif

webtransport-e2e: webtransport_echo_server
ifeq ($(CWIST_HAVE_LSQUIC_WT),1)
	@echo "webtransport-e2e: skipped: lib/lsquic has lsquic_wt.h, whose session API negotiates newer WebTransport drafts than aioquic's draft-02"
else
	$(PYTHON) scripts/ci/webtransport_e2e.py ./webtransport_echo_server \
		example/othello-web/server.crt example/othello-web/server.key
endif


# ---------------------------------------------------------------------------
# Source formatting (clang-format; rules and their rationale in .clang-format)
#
# Scoped to the trees CWIST owns.  lib/ is vendored and carries its own
# .clang-format with DisableFormat, so it stays untouched either way.
# ---------------------------------------------------------------------------
# Tracked files only: `make test` drops generated headers (tests/*.cwist.pb.h)
# into these trees, and a plain find would format build output and then fail
# format-check on it.
FORMAT_DIRS := src include tests example benchmarks
FORMAT_FILES := $(shell git ls-files $(FORMAT_DIRS) 2>/dev/null | grep -E '\.(c|h)$$' \
                  || find $(FORMAT_DIRS) -type f \( -name '*.c' -o -name '*.h' \) | sort)

# --- Tutorial compile gate ---------------------------------------------------
# Builds (but does not run) every tutorials/*/main.c and compiles the C blocks
# in docs/tutorial/cwist_tutorial.md, so API changes that break the tutorials
# fail CI instead of shipping. See scripts/ci/check_tutorials.py.
TUTORIALS_BUILD_DIR = build-tutorials

.PHONY: tutorials-check
tutorials-check: $(LIB_NAME)
	python3 scripts/ci/check_tutorials.py --cc "$(CC)" --cflags "$(CFLAGS)" \
		--lib $(LIB_NAME) --libs "$(LIBS)" --out $(TUTORIALS_BUILD_DIR)

.PHONY: format format-check

format:
	@clang-format -i $(FORMAT_FILES)
	@echo "clang-format: reformatted $(words $(FORMAT_FILES)) files in $(FORMAT_DIRS)"

format-check:
	@clang-format --dry-run --Werror $(FORMAT_FILES)
	@echo "clang-format: $(words $(FORMAT_FILES)) files already conform"
