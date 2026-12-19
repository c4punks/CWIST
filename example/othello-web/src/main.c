#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cwist/sys/app/app.h>
#include <cwist/net/http/http.h>
#include <cwist/core/db/sql.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <pthread.h>
#include <unistd.h>

#include "common.h"
#include "db.h"
#include "handlers.h"
#include "utils.h"

#define PORT 31744
void *cleanup_thread(void *arg) {
    cwist_db *db = (cwist_db *)arg;
    while (1) {
        sleep(60);
        cleanup_stale_rooms(db);
    }
    return NULL;
}

int main(int argc, char **argv) {
    int port = PORT;
    char *port_env = getenv("PORT");
    if (port_env) {
        port = atoi(port_env);
    }

    int use_https = 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-certs") == 0) {
            use_https = 0;
        }
    }

    signal(SIGPIPE, SIG_IGN);

    cwist_app *app = cwist_app_create();
    if (!app) {
        fprintf(stderr, "Failed to create cwist app\n");
        return 1;
    }

    if (use_https) {
        const char *cert_path = getenv("OTHELLO_TLS_CERT");
        const char *key_path = getenv("OTHELLO_TLS_KEY");
        int using_default_cert = (!cert_path || !cert_path[0]);
        int using_default_key = (!key_path || !key_path[0]);
        if (using_default_cert) cert_path = "server.crt";
        if (using_default_key) key_path = "server.key";
        if (using_default_cert || using_default_key) {
            fprintf(stderr,
                    "WARNING: using default self-signed TLS fixture (%s / %s). "
                    "Do NOT use in production; run ./keygen.sh or set "
                    "OTHELLO_TLS_CERT and OTHELLO_TLS_KEY.\n",
                    cert_path, key_path);
        }
        cwist_error_t tls_err = cwist_app_use_https(app, cert_path, key_path);
        if (tls_err.error.err_i16 != 0) {
            fprintf(stderr,
                    "Failed to enable HTTPS with %s and %s (run ./keygen.sh or pass --no-certs)\n",
                    cert_path, key_path);
            cwist_app_destroy(app);
            return 1;
        }
    }

    cwist_app_use_db(app, "othello.db");

    cwist_db *db = cwist_app_get_db(app);
    init_db(db);

    pthread_t tid;
    if (pthread_create(&tid, NULL, cleanup_thread, db) == 0) {
        pthread_detach(tid);
    }

    // Static assets
    cwist_app_get(app, "/", root_handler);
    cwist_app_static(app, "/public", "public");

    // API Routes
    cwist_app_post(app, "/join", join_handler);
    cwist_app_get(app, "/state", state_handler);
    cwist_app_post(app, "/move", move_handler);

    printf("Starting %s Othello Server on port %d...\n", use_https ? "HTTPS" : "HTTP", port);

    return cwist_app_listen(app, port);
}
