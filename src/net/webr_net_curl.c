#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "net/webr_net.h"
#include "base/webr_platform.h"

#include <ctype.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * Global libcurl One-Time Initialization
 * ========================================================================== */

static webr_once_t g_curl_init_once = WEBR_ONCE_INIT;
static CURLcode    g_curl_init_rc   = CURLE_OK;

static void curl_global_init_once_fn(void) {
    g_curl_init_rc = curl_global_init(CURL_GLOBAL_DEFAULT);
}

/* ==========================================================================
 * Internal Types
 * ========================================================================== */

#define WEBR_NET_DEFAULT_UA         "WebR/0.1 (AI Agent Web Runtime)"
#define WEBR_NET_DEFAULT_TIMEOUT_MS 15000u

struct webr_net_async_req;

struct webr_net_client {
    webr_loop_t               *loop;
    webr_cookie_jar_t         *cookies;
    webr_budget_t             *budget;
    webr_err_state_t          *err;

    CURLM                     *multi;
    webr_timer_id_t            curl_timer_id;

    char                      *user_agent;
    size_t                     user_agent_len;
    char                      *ca_bundle_path;
    size_t                     ca_bundle_len;
    char                      *proxy_url;
    size_t                     proxy_url_len;
    bool                       block_private_ips;
    uint32_t                   default_timeout_ms;
    webr_host_hooks_t          host_hooks;
    bool                       has_host_hooks;

    struct webr_net_async_req *async_head;
    size_t                     inflight_count;
    bool                       in_multi_check;
};

typedef struct webr_net_xfer {
    webr_net_client_t         *client;
    struct webr_net_async_req *async_req;
    char                      *current_url;
    uint32_t             redirect_count;
    bool                 follow_redirects;
    size_t               max_resp_bytes;
    webr_net_headers_cb  on_headers;
    webr_net_chunk_cb    on_chunk;
    void                *cb_ud;

    /* Per-hop parsed response metadata */
    int32_t              status_code;
    webr_http_header_t  *headers;
    size_t               header_count;
    size_t               header_cap;
    char                *location;
    char                *content_type;
    char                *charset;

    /* Body accumulation (when on_chunk == NULL) */
    webr_sbuf_t          body_buf;
    size_t               body_received;

    /* Transfer state flags */
    bool                 will_redirect;
    bool                 headers_notified;
    bool                 exceeded_limit;
    bool                 aborted_by_cb;
    bool                 oom;
    bool                 done;
    CURLcode             curl_result;
} webr_net_xfer_t;

/* ==========================================================================
 * Helpers: Strings, Header Parsing & IP Check
 * ========================================================================== */

static char *raw_strndup(const char *s, size_t len) {
    char *copy = (char *)malloc(len + 1u);
    if (!copy) {
        return NULL;
    }
    if (len > 0) {
        memcpy(copy, s, len);
    }
    copy[len] = '\0';
    return copy;
}

static char *raw_strdup(const char *s) {
    return s ? raw_strndup(s, strlen(s)) : NULL;
}

static char *budget_strdup_len(webr_budget_t *budget, const char *s, size_t *out_len) {
    if (!s) {
        *out_len = 0;
        return NULL;
    }
    size_t len  = strlen(s);
    char  *copy = (char *)webr_budget_malloc(budget, len + 1u);
    if (!copy) {
        *out_len = 0;
        return NULL;
    }
    memcpy(copy, s, len + 1u);
    *out_len = len;
    return copy;
}

static bool is_ip_literal(const char *host) {
    if (!host || host[0] == '\0') {
        return false;
    }
    struct in_addr  v4;
    struct in6_addr v6;
    return inet_pton(AF_INET, host, &v4) == 1 || inet_pton(AF_INET6, host, &v6) == 1;
}

static bool is_redirect_status(int32_t code) {
    return code == 301 || code == 302 || code == 303 || code == 307 || code == 308;
}

static bool is_sensitive_header_name(const char *name) {
    return strcasecmp(name, "Authorization") == 0 ||
           strcasecmp(name, "Cookie") == 0 ||
           strcasecmp(name, "Proxy-Authorization") == 0;
}

static char *parse_charset_from_ct(const char *ct) {
    if (!ct) {
        return NULL;
    }
    const char *p = ct;
    while (*p) {
        /* Advance to next ';' parameter */
        const char *semi = strchr(p, ';');
        if (!semi) {
            break;
        }
        p = semi + 1;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strncasecmp(p, "charset", 7u) == 0) {
            const char *q = p + 7u;
            while (*q == ' ' || *q == '\t') {
                q++;
            }
            if (*q != '=') {
                continue;
            }
            q++;
            while (*q == ' ' || *q == '\t') {
                q++;
            }
            char quote = '\0';
            if (*q == '"' || *q == '\'') {
                quote = *q++;
            }
            const char *start = q;
            while (*q) {
                if (quote) {
                    if (*q == quote) {
                        break;
                    }
                } else if (*q == ';' || *q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
                    break;
                }
                q++;
            }
            if (q > start) {
                return raw_strndup(start, (size_t)(q - start));
            }
        }
    }
    return NULL;
}

static void xfer_reset_headers(webr_net_xfer_t *x) {
    for (size_t i = 0; i < x->header_count; i++) {
        free(x->headers[i].name);
        free(x->headers[i].value);
    }
    free(x->headers);
    x->headers      = NULL;
    x->header_count = 0;
    x->header_cap   = 0;

    free(x->location);
    x->location = NULL;
    free(x->content_type);
    x->content_type = NULL;
    free(x->charset);
    x->charset = NULL;

    x->status_code   = 0;
    x->will_redirect = false;
}

static void xfer_cleanup(webr_net_xfer_t *x) {
    xfer_reset_headers(x);
    webr_sbuf_free(&x->body_buf);
}

static bool xfer_append_header(webr_net_xfer_t *x, const char *name, size_t nlen,
                               const char *val, size_t vlen) {
    if (x->header_count == x->header_cap) {
        size_t new_cap = (x->header_cap == 0) ? 16u : x->header_cap * 2u;
        webr_http_header_t *next = (webr_http_header_t *)realloc(
            x->headers, new_cap * sizeof(webr_http_header_t));
        if (!next) {
            return false;
        }
        x->headers    = next;
        x->header_cap = new_cap;
    }
    char *ncopy = raw_strndup(name, nlen);
    char *vcopy = raw_strndup(val, vlen);
    if (!ncopy || !vcopy) {
        free(ncopy);
        free(vcopy);
        return false;
    }
    x->headers[x->header_count].name  = ncopy;
    x->headers[x->header_count].value = vcopy;
    x->header_count++;
    return true;
}

/* ==========================================================================
 * libcurl Multi Integration with webr_loop_t (epoll + min-heap timers)
 * ========================================================================== */

static void async_on_hop_done(struct webr_net_async_req *areq);

static void curl_check_multi_info(webr_net_client_t *client) {
    if (client->in_multi_check) {
        return;
    }
    client->in_multi_check = true;

    for (;;) {
        int      msgs_left = 0;
        CURLMsg *msg       = curl_multi_info_read(client->multi, &msgs_left);
        if (!msg) {
            break;
        }
        if (msg->msg != CURLMSG_DONE) {
            continue;
        }
        CURL    *easy = msg->easy_handle;
        CURLcode res  = msg->data.result;
        char    *priv = NULL;
        if (curl_easy_getinfo(easy, CURLINFO_PRIVATE, &priv) == CURLE_OK && priv != NULL) {
            webr_net_xfer_t *xfer = (webr_net_xfer_t *)priv;
            xfer->curl_result     = res;
            xfer->done            = true;
            if (xfer->async_req) {
                async_on_hop_done(xfer->async_req);
            }
        }
    }

    client->in_multi_check = false;
}

static void curl_kick_multi(webr_net_client_t *client) {
    int still_running = 0;
    (void)curl_multi_socket_action(client->multi, CURL_SOCKET_TIMEOUT, 0, &still_running);
    curl_check_multi_info(client);
}

static void curl_io_cb(webr_fd_t fd, uint32_t events, void *ud) {
    webr_net_client_t *client = (webr_net_client_t *)ud;
    int                ev_mask = 0;
    if (events & WEBR_IO_READ) {
        ev_mask |= CURL_CSELECT_IN;
    }
    if (events & WEBR_IO_WRITE) {
        ev_mask |= CURL_CSELECT_OUT;
    }
    if (events & WEBR_IO_ERR) {
        ev_mask |= CURL_CSELECT_ERR;
    }
    int still_running = 0;
    (void)curl_multi_socket_action(client->multi, (curl_socket_t)fd, ev_mask, &still_running);
    curl_check_multi_info(client);
}

static void curl_timer_cb(webr_timer_id_t id, void *ud) {
    webr_net_client_t *client = (webr_net_client_t *)ud;
    if (client->curl_timer_id == id) {
        client->curl_timer_id = 0;
    }
    int still_running = 0;
    (void)curl_multi_socket_action(client->multi, CURL_SOCKET_TIMEOUT, 0, &still_running);
    curl_check_multi_info(client);
}

static int multi_socket_cb(CURL *easy, curl_socket_t s, int what, void *userp, void *socketp) {
    (void)easy;
    webr_net_client_t *client = (webr_net_client_t *)userp;

    if (what == CURL_POLL_REMOVE) {
        if (socketp != NULL) {
            (void)webr_loop_unwatch_fd(client->loop, (webr_fd_t)s);
            (void)curl_multi_assign(client->multi, s, NULL);
        }
        return 0;
    }

    uint32_t ev = 0;
    if (what == CURL_POLL_IN || what == CURL_POLL_INOUT) {
        ev |= WEBR_IO_READ;
    }
    if (what == CURL_POLL_OUT || what == CURL_POLL_INOUT) {
        ev |= WEBR_IO_WRITE;
    }

    if (socketp == NULL) {
        if (webr_loop_watch_fd(client->loop, (webr_fd_t)s, ev, curl_io_cb, client)) {
            (void)curl_multi_assign(client->multi, s, (void *)(uintptr_t)1u);
        }
    } else {
        if (!webr_loop_mod_fd(client->loop, (webr_fd_t)s, ev, curl_io_cb, client)) {
            if (webr_loop_watch_fd(client->loop, (webr_fd_t)s, ev, curl_io_cb, client)) {
                (void)curl_multi_assign(client->multi, s, (void *)(uintptr_t)1u);
            }
        }
    }
    return 0;
}

static int multi_timer_cb(CURLM *multi, long timeout_ms, void *userp) {
    (void)multi;
    webr_net_client_t *client = (webr_net_client_t *)userp;

    if (client->curl_timer_id != 0) {
        (void)webr_loop_timer_cancel(client->loop, client->curl_timer_id);
        client->curl_timer_id = 0;
    }
    if (timeout_ms < 0) {
        return 0;
    }
    client->curl_timer_id = webr_loop_timer_add(client->loop, (uint64_t)timeout_ms, 0u,
                                                curl_timer_cb, client);
    return 0;
}

/* ==========================================================================
 * libcurl Easy Header & Body Callbacks
 * ========================================================================== */

static size_t curl_header_cb(char *buffer, size_t size, size_t nitems, void *userdata) {
    webr_net_xfer_t *x = (webr_net_xfer_t *)userdata;
    size_t           n = size * nitems;
    if (n == 0) {
        return 0;
    }

    /* Strip trailing CR/LF */
    size_t len = n;
    while (len > 0 && (buffer[len - 1u] == '\r' || buffer[len - 1u] == '\n')) {
        len--;
    }

    /* Status line (e.g. "HTTP/1.1 200 OK" or "HTTP/2 302") */
    if (len >= 5u && strncasecmp(buffer, "HTTP/", 5u) == 0) {
        xfer_reset_headers(x);
        const char *sp = (const char *)memchr(buffer, ' ', len);
        if (sp) {
            while (sp < buffer + len && *sp == ' ') {
                sp++;
            }
            int code = 0;
            while (sp < buffer + len && *sp >= '0' && *sp <= '9') {
                code = code * 10 + (*sp - '0');
                sp++;
            }
            x->status_code = (int32_t)code;
        }
        return n;
    }

    /* End of headers blank line */
    if (len == 0) {
        if (x->status_code >= 100 && x->status_code < 200) {
            /* Intermediate 1xx informational response (e.g. 100 Continue) */
            return n;
        }
        x->will_redirect = x->follow_redirects &&
                           is_redirect_status(x->status_code) &&
                           x->location != NULL;

        if (!x->will_redirect && !x->headers_notified && x->on_headers) {
            x->headers_notified = true;
            webr_http_resp_t meta;
            memset(&meta, 0, sizeof(meta));
            meta.status_code    = x->status_code;
            meta.final_url      = x->current_url;
            meta.content_type   = x->content_type;
            meta.charset        = x->charset;
            meta.headers        = x->headers;
            meta.header_count   = x->header_count;
            meta.redirect_count = x->redirect_count;

            if (!x->on_headers(&meta, x->cb_ud)) {
                x->aborted_by_cb = true;
                return 0;
            }
        }
        return n;
    }

    /* Parse "Name: Value" */
    const char *colon = (const char *)memchr(buffer, ':', len);
    if (!colon) {
        return n;
    }
    const char *name  = buffer;
    size_t      nlen  = (size_t)(colon - buffer);
    const char *val   = colon + 1u;
    size_t      vlen  = len - nlen - 1u;

    while (nlen > 0 && (name[0] == ' ' || name[0] == '\t')) {
        name++;
        nlen--;
    }
    while (nlen > 0 && (name[nlen - 1u] == ' ' || name[nlen - 1u] == '\t')) {
        nlen--;
    }
    while (vlen > 0 && (val[0] == ' ' || val[0] == '\t')) {
        val++;
        vlen--;
    }
    while (vlen > 0 && (val[vlen - 1u] == ' ' || val[vlen - 1u] == '\t')) {
        vlen--;
    }

    if (nlen == 0) {
        return n;
    }

    if (!xfer_append_header(x, name, nlen, val, vlen)) {
        x->oom = true;
        return 0;
    }

    if (nlen == 10u && strncasecmp(name, "Set-Cookie", 10u) == 0) {
        if (x->client->cookies && vlen > 0) {
            (void)webr_cookie_jar_set(x->client->cookies, x->current_url, val, vlen, false);
        }
    } else if (nlen == 8u && strncasecmp(name, "Location", 8u) == 0) {
        free(x->location);
        x->location = raw_strndup(val, vlen);
        if (!x->location) {
            x->oom = true;
            return 0;
        }
    } else if (nlen == 12u && strncasecmp(name, "Content-Type", 12u) == 0) {
        free(x->content_type);
        free(x->charset);
        x->content_type = raw_strndup(val, vlen);
        if (!x->content_type) {
            x->charset = NULL;
            x->oom     = true;
            return 0;
        }
        x->charset = parse_charset_from_ct(x->content_type);
    }

    return n;
}

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    webr_net_xfer_t *x = (webr_net_xfer_t *)userdata;
    size_t           n = size * nmemb;
    if (n == 0) {
        return 0;
    }

    /* Discard body on redirect responses we are about to follow */
    if (x->will_redirect) {
        return n;
    }

    /* Enforce streaming response byte cap */
    if (n > x->max_resp_bytes || x->body_received > x->max_resp_bytes - n) {
        x->exceeded_limit = true;
        return 0;
    }
    x->body_received += n;

    if (x->on_chunk) {
        if (!x->on_chunk(ptr, n, x->cb_ud)) {
            x->aborted_by_cb = true;
            return 0;
        }
    } else {
        if (!webr_sbuf_append(&x->body_buf, ptr, n)) {
            x->oom = true;
            return 0;
        }
    }
    return n;
}

static bool xfer_is_done_pred(void *ud) {
    const webr_net_xfer_t *x = (const webr_net_xfer_t *)ud;
    return x->done;
}

/* ==========================================================================
 * Public API: Client Lifecycle
 * ========================================================================== */

webr_net_client_t *webr_net_client_create(webr_loop_t *loop, webr_cookie_jar_t *cookies,
                                          webr_budget_t *budget, webr_err_state_t *err,
                                          const webr_net_config_t *cfg) {
    if (!loop) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "webr_net_client_create requires non-NULL loop");
        return NULL;
    }

    webr_call_once(&g_curl_init_once, curl_global_init_once_fn);
    if (g_curl_init_rc != CURLE_OK) {
        webr_err_set(err, WEBR_ERR_INTERNAL, "curl_global_init failed");
        return NULL;
    }

    webr_net_client_t *c = (webr_net_client_t *)webr_budget_calloc(
        budget, 1u, sizeof(webr_net_client_t));
    if (!c) {
        webr_err_set(err, WEBR_ERR_OOM, "out of memory creating network client");
        return NULL;
    }

    c->loop               = loop;
    c->cookies            = cookies;
    c->budget             = budget;
    c->err                = err;
    c->block_private_ips  = cfg ? cfg->block_private_ips : true;
    c->default_timeout_ms = (cfg && cfg->default_timeout_ms > 0)
                                ? cfg->default_timeout_ms
                                : WEBR_NET_DEFAULT_TIMEOUT_MS;

    const char *ua = (cfg && cfg->user_agent && cfg->user_agent[0] != '\0')
                         ? cfg->user_agent
                         : WEBR_NET_DEFAULT_UA;
    c->user_agent = budget_strdup_len(budget, ua, &c->user_agent_len);
    if (!c->user_agent) {
        webr_net_client_destroy(c);
        webr_err_set(err, WEBR_ERR_OOM, "out of memory copying user_agent");
        return NULL;
    }

    if (cfg && cfg->ca_bundle_path && cfg->ca_bundle_path[0] != '\0') {
        c->ca_bundle_path = budget_strdup_len(budget, cfg->ca_bundle_path, &c->ca_bundle_len);
        if (!c->ca_bundle_path) {
            webr_net_client_destroy(c);
            webr_err_set(err, WEBR_ERR_OOM, "out of memory copying ca_bundle_path");
            return NULL;
        }
    }

    if (cfg && cfg->proxy_url && cfg->proxy_url[0] != '\0') {
        c->proxy_url = budget_strdup_len(budget, cfg->proxy_url, &c->proxy_url_len);
        if (!c->proxy_url) {
            webr_net_client_destroy(c);
            webr_err_set(err, WEBR_ERR_OOM, "out of memory copying proxy_url");
            return NULL;
        }
    }

    if (cfg && cfg->host_hooks) {
        c->host_hooks     = *cfg->host_hooks;
        c->has_host_hooks = true;
    }

    c->multi = curl_multi_init();
    if (!c->multi) {
        webr_net_client_destroy(c);
        webr_err_set(err, WEBR_ERR_INTERNAL, "curl_multi_init failed");
        return NULL;
    }

    (void)curl_multi_setopt(c->multi, CURLMOPT_SOCKETFUNCTION, multi_socket_cb);
    (void)curl_multi_setopt(c->multi, CURLMOPT_SOCKETDATA, c);
    (void)curl_multi_setopt(c->multi, CURLMOPT_TIMERFUNCTION, multi_timer_cb);
    (void)curl_multi_setopt(c->multi, CURLMOPT_TIMERDATA, c);
    (void)curl_multi_setopt(c->multi, CURLMOPT_MAX_HOST_CONNECTIONS,
                            (long)WEBR_NET_MAX_CONNS_PER_HOST);
    (void)curl_multi_setopt(c->multi, CURLMOPT_MAX_TOTAL_CONNECTIONS,
                            (long)WEBR_NET_MAX_CONNS_TOTAL);

    return c;
}

void webr_net_client_destroy(webr_net_client_t *client) {
    if (!client) {
        return;
    }
    while (client->async_head) {
        webr_net_fetch_cancel(client->async_head);
    }
    if (client->multi) {
        (void)curl_multi_cleanup(client->multi);
        client->multi = NULL;
    }
    if (client->curl_timer_id != 0) {
        (void)webr_loop_timer_cancel(client->loop, client->curl_timer_id);
        client->curl_timer_id = 0;
    }
    if (client->user_agent) {
        webr_budget_free(client->budget, client->user_agent, client->user_agent_len + 1u);
    }
    if (client->ca_bundle_path) {
        webr_budget_free(client->budget, client->ca_bundle_path, client->ca_bundle_len + 1u);
    }
    if (client->proxy_url) {
        webr_budget_free(client->budget, client->proxy_url, client->proxy_url_len + 1u);
    }
    webr_budget_free(client->budget, client, sizeof(webr_net_client_t));
}

/* ==========================================================================
 * Shared Per-Hop libcurl Request Configuration Helpers
 * ========================================================================== */

static bool build_resolve_list(const webr_parsed_url_t *parsed, const char *resolved_ip,
                               struct curl_slist **out_list) {
    *out_list = NULL;
    if (is_ip_literal(parsed->host)) {
        return true;
    }
    char resolve_buf[384];
    bool ip_is_v6 = (strchr(resolved_ip, ':') != NULL);
    if (ip_is_v6) {
        (void)snprintf(resolve_buf, sizeof(resolve_buf), "%s:%u:[%s]",
                       parsed->host, (unsigned)parsed->port, resolved_ip);
    } else {
        (void)snprintf(resolve_buf, sizeof(resolve_buf), "%s:%u:%s",
                       parsed->host, (unsigned)parsed->port, resolved_ip);
    }
    struct curl_slist *list = curl_slist_append(NULL, resolve_buf);
    if (!list) {
        return false;
    }
    *out_list = list;
    return true;
}

static bool build_hop_headers(webr_net_client_t *client, const char *current_url,
                              const char *current_method, const char *orig_method,
                              const webr_http_header_t *headers, size_t header_count,
                              const void *current_body, size_t current_blen,
                              const char *current_ct, bool crossed_origin, bool is_same_site,
                              bool send_cookies, bool is_top_level_nav,
                              struct curl_slist **out_list) {
    struct curl_slist *hdr_list = NULL;
    *out_list                   = NULL;

    /* Disable Expect: 100-continue stalls */
    hdr_list = curl_slist_append(hdr_list, "Expect:");
    if (!hdr_list) {
        return false;
    }

    /* Caller-supplied headers (stripping sensitive headers after cross-origin redirect) */
    bool has_manual_cookie = false;
    bool has_manual_ct     = false;
    for (size_t i = 0; i < header_count; i++) {
        const char *hname = headers[i].name;
        const char *hval  = headers[i].value ? headers[i].value : "";
        if (!hname || hname[0] == '\0') {
            continue;
        }
        if (crossed_origin && is_sensitive_header_name(hname)) {
            continue;
        }
        if (strcasecmp(hname, "Cookie") == 0) {
            has_manual_cookie = true;
        } else if (strcasecmp(hname, "Content-Type") == 0) {
            if (!current_body && current_blen == 0 && strcmp(current_method, "GET") == 0 &&
                orig_method && strcasecmp(orig_method, "GET") != 0) {
                /* Drop stale Content-Type after POST->GET redirect */
                continue;
            }
            has_manual_ct = true;
        }
        webr_sbuf_t line;
        webr_sbuf_init(&line, NULL);
        if (!webr_sbuf_appendf(&line, "%s: %s", hname, hval)) {
            webr_sbuf_free(&line);
            curl_slist_free_all(hdr_list);
            return false;
        }
        struct curl_slist *next_hdr = curl_slist_append(hdr_list, line.data);
        webr_sbuf_free(&line);
        if (!next_hdr) {
            curl_slist_free_all(hdr_list);
            return false;
        }
        hdr_list = next_hdr;
    }

    /* Explicit content_type if not already provided */
    if (current_ct && current_ct[0] != '\0' && !has_manual_ct) {
        webr_sbuf_t line;
        webr_sbuf_init(&line, NULL);
        if (!webr_sbuf_appendf(&line, "Content-Type: %s", current_ct)) {
            webr_sbuf_free(&line);
            curl_slist_free_all(hdr_list);
            return false;
        }
        struct curl_slist *next_hdr = curl_slist_append(hdr_list, line.data);
        webr_sbuf_free(&line);
        if (!next_hdr) {
            curl_slist_free_all(hdr_list);
            return false;
        }
        hdr_list = next_hdr;
    }

    /* Attach Cookie header from RFC 6265 Cookie Jar */
    if (send_cookies && client->cookies && !has_manual_cookie) {
        webr_sbuf_t cookie_val;
        webr_sbuf_init(&cookie_val, NULL);
        if (webr_cookie_jar_build_header(client->cookies, current_url,
                                         false, is_same_site, is_top_level_nav,
                                         &cookie_val) &&
            cookie_val.len > 0) {
            webr_sbuf_t line;
            webr_sbuf_init(&line, NULL);
            if (!webr_sbuf_appendf(&line, "Cookie: %s", cookie_val.data)) {
                webr_sbuf_free(&line);
                webr_sbuf_free(&cookie_val);
                curl_slist_free_all(hdr_list);
                return false;
            }
            struct curl_slist *next_hdr = curl_slist_append(hdr_list, line.data);
            webr_sbuf_free(&line);
            webr_sbuf_free(&cookie_val);
            if (!next_hdr) {
                curl_slist_free_all(hdr_list);
                return false;
            }
            hdr_list = next_hdr;
        } else {
            webr_sbuf_free(&cookie_val);
        }
    }

    *out_list = hdr_list;
    return true;
}

static void configure_easy_handle(CURL *easy, webr_net_client_t *client, webr_net_xfer_t *xfer,
                                  const char *current_url, const char *current_method,
                                  const void *current_body, size_t current_blen, uint64_t rem_ms,
                                  struct curl_slist *resolve_list, struct curl_slist *hdr_list) {
    /* Core libcurl options (disable curl auto-redirect & built-in cookies) */
    (void)curl_easy_setopt(easy, CURLOPT_URL, current_url);
    (void)curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
    (void)curl_easy_setopt(easy, CURLOPT_COOKIEFILE, (const char *)NULL);
    (void)curl_easy_setopt(easy, CURLOPT_COOKIEJAR, (const char *)NULL);
    (void)curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");
    (void)curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_2TLS);
    (void)curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    (void)curl_easy_setopt(easy, CURLOPT_USERAGENT, client->user_agent);
    (void)curl_easy_setopt(easy, CURLOPT_PRIVATE, xfer);
    (void)curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, curl_header_cb);
    (void)curl_easy_setopt(easy, CURLOPT_HEADERDATA, xfer);
    (void)curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, curl_write_cb);
    (void)curl_easy_setopt(easy, CURLOPT_WRITEDATA, xfer);
    (void)curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, (long)rem_ms);

    if (resolve_list) {
        (void)curl_easy_setopt(easy, CURLOPT_RESOLVE, resolve_list);
    }
    if (hdr_list) {
        (void)curl_easy_setopt(easy, CURLOPT_HTTPHEADER, hdr_list);
    }
    if (client->ca_bundle_path) {
        (void)curl_easy_setopt(easy, CURLOPT_CAINFO, client->ca_bundle_path);
    }
    if (client->proxy_url) {
        (void)curl_easy_setopt(easy, CURLOPT_PROXY, client->proxy_url);
    }

    /* HTTP method & request body */
    if (strcasecmp(current_method, "GET") == 0) {
        (void)curl_easy_setopt(easy, CURLOPT_HTTPGET, 1L);
    } else if (strcasecmp(current_method, "HEAD") == 0) {
        (void)curl_easy_setopt(easy, CURLOPT_NOBODY, 1L);
    } else {
        (void)curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, current_method);
        if (current_body && current_blen > 0) {
            (void)curl_easy_setopt(easy, CURLOPT_POSTFIELDS, current_body);
            (void)curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE,
                                   (curl_off_t)current_blen);
        } else if (strcasecmp(current_method, "POST") == 0) {
            (void)curl_easy_setopt(easy, CURLOPT_POSTFIELDS, "");
            (void)curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)0);
        }
    }
}

/* ==========================================================================
 * Public API: Synchronous Fetch with Redirect Loop & SSRF DNS Pinning
 * ========================================================================== */

webr_status_t webr_net_fetch_sync(webr_net_client_t *client, const webr_http_req_t *req,
                                  webr_net_headers_cb on_headers, webr_net_chunk_cb on_chunk,
                                  void *cb_ud, webr_http_resp_t *out_resp) {
    if (out_resp) {
        memset(out_resp, 0, sizeof(*out_resp));
    }
    if (!client || !req || !req->url || req->url[0] == '\0') {
        webr_err_set(client ? client->err : NULL, WEBR_ERR_INVALID_ARG,
                     "invalid request arguments to webr_net_fetch_sync");
        return WEBR_ERR_INVALID_ARG;
    }

    uint32_t timeout_ms = (req->timeout_ms > 0) ? req->timeout_ms : client->default_timeout_ms;
    if (timeout_ms == 0) {
        timeout_ms = WEBR_NET_DEFAULT_TIMEOUT_MS;
    }
    uint64_t deadline_ms    = webr_now_ms() + (uint64_t)timeout_ms;
    size_t   max_resp_bytes = (req->max_resp_bytes > 0)
                                  ? req->max_resp_bytes
                                  : WEBR_NET_MAX_HTML_BYTES;

    char       *current_url    = raw_strdup(req->url);
    const char *current_method = (req->method && req->method[0] != '\0') ? req->method : "GET";
    const void *current_body   = req->body;
    size_t      current_blen   = req->body_len;
    const char *current_ct     = req->content_type;

    if (!current_url) {
        webr_err_set(client->err, WEBR_ERR_OOM, "out of memory duplicating request URL");
        return WEBR_ERR_OOM;
    }

    bool          crossed_origin = false;
    bool          is_same_site   = true;
    uint32_t      redirect_count = 0;
    webr_status_t final_status   = WEBR_OK;

    for (;;) {
        if (webr_loop_is_cancelled(client->loop)) {
            webr_err_set(client->err, WEBR_ERR_CANCELLED, "HTTP request cancelled");
            final_status = WEBR_ERR_CANCELLED;
            break;
        }

        uint64_t now = webr_now_ms();
        if (now >= deadline_ms) {
            webr_err_set(client->err, WEBR_ERR_TIMEOUT, "HTTP request timed out");
            final_status = WEBR_ERR_TIMEOUT;
            break;
        }

        /* 1. Parse and validate URL scheme (HTTP/HTTPS only for network fetch) */
        webr_parsed_url_t parsed;
        if (!webr_url_parse(current_url, NULL, &parsed)) {
            webr_err_setf(client->err, WEBR_ERR_INVALID_ARG, "invalid URL '%s'", current_url);
            final_status = WEBR_ERR_INVALID_ARG;
            break;
        }
        if (strcmp(parsed.scheme, "http") != 0 && strcmp(parsed.scheme, "https") != 0) {
            webr_status_t st = webr_url_is_allowed_scheme(parsed.scheme)
                                   ? WEBR_ERR_INVALID_ARG
                                   : WEBR_ERR_POLICY_DENIED;
            webr_err_setf(client->err, st, "unsupported or disallowed scheme '%s'", parsed.scheme);
            webr_url_free(&parsed);
            final_status = st;
            break;
        }
        if (parsed.host[0] == '\0') {
            webr_err_set(client->err, WEBR_ERR_INVALID_ARG, "URL missing host");
            webr_url_free(&parsed);
            final_status = WEBR_ERR_INVALID_ARG;
            break;
        }

        /* Normalize current_url to canonical href */
        char *canon_url = raw_strdup(parsed.href);
        if (!canon_url) {
            webr_url_free(&parsed);
            webr_err_set(client->err, WEBR_ERR_OOM, "out of memory");
            final_status = WEBR_ERR_OOM;
            break;
        }
        free(current_url);
        current_url = canon_url;

        /* 2. Host policy hook arbitration */
        if (client->has_host_hooks && client->host_hooks.policy_check_url) {
            const char *ip_hint = is_ip_literal(parsed.host) ? parsed.host : NULL;
            if (!client->host_hooks.policy_check_url(client->host_hooks.user_data,
                                                     current_url, ip_hint, current_method)) {
                webr_err_setf(client->err, WEBR_ERR_POLICY_DENIED,
                              "host policy denied request to '%s'", current_url);
                webr_url_free(&parsed);
                final_status = WEBR_ERR_POLICY_DENIED;
                break;
            }
        }

        /* 3. DNS resolution + SSRF check + DNS pinning */
        char          resolved_ip[INET6_ADDRSTRLEN];
        webr_status_t res_st = webr_net_resolve_host(parsed.host, parsed.port,
                                                     client->block_private_ips,
                                                     resolved_ip, sizeof(resolved_ip),
                                                     client->err);
        if (res_st != WEBR_OK) {
            webr_url_free(&parsed);
            final_status = res_st;
            break;
        }

        /* 4. Configure CURL easy handle for this hop */
        CURL *easy = curl_easy_init();
        if (!easy) {
            webr_url_free(&parsed);
            webr_err_set(client->err, WEBR_ERR_OOM, "curl_easy_init failed");
            final_status = WEBR_ERR_OOM;
            break;
        }

        webr_net_xfer_t xfer;
        memset(&xfer, 0, sizeof(xfer));
        xfer.client           = client;
        xfer.current_url      = current_url;
        xfer.redirect_count   = redirect_count;
        xfer.follow_redirects = req->follow_redirects;
        xfer.max_resp_bytes   = max_resp_bytes;
        xfer.on_headers       = on_headers;
        xfer.on_chunk         = on_chunk;
        xfer.cb_ud            = cb_ud;
        webr_sbuf_init(&xfer.body_buf, NULL);

        struct curl_slist *resolve_list = NULL;
        struct curl_slist *hdr_list     = NULL;
        bool               setup_ok     = build_resolve_list(&parsed, resolved_ip, &resolve_list);
        if (setup_ok) {
            setup_ok = build_hop_headers(client, current_url, current_method, req->method,
                                         req->headers, req->header_count, current_body,
                                         current_blen, current_ct, crossed_origin, is_same_site,
                                         req->send_cookies, req->is_top_level_nav, &hdr_list);
        }

        if (!setup_ok) {
            curl_slist_free_all(hdr_list);
            curl_slist_free_all(resolve_list);
            curl_easy_cleanup(easy);
            xfer_cleanup(&xfer);
            webr_url_free(&parsed);
            webr_err_set(client->err, WEBR_ERR_OOM, "out of memory building HTTP request");
            final_status = WEBR_ERR_OOM;
            break;
        }

        uint64_t rem_ms = (deadline_ms > now) ? (deadline_ms - now) : 1ULL;
        configure_easy_handle(easy, client, &xfer, current_url, current_method,
                              current_body, current_blen, rem_ms, resolve_list, hdr_list);

        /* Drive transfer on the session's epoll event loop */
        CURLMcode mc = curl_multi_add_handle(client->multi, easy);
        if (mc != CURLM_OK) {
            curl_slist_free_all(hdr_list);
            curl_slist_free_all(resolve_list);
            curl_easy_cleanup(easy);
            xfer_cleanup(&xfer);
            webr_url_free(&parsed);
            webr_err_setf(client->err, WEBR_ERR_NETWORK, "curl_multi_add_handle failed: %s",
                          curl_multi_strerror(mc));
            final_status = WEBR_ERR_NETWORK;
            break;
        }

        /* Kick off multi state machine immediately */
        curl_kick_multi(client);

        webr_status_t loop_st = WEBR_OK;
        if (!xfer.done) {
            loop_st = webr_loop_run_until(client->loop, xfer_is_done_pred, &xfer, deadline_ms);
        }

        (void)curl_multi_remove_handle(client->multi, easy);
        curl_easy_cleanup(easy);
        curl_slist_free_all(hdr_list);
        curl_slist_free_all(resolve_list);
        webr_url_free(&parsed);

        /* Evaluate transfer outcome */
        if (loop_st == WEBR_ERR_CANCELLED || webr_loop_is_cancelled(client->loop)) {
            webr_err_set(client->err, WEBR_ERR_CANCELLED, "HTTP request cancelled");
            xfer_cleanup(&xfer);
            final_status = WEBR_ERR_CANCELLED;
            break;
        }
        if (xfer.exceeded_limit) {
            webr_err_setf(client->err, WEBR_ERR_RESOURCE_LIMIT,
                          "response body exceeded max_resp_bytes (%zu)", max_resp_bytes);
            xfer_cleanup(&xfer);
            final_status = WEBR_ERR_RESOURCE_LIMIT;
            break;
        }
        if (xfer.oom) {
            webr_err_set(client->err, WEBR_ERR_OOM, "out of memory reading HTTP response");
            xfer_cleanup(&xfer);
            final_status = WEBR_ERR_OOM;
            break;
        }
        if (xfer.aborted_by_cb) {
            webr_err_set(client->err, WEBR_ERR_CANCELLED, "HTTP transfer aborted by callback");
            xfer_cleanup(&xfer);
            final_status = WEBR_ERR_CANCELLED;
            break;
        }
        if (loop_st == WEBR_ERR_TIMEOUT || xfer.curl_result == CURLE_OPERATION_TIMEDOUT) {
            webr_err_set(client->err, WEBR_ERR_TIMEOUT, "HTTP request timed out");
            xfer_cleanup(&xfer);
            final_status = WEBR_ERR_TIMEOUT;
            break;
        }
        if (xfer.curl_result != CURLE_OK) {
            webr_err_setf(client->err, WEBR_ERR_NETWORK, "HTTP transport error: %s",
                          curl_easy_strerror(xfer.curl_result));
            xfer_cleanup(&xfer);
            final_status = WEBR_ERR_NETWORK;
            break;
        }

        /* 5. Handle Redirects (301/302/303/307/308) */
        if (req->follow_redirects && is_redirect_status(xfer.status_code) && xfer.location) {
            if (redirect_count >= WEBR_NET_MAX_REDIRECTS) {
                webr_err_setf(client->err, WEBR_ERR_NETWORK,
                              "exceeded max redirects (%u)", WEBR_NET_MAX_REDIRECTS);
                xfer_cleanup(&xfer);
                final_status = WEBR_ERR_NETWORK;
                break;
            }

            webr_parsed_url_t next_u;
            if (!webr_url_parse(xfer.location, current_url, &next_u)) {
                webr_err_setf(client->err, WEBR_ERR_NETWORK,
                              "invalid redirect Location '%s'", xfer.location);
                xfer_cleanup(&xfer);
                final_status = WEBR_ERR_NETWORK;
                break;
            }

            bool same_orig = webr_url_same_origin(current_url, next_u.href);
            if (!same_orig) {
                crossed_origin = true;
                is_same_site   = false;
            }

            /* Method & body rules per RFC 9110 / Fetch */
            if (xfer.status_code == 303) {
                if (strcasecmp(current_method, "HEAD") != 0) {
                    current_method = "GET";
                }
                current_body = NULL;
                current_blen = 0;
                current_ct   = NULL;
            } else if ((xfer.status_code == 301 || xfer.status_code == 302) &&
                       strcasecmp(current_method, "POST") == 0) {
                current_method = "GET";
                current_body   = NULL;
                current_blen   = 0;
                current_ct     = NULL;
            }

            char *next_url = raw_strdup(next_u.href);
            webr_url_free(&next_u);
            xfer_cleanup(&xfer);
            if (!next_url) {
                webr_err_set(client->err, WEBR_ERR_OOM, "out of memory duplicating redirect URL");
                final_status = WEBR_ERR_OOM;
                break;
            }
            free(current_url);
            current_url = next_url;
            redirect_count++;
            continue;
        }

        /* 6. Final non-redirect response: populate out_resp */
        if (out_resp) {
            out_resp->status_code    = xfer.status_code;
            out_resp->final_url      = current_url;
            current_url              = NULL;
            out_resp->content_type   = xfer.content_type;
            xfer.content_type        = NULL;
            out_resp->charset        = xfer.charset;
            xfer.charset             = NULL;
            out_resp->headers        = xfer.headers;
            out_resp->header_count   = xfer.header_count;
            xfer.headers             = NULL;
            xfer.header_count        = 0;
            xfer.header_cap          = 0;
            out_resp->redirect_count = redirect_count;

            if (!on_chunk) {
                webr_buf_t detached = { NULL, 0 };
                if (!webr_sbuf_detach(&xfer.body_buf, &detached)) {
                    xfer_cleanup(&xfer);
                    webr_http_resp_free(out_resp);
                    webr_err_set(client->err, WEBR_ERR_OOM, "out of memory detaching body");
                    final_status = WEBR_ERR_OOM;
                    break;
                }
                out_resp->body     = detached.data;
                out_resp->body_len = detached.len;
            }
        }

        xfer_cleanup(&xfer);
        final_status = WEBR_OK;
        break;
    }

    free(current_url);
    return final_status;
}

/* ==========================================================================
 * Public API: Non-Blocking Async Fetch on Shared CURLM + webr_loop_t
 * ========================================================================== */

struct webr_net_async_req {
    webr_net_client_t         *client;
    webr_net_done_cb           on_done;
    void                      *ud;

    /* Intrusive links: client active list */
    struct webr_net_async_req *prev;
    struct webr_net_async_req *next;

    /* Intrusive links: global live registry (guards P2 delivery tasks) */
    struct webr_net_async_req *reg_prev;
    struct webr_net_async_req *reg_next;
    uintptr_t                  delivery_id;

    /* Deep-copied request state */
    char                      *orig_method;
    char                      *current_method;
    char                      *current_url;
    webr_http_header_t        *req_headers;
    size_t                     req_header_count;
    void                      *body;
    size_t                     body_len;
    char                      *content_type;
    size_t                     max_resp_bytes;
    uint32_t                   timeout_ms;
    uint64_t                   deadline_ms;
    bool                       follow_redirects;
    bool                       is_top_level_nav;
    bool                       send_cookies;

    /* Redirect & cross-origin state */
    bool                       crossed_origin;
    bool                       is_same_site;
    uint32_t                   redirect_count;

    /* Active hop libcurl resources */
    CURL                      *easy;
    struct curl_slist         *hdr_list;
    struct curl_slist         *resolve_list;
    webr_net_xfer_t            xfer;

    /* Per-request timeout timer */
    webr_timer_id_t            timer_id;

    /* Completion & delivery state */
    bool                       in_start;
    bool                       post_failed;
    bool                       finishing;
    webr_status_t              final_status;
    webr_http_resp_t           resp;
    char                       err_msg[256];
};

static webr_mutex_t          g_async_reg_mu     = WEBR_MUTEX_INITIALIZER;
static webr_net_async_req_t *g_live_async_head  = NULL;
static uintptr_t             g_next_delivery_id = 1u;

static void async_reg_add(webr_net_async_req_t *areq) {
    webr_mutex_lock(&g_async_reg_mu);
    uintptr_t did = g_next_delivery_id++;
    if (g_next_delivery_id == 0u) {
        g_next_delivery_id = 1u;
    }
    areq->delivery_id = did;
    areq->reg_prev    = NULL;
    areq->reg_next    = g_live_async_head;
    if (g_live_async_head) {
        g_live_async_head->reg_prev = areq;
    }
    g_live_async_head = areq;
    webr_mutex_unlock(&g_async_reg_mu);
}

static void async_reg_unlink_locked(webr_net_async_req_t *areq) {
    if (areq->reg_prev) {
        areq->reg_prev->reg_next = areq->reg_next;
    } else if (g_live_async_head == areq) {
        g_live_async_head = areq->reg_next;
    }
    if (areq->reg_next) {
        areq->reg_next->reg_prev = areq->reg_prev;
    }
    areq->reg_prev = NULL;
    areq->reg_next = NULL;
}

static void async_client_link(webr_net_client_t *client, webr_net_async_req_t *areq) {
    areq->prev = NULL;
    areq->next = client->async_head;
    if (client->async_head) {
        client->async_head->prev = areq;
    }
    client->async_head = areq;
    client->inflight_count++;
}

static void async_client_unlink(webr_net_async_req_t *areq) {
    webr_net_client_t *client = areq->client;
    if (!client) {
        return;
    }
    if (areq->prev) {
        areq->prev->next = areq->next;
    } else if (client->async_head == areq) {
        client->async_head = areq->next;
    }
    if (areq->next) {
        areq->next->prev = areq->prev;
    }
    areq->prev = NULL;
    areq->next = NULL;
    if (client->inflight_count > 0) {
        client->inflight_count--;
    }
}

static void async_cancel_timer(webr_net_async_req_t *areq) {
    if (areq->timer_id != 0 && areq->client && areq->client->loop) {
        (void)webr_loop_timer_cancel(areq->client->loop, areq->timer_id);
        areq->timer_id = 0;
    }
}

static void async_release_curl_handles(webr_net_async_req_t *areq) {
    if (areq->easy) {
        if (areq->client && areq->client->multi) {
            (void)curl_multi_remove_handle(areq->client->multi, areq->easy);
        }
        curl_easy_cleanup(areq->easy);
        areq->easy = NULL;
    }
    if (areq->hdr_list) {
        curl_slist_free_all(areq->hdr_list);
        areq->hdr_list = NULL;
    }
    if (areq->resolve_list) {
        curl_slist_free_all(areq->resolve_list);
        areq->resolve_list = NULL;
    }
}

static void async_release_hop_resources(webr_net_async_req_t *areq) {
    async_release_curl_handles(areq);
    xfer_cleanup(&areq->xfer);
}

static void async_req_free(webr_net_async_req_t *areq) {
    if (!areq) {
        return;
    }
    async_cancel_timer(areq);
    async_release_hop_resources(areq);
    webr_http_resp_free(&areq->resp);

    free(areq->orig_method);
    free(areq->current_method);
    free(areq->current_url);
    if (areq->req_headers) {
        for (size_t i = 0; i < areq->req_header_count; i++) {
            free(areq->req_headers[i].name);
            free(areq->req_headers[i].value);
        }
        free(areq->req_headers);
    }
    free(areq->body);
    free(areq->content_type);
    free(areq);
}

static void async_invoke_and_free(webr_net_async_req_t *areq) {
    async_client_unlink(areq);
    areq->client = NULL;

    if (areq->on_done) {
        if (areq->final_status == WEBR_OK) {
            areq->on_done(WEBR_OK, &areq->resp, NULL, areq->ud);
        } else {
            areq->on_done(areq->final_status, NULL,
                          areq->err_msg[0] ? areq->err_msg : "HTTP request failed",
                          areq->ud);
        }
    }

    async_req_free(areq);
}

static void async_deliver_task_cb(void *ud) {
    uintptr_t             id   = (uintptr_t)ud;
    webr_net_async_req_t *areq = NULL;

    webr_mutex_lock(&g_async_reg_mu);
    for (webr_net_async_req_t *cur = g_live_async_head; cur != NULL; cur = cur->reg_next) {
        if (cur->delivery_id == id) {
            areq = cur;
            async_reg_unlink_locked(areq);
            break;
        }
    }
    webr_mutex_unlock(&g_async_reg_mu);

    if (!areq) {
        return; /* cancelled or client destroyed before task ran */
    }

    async_invoke_and_free(areq);
}

static void async_schedule_done(webr_net_async_req_t *areq, webr_status_t status,
                                const char *err_msg) {
    if (areq->finishing) {
        return;
    }
    areq->finishing    = true;
    areq->final_status = status;
    if (err_msg && err_msg[0] != '\0') {
        (void)snprintf(areq->err_msg, sizeof(areq->err_msg), "%s", err_msg);
    } else {
        areq->err_msg[0] = '\0';
    }

    async_cancel_timer(areq);
    async_release_hop_resources(areq);

    webr_net_client_t *client = areq->client;
    if (client && client->loop &&
        webr_loop_post_task(client->loop, WEBR_TASK_P2_IO, async_deliver_task_cb,
                            (void *)areq->delivery_id)) {
        return;
    }

    /* Post failed (OOM): never invoke re-entrantly inside webr_net_fetch_async */
    if (areq->in_start) {
        areq->post_failed = true;
        return;
    }

    /* Fallback during loop execution to avoid leaking areq on OOM */
    webr_mutex_lock(&g_async_reg_mu);
    async_reg_unlink_locked(areq);
    webr_mutex_unlock(&g_async_reg_mu);
    async_invoke_and_free(areq);
}

static void async_timeout_cb(webr_timer_id_t id, void *ud) {
    webr_net_async_req_t *areq = (webr_net_async_req_t *)ud;
    if (!areq) {
        return;
    }
    if (areq->timer_id == id) {
        areq->timer_id = 0;
    }
    if (areq->finishing) {
        return;
    }
    if (areq->client) {
        webr_err_set(areq->client->err, WEBR_ERR_TIMEOUT, "HTTP request timed out");
    }
    async_schedule_done(areq, WEBR_ERR_TIMEOUT, "HTTP request timed out");
}

static void async_start_hop(webr_net_async_req_t *areq) {
    webr_net_client_t *client = areq->client;

    if (webr_loop_is_cancelled(client->loop)) {
        webr_err_set(client->err, WEBR_ERR_CANCELLED, "HTTP request cancelled");
        async_schedule_done(areq, WEBR_ERR_CANCELLED, "HTTP request cancelled");
        return;
    }

    uint64_t now = webr_now_ms();
    if (now >= areq->deadline_ms) {
        webr_err_set(client->err, WEBR_ERR_TIMEOUT, "HTTP request timed out");
        async_schedule_done(areq, WEBR_ERR_TIMEOUT, "HTTP request timed out");
        return;
    }

    /* 1. Parse and validate URL scheme (HTTP/HTTPS only for network fetch) */
    webr_parsed_url_t parsed;
    if (!webr_url_parse(areq->current_url, NULL, &parsed)) {
        char msg[256];
        (void)snprintf(msg, sizeof(msg), "invalid URL '%.180s'", areq->current_url);
        webr_err_set(client->err, WEBR_ERR_INVALID_ARG, msg);
        async_schedule_done(areq, WEBR_ERR_INVALID_ARG, msg);
        return;
    }
    if (strcmp(parsed.scheme, "http") != 0 && strcmp(parsed.scheme, "https") != 0) {
        webr_status_t st = webr_url_is_allowed_scheme(parsed.scheme)
                               ? WEBR_ERR_INVALID_ARG
                               : WEBR_ERR_POLICY_DENIED;
        char msg[256];
        (void)snprintf(msg, sizeof(msg), "unsupported or disallowed scheme '%.32s'",
                       parsed.scheme);
        webr_err_set(client->err, st, msg);
        webr_url_free(&parsed);
        async_schedule_done(areq, st, msg);
        return;
    }
    if (parsed.host[0] == '\0') {
        webr_err_set(client->err, WEBR_ERR_INVALID_ARG, "URL missing host");
        webr_url_free(&parsed);
        async_schedule_done(areq, WEBR_ERR_INVALID_ARG, "URL missing host");
        return;
    }

    /* Normalize current_url to canonical href */
    char *canon_url = raw_strdup(parsed.href);
    if (!canon_url) {
        webr_url_free(&parsed);
        webr_err_set(client->err, WEBR_ERR_OOM, "out of memory");
        async_schedule_done(areq, WEBR_ERR_OOM, "out of memory");
        return;
    }
    free(areq->current_url);
    areq->current_url = canon_url;

    /* 2. Host policy hook arbitration */
    if (client->has_host_hooks && client->host_hooks.policy_check_url) {
        const char *ip_hint = is_ip_literal(parsed.host) ? parsed.host : NULL;
        if (!client->host_hooks.policy_check_url(client->host_hooks.user_data,
                                                 areq->current_url, ip_hint,
                                                 areq->current_method)) {
            char msg[256];
            (void)snprintf(msg, sizeof(msg), "host policy denied request to '%.180s'",
                           areq->current_url);
            webr_err_set(client->err, WEBR_ERR_POLICY_DENIED, msg);
            webr_url_free(&parsed);
            async_schedule_done(areq, WEBR_ERR_POLICY_DENIED, msg);
            return;
        }
    }

    /* 3. DNS resolution + SSRF check + DNS pinning */
    char          resolved_ip[INET6_ADDRSTRLEN];
    webr_status_t res_st = webr_net_resolve_host(parsed.host, parsed.port,
                                                 client->block_private_ips,
                                                 resolved_ip, sizeof(resolved_ip),
                                                 client->err);
    if (res_st != WEBR_OK) {
        char msg[256];
        if (res_st == WEBR_ERR_SSRF_BLOCKED) {
            (void)snprintf(msg, sizeof(msg), "SSRF blocked host '%.180s'", parsed.host);
        } else {
            (void)snprintf(msg, sizeof(msg), "DNS resolution failed for '%.180s'", parsed.host);
        }
        webr_url_free(&parsed);
        async_schedule_done(areq, res_st, msg);
        return;
    }

    /* 4. Configure CURL easy handle for this hop */
    CURL *easy = curl_easy_init();
    if (!easy) {
        webr_url_free(&parsed);
        webr_err_set(client->err, WEBR_ERR_OOM, "curl_easy_init failed");
        async_schedule_done(areq, WEBR_ERR_OOM, "curl_easy_init failed");
        return;
    }

    memset(&areq->xfer, 0, sizeof(areq->xfer));
    areq->xfer.client           = client;
    areq->xfer.async_req        = areq;
    areq->xfer.current_url      = areq->current_url;
    areq->xfer.redirect_count   = areq->redirect_count;
    areq->xfer.follow_redirects = areq->follow_redirects;
    areq->xfer.max_resp_bytes   = areq->max_resp_bytes;
    webr_sbuf_init(&areq->xfer.body_buf, NULL);

    struct curl_slist *resolve_list = NULL;
    struct curl_slist *hdr_list     = NULL;
    bool               setup_ok     = build_resolve_list(&parsed, resolved_ip, &resolve_list);
    if (setup_ok) {
        setup_ok = build_hop_headers(client, areq->current_url, areq->current_method,
                                     areq->orig_method, areq->req_headers, areq->req_header_count,
                                     areq->body, areq->body_len, areq->content_type,
                                     areq->crossed_origin, areq->is_same_site,
                                     areq->send_cookies, areq->is_top_level_nav, &hdr_list);
    }

    if (!setup_ok) {
        curl_slist_free_all(hdr_list);
        curl_slist_free_all(resolve_list);
        curl_easy_cleanup(easy);
        xfer_cleanup(&areq->xfer);
        webr_url_free(&parsed);
        webr_err_set(client->err, WEBR_ERR_OOM, "out of memory building HTTP request");
        async_schedule_done(areq, WEBR_ERR_OOM, "out of memory building HTTP request");
        return;
    }

    uint64_t rem_ms = (areq->deadline_ms > now) ? (areq->deadline_ms - now) : 1ULL;
    configure_easy_handle(easy, client, &areq->xfer, areq->current_url, areq->current_method,
                          areq->body, areq->body_len, rem_ms, resolve_list, hdr_list);

    CURLMcode mc = curl_multi_add_handle(client->multi, easy);
    webr_url_free(&parsed);
    if (mc != CURLM_OK) {
        char msg[256];
        (void)snprintf(msg, sizeof(msg), "curl_multi_add_handle failed: %.180s",
                       curl_multi_strerror(mc));
        webr_err_set(client->err, WEBR_ERR_NETWORK, msg);
        curl_slist_free_all(hdr_list);
        curl_slist_free_all(resolve_list);
        curl_easy_cleanup(easy);
        xfer_cleanup(&areq->xfer);
        async_schedule_done(areq, WEBR_ERR_NETWORK, msg);
        return;
    }

    areq->easy         = easy;
    areq->hdr_list     = hdr_list;
    areq->resolve_list = resolve_list;

    curl_kick_multi(client);
}

static void async_on_hop_done(webr_net_async_req_t *areq) {
    if (!areq || areq->finishing) {
        return;
    }
    webr_net_client_t *client = areq->client;

    async_release_curl_handles(areq);

    /* Evaluate transfer outcome */
    if (webr_loop_is_cancelled(client->loop)) {
        webr_err_set(client->err, WEBR_ERR_CANCELLED, "HTTP request cancelled");
        async_schedule_done(areq, WEBR_ERR_CANCELLED, "HTTP request cancelled");
        return;
    }
    if (areq->xfer.exceeded_limit) {
        char msg[256];
        (void)snprintf(msg, sizeof(msg), "response body exceeded max_resp_bytes (%zu)",
                       areq->max_resp_bytes);
        webr_err_set(client->err, WEBR_ERR_RESOURCE_LIMIT, msg);
        async_schedule_done(areq, WEBR_ERR_RESOURCE_LIMIT, msg);
        return;
    }
    if (areq->xfer.oom) {
        webr_err_set(client->err, WEBR_ERR_OOM, "out of memory reading HTTP response");
        async_schedule_done(areq, WEBR_ERR_OOM, "out of memory reading HTTP response");
        return;
    }
    if (areq->xfer.aborted_by_cb) {
        webr_err_set(client->err, WEBR_ERR_CANCELLED, "HTTP transfer aborted by callback");
        async_schedule_done(areq, WEBR_ERR_CANCELLED, "HTTP transfer aborted by callback");
        return;
    }
    if (areq->xfer.curl_result == CURLE_OPERATION_TIMEDOUT) {
        webr_err_set(client->err, WEBR_ERR_TIMEOUT, "HTTP request timed out");
        async_schedule_done(areq, WEBR_ERR_TIMEOUT, "HTTP request timed out");
        return;
    }
    if (areq->xfer.curl_result != CURLE_OK) {
        char msg[256];
        (void)snprintf(msg, sizeof(msg), "HTTP transport error: %.180s",
                       curl_easy_strerror(areq->xfer.curl_result));
        webr_err_set(client->err, WEBR_ERR_NETWORK, msg);
        async_schedule_done(areq, WEBR_ERR_NETWORK, msg);
        return;
    }

    /* 5. Handle Redirects (301/302/303/307/308) */
    if (areq->follow_redirects && is_redirect_status(areq->xfer.status_code) &&
        areq->xfer.location) {
        if (areq->redirect_count >= WEBR_NET_MAX_REDIRECTS) {
            char msg[256];
            (void)snprintf(msg, sizeof(msg), "exceeded max redirects (%u)",
                           WEBR_NET_MAX_REDIRECTS);
            webr_err_set(client->err, WEBR_ERR_NETWORK, msg);
            async_schedule_done(areq, WEBR_ERR_NETWORK, msg);
            return;
        }

        webr_parsed_url_t next_u;
        if (!webr_url_parse(areq->xfer.location, areq->current_url, &next_u)) {
            char msg[256];
            (void)snprintf(msg, sizeof(msg), "invalid redirect Location '%.180s'",
                           areq->xfer.location);
            webr_err_set(client->err, WEBR_ERR_NETWORK, msg);
            async_schedule_done(areq, WEBR_ERR_NETWORK, msg);
            return;
        }

        bool same_orig = webr_url_same_origin(areq->current_url, next_u.href);
        if (!same_orig) {
            areq->crossed_origin = true;
            areq->is_same_site   = false;
        }

        /* Method & body rules per RFC 9110 / Fetch */
        bool drop_body   = false;
        bool force_get   = false;
        if (areq->xfer.status_code == 303) {
            if (strcasecmp(areq->current_method, "HEAD") != 0) {
                force_get = true;
            }
            drop_body = true;
        } else if ((areq->xfer.status_code == 301 || areq->xfer.status_code == 302) &&
                   strcasecmp(areq->current_method, "POST") == 0) {
            force_get = true;
            drop_body = true;
        }

        if (force_get) {
            char *get_str = raw_strdup("GET");
            if (!get_str) {
                webr_url_free(&next_u);
                webr_err_set(client->err, WEBR_ERR_OOM, "out of memory");
                async_schedule_done(areq, WEBR_ERR_OOM, "out of memory");
                return;
            }
            free(areq->current_method);
            areq->current_method = get_str;
        }
        if (drop_body) {
            free(areq->body);
            areq->body     = NULL;
            areq->body_len = 0;
            free(areq->content_type);
            areq->content_type = NULL;
        }

        char *next_url = raw_strdup(next_u.href);
        webr_url_free(&next_u);
        xfer_cleanup(&areq->xfer);
        if (!next_url) {
            webr_err_set(client->err, WEBR_ERR_OOM, "out of memory duplicating redirect URL");
            async_schedule_done(areq, WEBR_ERR_OOM, "out of memory duplicating redirect URL");
            return;
        }
        free(areq->current_url);
        areq->current_url = next_url;
        areq->redirect_count++;
        async_start_hop(areq);
        return;
    }

    /* 6. Final non-redirect response: populate areq->resp */
    webr_buf_t detached = { NULL, 0 };
    if (!webr_sbuf_detach(&areq->xfer.body_buf, &detached)) {
        webr_err_set(client->err, WEBR_ERR_OOM, "out of memory detaching body");
        async_schedule_done(areq, WEBR_ERR_OOM, "out of memory detaching body");
        return;
    }

    areq->resp.status_code    = areq->xfer.status_code;
    areq->resp.final_url      = areq->current_url;
    areq->current_url         = NULL;
    areq->resp.content_type   = areq->xfer.content_type;
    areq->xfer.content_type   = NULL;
    areq->resp.charset        = areq->xfer.charset;
    areq->xfer.charset        = NULL;
    areq->resp.headers        = areq->xfer.headers;
    areq->resp.header_count   = areq->xfer.header_count;
    areq->xfer.headers        = NULL;
    areq->xfer.header_count   = 0;
    areq->xfer.header_cap     = 0;
    areq->resp.redirect_count = areq->redirect_count;
    areq->resp.body           = detached.data;
    areq->resp.body_len       = detached.len;

    xfer_cleanup(&areq->xfer);
    async_schedule_done(areq, WEBR_OK, NULL);
}

webr_net_async_req_t *webr_net_fetch_async(webr_net_client_t *client, const webr_http_req_t *req,
                                           webr_net_done_cb on_done, void *ud) {
    if (!client || !req || !req->url || req->url[0] == '\0' ||
        (req->header_count > 0 && !req->headers) ||
        (req->body_len > 0 && !req->body)) {
        webr_err_set(client ? client->err : NULL, WEBR_ERR_INVALID_ARG,
                     "invalid request arguments to webr_net_fetch_async");
        return NULL;
    }

    webr_net_async_req_t *areq = (webr_net_async_req_t *)calloc(1u, sizeof(*areq));
    if (!areq) {
        webr_err_set(client->err, WEBR_ERR_OOM, "out of memory allocating async request");
        return NULL;
    }

    uint32_t timeout_ms = (req->timeout_ms > 0) ? req->timeout_ms : client->default_timeout_ms;
    if (timeout_ms == 0) {
        timeout_ms = WEBR_NET_DEFAULT_TIMEOUT_MS;
    }

    areq->client           = client;
    areq->on_done          = on_done;
    areq->ud               = ud;
    areq->max_resp_bytes   = (req->max_resp_bytes > 0)
                                 ? req->max_resp_bytes
                                 : WEBR_NET_MAX_HTML_BYTES;
    areq->timeout_ms       = timeout_ms;
    areq->deadline_ms      = webr_now_ms() + (uint64_t)timeout_ms;
    areq->follow_redirects = req->follow_redirects;
    areq->is_top_level_nav = req->is_top_level_nav;
    areq->send_cookies     = req->send_cookies;
    areq->is_same_site     = true;
    webr_sbuf_init(&areq->xfer.body_buf, NULL);

    /* Deep-copy method, URL, headers, body, content_type */
    const char *method = (req->method && req->method[0] != '\0') ? req->method : "GET";
    areq->orig_method    = raw_strdup(method);
    areq->current_method = raw_strdup(method);
    areq->current_url    = raw_strdup(req->url);
    if (!areq->orig_method || !areq->current_method || !areq->current_url) {
        areq->client = NULL;
        async_req_free(areq);
        webr_err_set(client->err, WEBR_ERR_OOM, "out of memory copying async request");
        return NULL;
    }

    if (req->header_count > 0) {
        areq->req_headers = (webr_http_header_t *)calloc(req->header_count,
                                                         sizeof(webr_http_header_t));
        if (!areq->req_headers) {
            areq->client = NULL;
            async_req_free(areq);
            webr_err_set(client->err, WEBR_ERR_OOM, "out of memory copying request headers");
            return NULL;
        }
        areq->req_header_count = req->header_count;
        for (size_t i = 0; i < req->header_count; i++) {
            if (req->headers[i].name) {
                areq->req_headers[i].name = raw_strdup(req->headers[i].name);
                if (!areq->req_headers[i].name) {
                    areq->client = NULL;
                    async_req_free(areq);
                    webr_err_set(client->err, WEBR_ERR_OOM, "out of memory copying header name");
                    return NULL;
                }
            }
            if (req->headers[i].value) {
                areq->req_headers[i].value = raw_strdup(req->headers[i].value);
                if (!areq->req_headers[i].value) {
                    areq->client = NULL;
                    async_req_free(areq);
                    webr_err_set(client->err, WEBR_ERR_OOM, "out of memory copying header value");
                    return NULL;
                }
            }
        }
    }

    if (req->body && req->body_len > 0) {
        areq->body = malloc(req->body_len);
        if (!areq->body) {
            areq->client = NULL;
            async_req_free(areq);
            webr_err_set(client->err, WEBR_ERR_OOM, "out of memory copying request body");
            return NULL;
        }
        memcpy(areq->body, req->body, req->body_len);
        areq->body_len = req->body_len;
    }

    if (req->content_type && req->content_type[0] != '\0') {
        areq->content_type = raw_strdup(req->content_type);
        if (!areq->content_type) {
            areq->client = NULL;
            async_req_free(areq);
            webr_err_set(client->err, WEBR_ERR_OOM, "out of memory copying content_type");
            return NULL;
        }
    }

    /* Install per-request timeout timer on shared loop */
    areq->timer_id = webr_loop_timer_add(client->loop, (uint64_t)timeout_ms, 0u,
                                         async_timeout_cb, areq);
    if (areq->timer_id == 0) {
        areq->client = NULL;
        async_req_free(areq);
        webr_err_set(client->err, WEBR_ERR_OOM, "failed to schedule async request timeout timer");
        return NULL;
    }

    async_reg_add(areq);
    async_client_link(client, areq);

    areq->in_start = true;
    async_start_hop(areq);
    areq->in_start = false;

    if (areq->post_failed) {
        webr_net_fetch_cancel(areq);
        webr_err_set(client->err, WEBR_ERR_OOM, "failed to post async completion task");
        return NULL;
    }

    return areq;
}

void webr_net_fetch_cancel(webr_net_async_req_t *areq) {
    if (!areq) {
        return;
    }

    bool found = false;
    webr_mutex_lock(&g_async_reg_mu);
    for (webr_net_async_req_t *cur = g_live_async_head; cur != NULL; cur = cur->reg_next) {
        if (cur == areq) {
            async_reg_unlink_locked(areq);
            found = true;
            break;
        }
    }
    webr_mutex_unlock(&g_async_reg_mu);

    if (!found) {
        return;
    }

    async_cancel_timer(areq);
    async_release_hop_resources(areq);
    async_client_unlink(areq);
    areq->client = NULL;
    async_req_free(areq);
}

size_t webr_net_client_inflight_count(const webr_net_client_t *client) {
    return client ? client->inflight_count : 0u;
}

void webr_http_resp_free(webr_http_resp_t *resp) {
    if (!resp) {
        return;
    }
    free(resp->final_url);
    free(resp->content_type);
    free(resp->charset);
    for (size_t i = 0; i < resp->header_count; i++) {
        free(resp->headers[i].name);
        free(resp->headers[i].value);
    }
    free(resp->headers);
    free(resp->body);
    memset(resp, 0, sizeof(*resp));
}

const char *webr_http_resp_header(const webr_http_resp_t *resp, const char *name) {
    if (!resp || !name || name[0] == '\0') {
        return NULL;
    }
    for (size_t i = 0; i < resp->header_count; i++) {
        if (resp->headers[i].name && strcasecmp(resp->headers[i].name, name) == 0) {
            return resp->headers[i].value;
        }
    }
    return NULL;
}
