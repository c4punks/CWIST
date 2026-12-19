/* Minimal native WebTransport client for the LSQUIC PR #629 dev build. */
#include <cwist/net/http/http3_client.h>

#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    const char *host = NULL;
    const char *path = NULL;
    const char *ca_path = NULL;
    int insecure = 0;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--insecure") == 0) {
            insecure = 1;
        } else if (strcmp(argv[i], "--ca") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "missing path after --ca\n");
                return 1;
            }
            ca_path = argv[++i];
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr, "Usage: %s [--ca <bundle>] [--insecure] [host] [path]\n", argv[0]);
            return 0;
        } else if (!host) {
            host = argv[i];
        } else if (!path) {
            path = argv[i];
        } else {
            fprintf(stderr, "unexpected argument: %s\n", argv[i]);
            return 1;
        }
    }
    if (!host) host = "localhost";
    if (!path) path = "/wt";

    cwist_http3_client *client = cwist_http3_client_create();
    if (!client || cwist_http3_client_set_server(client, host, 9443) != 0) {
        fprintf(stderr, "could not create WebTransport client\n");
        cwist_http3_client_destroy(client);
        return 1;
    }
    if (ca_path && cwist_http3_client_set_ca_bundle(client, ca_path) != 0) {
        fprintf(stderr, "could not load CA bundle: %s\n", ca_path);
        cwist_http3_client_destroy(client);
        return 1;
    }
    if (insecure) {
        fprintf(stderr, "WARNING: TLS certificate verification disabled (--insecure)\n");
        cwist_http3_client_set_insecure(client, 1);
    }

    cwist_webtransport_client_session *session = NULL;
    cwist_error_t result = cwist_http3_client_webtransport_connect(client, path, NULL, &session);
    if (result.error.err_i16 != 0) {
        fprintf(stderr, "WebTransport CONNECT failed\n");
        cwist_http3_client_destroy(client);
        return 1;
    }

    const char message[] = "hello from CWIST native WebTransport client";
    if (cwist_webtransport_client_send_datagram(session, message, sizeof(message) - 1) < 0)
        fprintf(stderr, "datagram was not queued\n");

    for (int i = 0; i < 20 && cwist_webtransport_client_is_open(session); ++i)
        cwist_webtransport_client_poll(client, 100);

    cwist_webtransport_client_close(session, 0, "done");
    cwist_http3_client_destroy(client);
    return 0;
}
