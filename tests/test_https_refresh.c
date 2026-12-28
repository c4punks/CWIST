/* Exercise the configuration APIs without a listener or a TLS handshake.
 * Include the implementation to inspect the private SNI and CA state. */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/app.h>
#include <cwist/security/tls/ech.h>
#include <cwist/net/http/https.h>
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef CWIST_TLS_MBEDTLS
/* The shim has no public getter for the server's client verification mode. */
#include "../src/security/tls/backend_mbedtls.c"
#else
#include <openssl/hpke.h>

static bool reject_ech, reject_ocsp;
static SSL_CTX *ech_target, *ocsp_target;

static int install_ech(SSL_CTX *ctx, const SSL_ECH_KEYS *keys) {
    if (reject_ech || !SSL_CTX_set1_ech_keys(ctx, keys)) return 0;
    ech_target = ctx;
    return 1;
}

static int install_ocsp(SSL_CTX *ctx, const uint8_t *der, size_t len) {
    if (reject_ocsp || !SSL_CTX_set_ocsp_response(ctx, der, len)) return 0;
    ocsp_target = ctx;
    return 1;
}

#define SSL_CTX_set1_ech_keys install_ech
#define SSL_CTX_set_ocsp_response install_ocsp
#endif
#include "../src/net/http/https.c"

#define CERT "example/othello-web/server.crt"
#define KEY "example/othello-web/server.key"

static const uint8_t staple[] = {0x30, 0x03, 0x0a, 0x01, 0x00};

static void expect_ok(cwist_error_t err) {
    assert(cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
}

static void expect_error(cwist_error_t err) {
    assert(!cwist_error_is_ok(&err));
    cwist_error_dispose(&err);
}

static void configure_extensions(cwist_app *app) {
#ifdef CWIST_TLS_MBEDTLS
    expect_error(cwist_app_use_ech(app, KEY, CERT));
    expect_error(cwist_https_set_ocsp_response(app->ssl_ctx, staple, sizeof(staple)));
#else
    EVP_HPKE_KEY key;
    EVP_HPKE_KEY_zero(&key);
    assert(EVP_HPKE_KEY_generate(&key, EVP_hpke_x25519_hkdf_sha256()));
    uint8_t *config = NULL;
    size_t len = 0;
    assert(SSL_marshal_ech_config(&config, &len, 1, &key, "public.example.test", 64));
    SSL_ECH_KEYS *keys = SSL_ECH_KEYS_new();
    assert(keys && SSL_ECH_KEYS_add(keys, 1, config, len, &key));
    assert(cwist_https_set_ech_keys(app->ssl_ctx, keys));
    SSL_ECH_KEYS_free(keys);
    EVP_HPKE_KEY_cleanup(&key);
    OPENSSL_free(config);
    expect_ok(cwist_https_set_ocsp_response(app->ssl_ctx, staple, sizeof(staple)));
#endif
}

static void check_ca(SSL_CTX *ctx, bool required) {
#ifdef CWIST_TLS_MBEDTLS
    assert(ctx->ca_cert && ctx->ca_cert->crt.raw.len);
    assert(ctx->conf.MBEDTLS_PRIVATE(authmode) ==
           (required ? MBEDTLS_SSL_VERIFY_REQUIRED : MBEDTLS_SSL_VERIFY_OPTIONAL));
#else
    int mode = SSL_VERIFY_PEER | (required ? SSL_VERIFY_FAIL_IF_NO_PEER_CERT : 0);
    assert(SSL_CTX_get_verify_mode(ctx) == mode);
    assert(sk_X509_NAME_num(SSL_CTX_get_client_CA_list(ctx)) == 1);
    STACK_OF(X509_OBJECT) *store = X509_STORE_get1_objects(SSL_CTX_get_cert_store(ctx));
    assert(store && sk_X509_OBJECT_num(store) == 1);
    sk_X509_OBJECT_pop_free(store, X509_OBJECT_free);
#endif
}

static void check_policy(cwist_app *app, bool required) {
    cwist_https_context_ext *ext = cwist_https_ext(app->ssl_ctx);
    assert(ext && ext->client_verify_enabled && ext->client_ca_file);
    assert(ext->require_client_cert == required);
    assert(ext->pub.http2_enabled == (app->use_https2 || app->use_https3));
    assert(ext->pub.http3_enabled == app->use_https3);
    assert(!strcmp(ext->cert_path, app->cert_path) && !strcmp(ext->key_path, app->key_path));
    check_ca(ext->pub.ctx, required);
    assert(ext->sni_head && !strcmp(ext->sni_head->hostname, "host.example.test"));
    check_ca(ext->sni_head->ssl_ctx, required);
#ifdef CWIST_TLS_MBEDTLS
    const char *first = ext->pub.http2_enabled ? "h2" : "http/1.1";
    assert(!strcmp(ext->pub.ctx->alpn_list[0], first));
    assert(!strcmp(ext->sni_head->ssl_ctx->alpn_list[0], first));
#else
    assert(ext->ech_keys);
    assert(ext->ocsp_len == sizeof(staple) && !memcmp(ext->ocsp_der, staple, sizeof(staple)));
#endif
}

static void check_settings(cwist_app *app, bool required) {
    check_policy(app, required);
#ifndef CWIST_TLS_MBEDTLS
    /* Both setters must have run on the newly installed context. */
    assert(ech_target == app->ssl_ctx->ctx && ocsp_target == app->ssl_ctx->ctx);
#endif
}

/* The application and any SSL objects created before the refresh each keep
 * their own references. Reapplying a path owned by the app is valid too. */
static void test_refresh(void) {
    cwist_app *app = cwist_app_create();
    assert(app);
    expect_ok(cwist_app_use_https2(app, false));
    expect_ok(cwist_app_use_https(app, CERT, KEY));
    expect_ok(cwist_https_add_sni_cert(app->ssl_ctx, "host.example.test", CERT, KEY));
    configure_extensions(app);
    expect_ok(cwist_https_set_client_ca(app->ssl_ctx, CERT, true));
    check_settings(app, true);

    size_t pending = cwist_gc_scope_pending_count();
    SSL *held = SSL_new(app->ssl_ctx->ctx);
    SSL *held_sni = SSL_new(cwist_https_ext(app->ssl_ctx)->sni_head->ssl_ctx);
    assert(held && held_sni);
    void *ticket = app->ssl_ctx->ticket_key;
    expect_ok(cwist_app_use_https2(app, true));
    check_settings(app, true);
    assert(app->ssl_ctx->ticket_key == ticket);
    check_ca(SSL_get_SSL_CTX(held), true);
    check_ca(SSL_get_SSL_CTX(held_sni), true);
    SSL_free(held_sni);
    SSL_free(held);

    expect_ok(cwist_app_use_https2(app, true));
    check_settings(app, true);
    expect_ok(cwist_app_use_https(app, app->cert_path, app->key_path));
    check_settings(app, true);
    expect_ok(cwist_app_use_https(app, "./" CERT, "./" KEY));
    assert(!strcmp(app->cert_path, "./" CERT));
    check_settings(app, true);

    expect_ok(cwist_https_set_client_ca(app->ssl_ctx, CERT, false));
    expect_ok(cwist_app_use_https2(app, false));
    check_settings(app, false);
#ifdef CWIST_HTTP3
    expect_ok(cwist_app_use_https3(app, true));
    assert(app->h3_ctx && app->ssl_ctx->http2_enabled);
    check_settings(app, false);
    expect_ok(cwist_app_use_https3(app, true));
    check_settings(app, false);
    expect_ok(cwist_app_use_https3(app, false));
    assert(!app->h3_ctx);
#else
    expect_error(cwist_app_use_https3(app, true));
    assert(!app->use_https3 && !app->h3_ctx);
#endif
    check_settings(app, false);
    expect_ok(cwist_app_reload_tls(app, CERT, KEY));
    check_settings(app, false);
    assert(cwist_gc_scope_pending_count() == pending);
    cwist_app_destroy(app);
}

static void test_failed_refresh(void) {
    cwist_app *app = cwist_app_create();
    assert(app);
    char dir[] = "https-refresh-XXXXXX";
    char key[80], ca[80];
    assert(mkdtemp(dir));
    snprintf(key, sizeof(key), "%s/sni.key", dir);
    snprintf(ca, sizeof(ca), "%s/ca.crt", dir);
    expect_error(cwist_app_use_https(app, CERT, key));
    assert(!app->ssl_ctx && !app->use_ssl && !app->cert_path && !app->key_path);
    expect_ok(cwist_app_use_https(app, CERT, KEY));

    assert(symlink("../" KEY, key) == 0);
    assert(symlink("../" CERT, ca) == 0);
    /* Entries are prepended. Force a failure after one SNI context was built. */
    expect_ok(cwist_https_add_sni_cert(app->ssl_ctx, "other.example.test", CERT, key));
    expect_ok(cwist_https_add_sni_cert(app->ssl_ctx, "host.example.test", CERT, KEY));
    configure_extensions(app);
    expect_ok(cwist_https_set_client_ca(app->ssl_ctx, ca, true));
#ifdef CWIST_HTTP3
    expect_ok(cwist_app_use_https3(app, true));
    struct cwist_http3_context *h3 = app->h3_ctx;
#endif
    size_t pending = cwist_gc_scope_pending_count();
    cwist_https_context *ctx = app->ssl_ctx;
    SSL_CTX *main_ctx = ctx->ctx;
    SSL_CTX *sni_ctx = cwist_https_ext(ctx)->sni_head->ssl_ctx;
    cwist_https_request_handler_func handler = app->https_request_handler;
    expect_error(cwist_app_use_https(app, CERT, ca));
    assert(app->ssl_ctx == ctx && ctx->ctx == main_ctx);
    assert(!strcmp(app->cert_path, CERT) && !strcmp(app->key_path, KEY));
    check_settings(app, true);

    assert(unlink(ca) == 0);
    expect_error(cwist_app_use_https(app, "./" CERT, "./" KEY));
    assert(ctx->ctx == main_ctx && !strcmp(app->cert_path, CERT));
    check_settings(app, true);
    assert(symlink("../" CERT, ca) == 0);
#ifndef CWIST_TLS_MBEDTLS
    reject_ocsp = true;
    expect_error(cwist_app_use_https2(app, true));
    reject_ocsp = false;
    reject_ech = true;
    expect_error(cwist_app_use_https2(app, true));
    reject_ech = false;
#endif
    assert(unlink(key) == 0);
    expect_error(cwist_app_use_https2(app, true));
    assert(!app->use_https2 && app->https_request_handler == handler);
#ifdef CWIST_HTTP3
    expect_error(cwist_app_use_https3(app, false));
    assert(app->use_https3 && app->h3_ctx == h3);
#endif
    assert(app->ssl_ctx == ctx && ctx->ctx == main_ctx);
    assert(cwist_https_ext(ctx)->sni_head->ssl_ctx == sni_ctx);
    check_ca(cwist_https_ext(ctx)->sni_head->next->ssl_ctx, true);
    check_policy(app, true);
    assert(cwist_gc_scope_pending_count() == pending);

    /* Restoring the input must allow a retry with the original policy. */
    assert(symlink("../" KEY, key) == 0);
    expect_ok(cwist_app_use_https2(app, true));
    check_settings(app, true);
    assert(unlink(key) == 0 && unlink(ca) == 0 && rmdir(dir) == 0);
    cwist_app_destroy(app);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--full-gc")) cwist_full_gc(true);
    size_t pending = cwist_gc_scope_pending_count();
    test_refresh();
    test_failed_refresh();
    assert(cwist_gc_scope_pending_count() == pending);
    puts("HTTPS refresh settings and rollback passed");
    return 0;
}
