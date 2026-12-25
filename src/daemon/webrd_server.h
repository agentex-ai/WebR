#ifndef WEBRD_SERVER_H
#define WEBRD_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum webrd_isolation {
    WEBRD_ISOLATION_THREAD   = 0,
    WEBRD_ISOLATION_EXTERNAL = 1,
    WEBRD_ISOLATION_PROCESS  = 2
} webrd_isolation_t;

typedef struct webrd_config {
    const char       *socket_path;       /* Unix Domain Socket path (NULL if TCP mode) */
    const char       *listen_host;       /* TCP host, e.g. "127.0.0.1" (NULL if UDS mode) */
    uint16_t          listen_port;       /* TCP port, e.g. 9233 (0 if UDS mode) */
    bool              unsafe_bind_all;   /* Allow 0.0.0.0 / :: if true */
    bool              block_private_ips; /* SSRF guard (default true) */
    webrd_isolation_t isolation;         /* Default WEBRD_ISOLATION_THREAD */
    const char       *bearer_token;      /* Explicit token (NULL = auto-gen on TCP) */
} webrd_config_t;

void        webrd_config_init(webrd_config_t *cfg);
const char *webrd_isolation_name(webrd_isolation_t iso);

/* Run daemon server loop until SIGINT/SIGTERM. Returns 0 on clean shutdown. */
int webrd_server_run(const webrd_config_t *cfg);

#ifdef __cplusplus
}
#endif

#endif /* WEBRD_SERVER_H */
