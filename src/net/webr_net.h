#ifndef WEBR_NET_H
#define WEBR_NET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/webr_base.h"
#include "loop/webr_loop.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * WebR Network, Cookie Jar, Partitioned Storage & SSRF Guard (RFC-0004)
 * ========================================================================== */

#define WEBR_NET_MAX_REDIRECTS       10u
#define WEBR_NET_MAX_HTML_BYTES      (10u * 1024u * 1024u)
#define WEBR_NET_MAX_JS_BYTES        (8u * 1024u * 1024u)
#define WEBR_NET_MAX_API_BYTES       (16u * 1024u * 1024u)
#define WEBR_NET_MAX_CSS_BYTES       (512u * 1024u)
#define WEBR_NET_MAX_CONNS_PER_HOST  6u
#define WEBR_NET_MAX_CONNS_TOTAL     32u

/* --------------------------------------------------------------------------
 * 1. URL & SSRF Utilities (webr_ssrf.c)
 * -------------------------------------------------------------------------- */
typedef struct webr_parsed_url {
    char     scheme[16];     /* lowercase, e.g. "http" / "https" */
    char     host[256];      /* lowercase ASCII / punycode host, without [] */
    uint16_t port;           /* explicit or default (80/443) */
    bool     has_explicit_port;
    char    *path;           /* always starts with '/' (malloc'd) */
    char    *query;          /* NULL or query without '?' (malloc'd) */
    char    *fragment;       /* NULL or fragment without '#' (malloc'd) */
    char    *href;           /* canonical full URL (malloc'd) */
} webr_parsed_url_t;

bool webr_url_parse(const char *url, const char *base_url, webr_parsed_url_t *out);
void webr_url_free(webr_parsed_url_t *u);
bool webr_url_extract_origin(const char *url, webr_sbuf_t *out_origin);
bool webr_url_same_origin(const char *url_a, const char *url_b);
bool webr_url_is_allowed_scheme(const char *scheme);

/* SSRF IP validation (blocks loopback, private RFC1918, link-local, 169.254.169.254, IPv4-mapped IPv6) */
bool webr_ssrf_is_blocked_ip(const char *ip_str);

/* Resolves host via getaddrinfo, checks every returned IP against SSRF policy,
 * and writes the first validated IP literal into out_ip (for DNS pinning). */
webr_status_t webr_net_resolve_host(const char *host, uint16_t port, bool block_private_ips,
                                    char *out_ip, size_t out_ip_cap, webr_err_state_t *err);

/* --------------------------------------------------------------------------
 * 2. RFC 6265bis Cookie Jar (webr_cookie.c)
 * -------------------------------------------------------------------------- */
typedef struct webr_cookie_jar webr_cookie_jar_t;

webr_cookie_jar_t *webr_cookie_jar_create(webr_budget_t *budget);
void               webr_cookie_jar_destroy(webr_cookie_jar_t *jar);
size_t             webr_cookie_jar_count(const webr_cookie_jar_t *jar);
bool               webr_cookie_is_public_suffix(const char *domain);

/* Ingest a Set-Cookie response header for req_url (from_js=false for HTTP, true for document.cookie) */
bool webr_cookie_jar_set(webr_cookie_jar_t *jar, const char *req_url,
                         const char *set_cookie, size_t len, bool from_js);

/* Build "k1=v1; k2=v2" string for req_url.
 * for_js=true hides HttpOnly cookies; is_same_site controls SameSite=Strict/Lax emission. */
bool webr_cookie_jar_build_header(webr_cookie_jar_t *jar, const char *req_url,
                                  bool for_js, bool is_same_site, bool is_top_level_nav,
                                  webr_sbuf_t *out_header);

webr_status_t webr_cookie_jar_export_json(webr_cookie_jar_t *jar, bool include_secrets, webr_buf_t *out_json);
webr_status_t webr_cookie_jar_import_json(webr_cookie_jar_t *jar, const char *json, size_t len);

/* --------------------------------------------------------------------------
 * 3. Origin-Partitioned Storage (webr_storage.c)
 * -------------------------------------------------------------------------- */
typedef struct webr_storage webr_storage_t;

webr_storage_t *webr_storage_create(webr_budget_t *budget, size_t max_bytes_per_origin);
void            webr_storage_destroy(webr_storage_t *st);
bool            webr_storage_get(const webr_storage_t *st, const char *origin, const char *key, webr_str_view_t *out_val);
webr_status_t   webr_storage_set(webr_storage_t *st, const char *origin, const char *key, const char *val, size_t val_len);
bool            webr_storage_remove(webr_storage_t *st, const char *origin, const char *key);
void            webr_storage_clear_origin(webr_storage_t *st, const char *origin);
size_t          webr_storage_origin_count(const webr_storage_t *st, const char *origin);
webr_status_t   webr_storage_export_json(const webr_storage_t *st, webr_buf_t *out_json);
webr_status_t   webr_storage_import_json(webr_storage_t *st, const char *json, size_t len);

/* --------------------------------------------------------------------------
 * 4. HTTP Transport Client (webr_net_curl.c)
 * -------------------------------------------------------------------------- */
typedef struct webr_http_header {
    char *name;
    char *value;
} webr_http_header_t;

typedef struct webr_http_req {
    const char              *method;          /* "GET", "POST", etc. (NULL => "GET") */
    const char              *url;
    const webr_http_header_t *headers;
    size_t                   header_count;
    const void              *body;
    size_t                   body_len;
    const char              *content_type;    /* optional Content-Type header */
    size_t                   max_resp_bytes;  /* 0 => WEBR_NET_MAX_HTML_BYTES */
    uint32_t                 timeout_ms;      /* 0 => client default */
    bool                     follow_redirects;/* default true */
    bool                     is_top_level_nav;/* true for page navigation */
    bool                     send_cookies;    /* default true */
} webr_http_req_t;

typedef struct webr_http_resp {
    int32_t             status_code;
    char               *final_url;
    char               *content_type;    /* raw Content-Type header or NULL */
    char               *charset;         /* parsed charset=... or NULL */
    webr_http_header_t *headers;
    size_t              header_count;
    char               *body;            /* populated when stream_cb == NULL */
    size_t              body_len;
    uint32_t            redirect_count;
} webr_http_resp_t;

/* Streaming body chunk callback; return false to abort download early */
typedef bool (*webr_net_chunk_cb)(const char *data, size_t len, void *ud);
/* Optional headers-received callback (fired on final non-redirect response before body chunks) */
typedef bool (*webr_net_headers_cb)(const webr_http_resp_t *resp_meta, void *ud);

typedef struct webr_net_config {
    const char              *user_agent;
    const char              *ca_bundle_path;
    const char              *proxy_url;
    bool                     block_private_ips;
    uint32_t                 default_timeout_ms;
    const webr_host_hooks_t *host_hooks;
} webr_net_config_t;

typedef struct webr_net_client webr_net_client_t;

webr_net_client_t *webr_net_client_create(webr_loop_t *loop, webr_cookie_jar_t *cookies,
                                          webr_budget_t *budget, webr_err_state_t *err,
                                          const webr_net_config_t *cfg);
void               webr_net_client_destroy(webr_net_client_t *client);

/* Drives a complete HTTP request (including safe redirects, SSRF DNS pinning, cookies)
 * on the session's single-threaded epoll loop. */
webr_status_t webr_net_fetch_sync(webr_net_client_t *client, const webr_http_req_t *req,
                                  webr_net_headers_cb on_headers, webr_net_chunk_cb on_chunk,
                                  void *cb_ud, webr_http_resp_t *out_resp);

/* Non-blocking async HTTP request (for Tier-1 JS fetch() / XHR on the shared epoll loop) */
typedef struct webr_net_async_req webr_net_async_req_t;
typedef void (*webr_net_done_cb)(webr_status_t status, webr_http_resp_t *resp,
                                 const char *err_msg, void *ud);

webr_net_async_req_t *webr_net_fetch_async(webr_net_client_t *client, const webr_http_req_t *req,
                                           webr_net_done_cb on_done, void *ud);
void                  webr_net_fetch_cancel(webr_net_async_req_t *areq);
size_t                webr_net_client_inflight_count(const webr_net_client_t *client);

void          webr_http_resp_free(webr_http_resp_t *resp);

/* Helper: case-insensitive lookup of response header value */
const char   *webr_http_resp_header(const webr_http_resp_t *resp, const char *name);

#ifdef __cplusplus
}
#endif

#endif /* WEBR_NET_H */
