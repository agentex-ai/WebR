#include "daemon/webrd_server.h"

#include "base/webr_base.h"
#include "base/webr_platform.h"
#include "webr/webr.h"
#include "yyjson.h"

#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#  include <sys/prctl.h>
#endif
#if !defined(_WIN32)
#  include <sys/resource.h>
#  include <sys/stat.h>
#  include <sys/un.h>
#  include <sys/wait.h>
#endif

#define WEBRD_MAX_HDR_BYTES   (32u * 1024u)
#define WEBRD_MAX_BODY_BYTES  (16u * 1024u * 1024u)
#define WEBRD_MAX_WS_BYTES    (16u * 1024u * 1024u)
#define WEBRD_IO_TIMEOUT_MS   30000
#define WEBRD_TOKEN_BYTES     32u
#define WEBRD_TOKEN_HEX_LEN   (WEBRD_TOKEN_BYTES * 2u)
#define WEBRD_TOKEN_BUF_SIZE  128u
#define WEBRD_ID_MAX          32u

#ifdef WEBR_PROFILE_PORTABLE
#define WEBRD_PROFILE_STR "portable"
#else
#define WEBRD_PROFILE_STR "minimal"
#endif

static volatile sig_atomic_t g_stop_requested = 0;

static void on_stop_signal(int sig) {
    (void)sig;
    g_stop_requested = 1;
}

#if defined(_WIN32)
static BOOL WINAPI win_ctrl_handler(DWORD ctrl_type) {
    (void)ctrl_type;
    g_stop_requested = 1;
    return TRUE;
}
#endif

static void install_signal_handlers(void) {
#if defined(_WIN32)
    (void)SetConsoleCtrlHandler(win_ctrl_handler, TRUE);
    (void)signal(SIGINT, on_stop_signal);
    (void)signal(SIGTERM, on_stop_signal);
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Interrupt poll/accept cleanly */
    (void)sigaction(SIGINT, &sa, NULL);
    (void)sigaction(SIGTERM, &sa, NULL);

    struct sigaction sa_ign;
    memset(&sa_ign, 0, sizeof(sa_ign));
    sa_ign.sa_handler = SIG_IGN;
    sigemptyset(&sa_ign.sa_mask);
    (void)sigaction(SIGPIPE, &sa_ign, NULL);
#endif
}

void webrd_config_init(webrd_config_t *cfg) {
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->block_private_ips = true;
    cfg->isolation         = WEBRD_ISOLATION_THREAD;
}

const char *webrd_isolation_name(webrd_isolation_t iso) {
    switch (iso) {
    case WEBRD_ISOLATION_THREAD:
        return "thread";
    case WEBRD_ISOLATION_EXTERNAL:
        return "external";
    case WEBRD_ISOLATION_PROCESS:
        return "process";
    default:
        return "unknown";
    }
}

/* ==========================================================================
 * Pure C11 SHA-1 (FIPS 180-4) & Base64 for RFC 6455 Handshake
 * ========================================================================== */
typedef struct webrd_sha1_ctx {
    uint32_t state[5];
    uint64_t count;
    uint8_t  buffer[64];
} webrd_sha1_ctx_t;

static uint32_t sha1_rotl(uint32_t v, unsigned int bits) {
    return (v << bits) | (v >> (32u - bits));
}

static void sha1_transform(uint32_t state[5], const uint8_t block[64]) {
    uint32_t w[80];
    for (size_t i = 0; i < 16u; i++) {
        w[i] = ((uint32_t)block[i * 4u] << 24) |
               ((uint32_t)block[i * 4u + 1u] << 16) |
               ((uint32_t)block[i * 4u + 2u] << 8) |
               ((uint32_t)block[i * 4u + 3u]);
    }
    for (size_t i = 16u; i < 80u; i++) {
        w[i] = sha1_rotl(w[i - 3u] ^ w[i - 8u] ^ w[i - 14u] ^ w[i - 16u], 1u);
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];

    for (size_t i = 0; i < 80u; i++) {
        uint32_t f = 0;
        uint32_t k = 0;
        if (i < 20u) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999u;
        } else if (i < 40u) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1u;
        } else if (i < 60u) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCu;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6u;
        }
        uint32_t temp = sha1_rotl(a, 5u) + f + e + k + w[i];
        e = d;
        d = c;
        c = sha1_rotl(b, 30u);
        b = a;
        a = temp;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

static void sha1_init(webrd_sha1_ctx_t *ctx) {
    ctx->state[0] = 0x67452301u;
    ctx->state[1] = 0xEFCDAB89u;
    ctx->state[2] = 0x98BADCFEu;
    ctx->state[3] = 0x10325476u;
    ctx->state[4] = 0xC3D2E1F0u;
    ctx->count    = 0;
    memset(ctx->buffer, 0, sizeof(ctx->buffer));
}

static void sha1_update(webrd_sha1_ctx_t *ctx, const uint8_t *data, size_t len) {
    size_t idx = (size_t)(ctx->count & 63u);
    ctx->count += (uint64_t)len;

    for (size_t i = 0; i < len; i++) {
        ctx->buffer[idx++] = data[i];
        if (idx == 64u) {
            sha1_transform(ctx->state, ctx->buffer);
            idx = 0;
        }
    }
}

static void sha1_final(webrd_sha1_ctx_t *ctx, uint8_t digest[20]) {
    uint64_t bit_count = ctx->count * 8u;
    uint8_t  pad       = 0x80u;
    sha1_update(ctx, &pad, 1u);

    uint8_t zero = 0u;
    while ((ctx->count & 63u) != 56u) {
        sha1_update(ctx, &zero, 1u);
    }

    uint8_t len_be[8];
    for (int i = 0; i < 8; i++) {
        len_be[i] = (uint8_t)((bit_count >> (56 - i * 8)) & 0xFFu);
    }
    sha1_update(ctx, len_be, 8u);

    for (size_t i = 0; i < 5u; i++) {
        digest[i * 4u]      = (uint8_t)((ctx->state[i] >> 24) & 0xFFu);
        digest[i * 4u + 1u] = (uint8_t)((ctx->state[i] >> 16) & 0xFFu);
        digest[i * 4u + 2u] = (uint8_t)((ctx->state[i] >> 8) & 0xFFu);
        digest[i * 4u + 3u] = (uint8_t)(ctx->state[i] & 0xFFu);
    }
}

static size_t base64_encode(const uint8_t *in, size_t in_len, char *out, size_t out_cap) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t out_len = ((in_len + 2u) / 3u) * 4u;
    if (out_cap < out_len + 1u) {
        return 0;
    }
    size_t j = 0;
    for (size_t i = 0; i < in_len; i += 3u) {
        uint32_t v = ((uint32_t)in[i]) << 16;
        if (i + 1u < in_len) {
            v |= ((uint32_t)in[i + 1u]) << 8;
        }
        if (i + 2u < in_len) {
            v |= (uint32_t)in[i + 2u];
        }
        out[j++] = tbl[(v >> 18) & 0x3Fu];
        out[j++] = tbl[(v >> 12) & 0x3Fu];
        out[j++] = (i + 1u < in_len) ? tbl[(v >> 6) & 0x3Fu] : '=';
        out[j++] = (i + 2u < in_len) ? tbl[v & 0x3Fu] : '=';
    }
    out[j] = '\0';
    return j;
}

static bool compute_ws_accept(const char *client_key, char out_accept[64]) {
    static const char ws_guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    webrd_sha1_ctx_t ctx;
    uint8_t          digest[20];
    sha1_init(&ctx);
    sha1_update(&ctx, (const uint8_t *)client_key, strlen(client_key));
    sha1_update(&ctx, (const uint8_t *)ws_guid, sizeof(ws_guid) - 1u);
    sha1_final(&ctx, digest);
    return base64_encode(digest, sizeof(digest), out_accept, 64u) > 0;
}

/* ==========================================================================
 * Security & String Helpers
 * ========================================================================== */
static bool generate_hex_token(char out_hex[WEBRD_TOKEN_BUF_SIZE]) {
    static const char hex[] = "0123456789abcdef";
    uint8_t           rnd[WEBRD_TOKEN_BYTES];

    if (!webr_random_bytes(rnd, sizeof(rnd))) {
        return false;
    }

    for (size_t i = 0; i < sizeof(rnd); i++) {
        out_hex[i * 2u]      = hex[(rnd[i] >> 4) & 0x0Fu];
        out_hex[i * 2u + 1u] = hex[rnd[i] & 0x0Fu];
    }
    out_hex[WEBRD_TOKEN_HEX_LEN] = '\0';
    return true;
}

static bool ct_streq(const char *a, const char *b) {
    if (!a || !b) {
        return false;
    }
    size_t la   = strlen(a);
    size_t lb   = strlen(b);
    size_t n    = la > lb ? la : lb;
    uint8_t diff = (uint8_t)(la != lb);
    for (size_t i = 0; i < n; i++) {
        uint8_t ca = (i < la) ? (uint8_t)a[i] : 0u;
        uint8_t cb = (i < lb) ? (uint8_t)b[i] : 0u;
        diff |= (uint8_t)(ca ^ cb);
    }
    return diff == 0;
}

static bool str_eq_ci(const char *a, const char *b) {
    if (!a || !b) {
        return false;
    }
    return strcasecmp(a, b) == 0;
}

static bool str_contains_token_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || !*needle) {
        return false;
    }
    size_t nlen = strlen(needle);
    const char *p = haystack;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) {
            p++;
        }
        const char *start = p;
        while (*p && !isspace((unsigned char)*p) && *p != ',') {
            p++;
        }
        size_t tlen = (size_t)(p - start);
        if (tlen == nlen && strncasecmp(start, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static char *trim_inplace(char *s) {
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1u])) {
        s[--n] = '\0';
    }
    return s;
}

static bool is_loopback_host(const char *host) {
    if (!host || !*host) {
        return false;
    }
    char buf[128];
    size_t len = strlen(host);
    if (len >= sizeof(buf)) {
        return false;
    }
    memcpy(buf, host, len + 1u);
    if (buf[0] == '[') {
        char *rb = strchr(buf, ']');
        if (!rb) {
            return false;
        }
        *rb = '\0';
        return strcmp(buf + 1, "::1") == 0;
    }
    char *colon = strchr(buf, ':');
    if (colon) {
        *colon = '\0';
    }
    return strcasecmp(buf, "localhost") == 0 || strcmp(buf, "127.0.0.1") == 0;
}

static bool is_allowed_host_header(const char *host, bool is_tcp, bool unsafe_bind_all) {
    if (!is_tcp) {
        if (!host || !*host) {
            return true;
        }
        return is_loopback_host(host) || strcasecmp(host, "unix") == 0;
    }
    if (!host || !*host) {
        return false;
    }
    if (unsafe_bind_all) {
        return true;
    }
    return is_loopback_host(host);
}

static bool is_allowed_ws_origin(const char *origin) {
    if (!origin || !*origin) {
        return true;
    }
    /* Reject any non-empty external Origin (CSWSH protection). */
    const char *p = origin;
    if (strncasecmp(p, "http://", 7) == 0) {
        p += 7;
    } else if (strncasecmp(p, "https://", 8) == 0) {
        p += 8;
    } else {
        return false;
    }
    const char *slash = strchr(p, '/');
    char host_buf[128];
    size_t hlen = slash ? (size_t)(slash - p) : strlen(p);
    if (hlen == 0 || hlen >= sizeof(host_buf)) {
        return false;
    }
    memcpy(host_buf, p, hlen);
    host_buf[hlen] = '\0';
    return is_loopback_host(host_buf);
}

static bool is_wildcard_bind(const char *host) {
    if (!host || !*host) {
        return false;
    }
    return strcmp(host, "0.0.0.0") == 0 || strcmp(host, "::") == 0 || strcmp(host, "[::]") == 0;
}

static void json_escape_append(webr_sbuf_t *sb, const char *s, size_t len) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':
            webr_sbuf_append(sb, "\\\"", 2u);
            break;
        case '\\':
            webr_sbuf_append(sb, "\\\\", 2u);
            break;
        case '\b':
            webr_sbuf_append(sb, "\\b", 2u);
            break;
        case '\f':
            webr_sbuf_append(sb, "\\f", 2u);
            break;
        case '\n':
            webr_sbuf_append(sb, "\\n", 2u);
            break;
        case '\r':
            webr_sbuf_append(sb, "\\r", 2u);
            break;
        case '\t':
            webr_sbuf_append(sb, "\\t", 2u);
            break;
        default:
            if (c < 0x20u) {
                char esc[6] = { '\\', 'u', '0', '0', hex[(c >> 4) & 0x0Fu], hex[c & 0x0Fu] };
                webr_sbuf_append(sb, esc, 6u);
            } else {
                webr_sbuf_append_char(sb, (char)c);
            }
            break;
        }
    }
}

static void json_append_quoted(webr_sbuf_t *sb, const char *s) {
    webr_sbuf_append_char(sb, '"');
    if (s) {
        json_escape_append(sb, s, strlen(s));
    }
    webr_sbuf_append_char(sb, '"');
}

static int webr_status_to_rpc_code(webr_status_t st) {
    switch (st) {
    case WEBR_ERR_STALE_NODE:
        return -32001;
    case WEBR_ERR_NOT_FOUND:
    case WEBR_ERR_AMBIGUOUS_TARGET:
        return -32002;
    case WEBR_ERR_NOT_VISIBLE:
    case WEBR_ERR_DISABLED:
        return -32003;
    case WEBR_ERR_TIMEOUT:
    case WEBR_ERR_CANCELLED:
        return -32004;
    case WEBR_ERR_RESOURCE_LIMIT:
    case WEBR_ERR_OOM:
        return -32005;
    case WEBR_ERR_SSRF_BLOCKED:
    case WEBR_ERR_POLICY_DENIED:
    case WEBR_ERR_NETWORK:
        return -32006;
    case WEBR_STATUS_CONFIRMATION_REQ:
        return -32007;
    case WEBR_STATUS_ESCALATION_REQUIRED:
        return -32008;
    case WEBR_ERR_INVALID_ARG:
        return -32602;
    default:
        return -32603;
    }
}

static int webr_status_to_http_code(webr_status_t st) {
    switch (st) {
    case WEBR_OK:
        return 200;
    case WEBR_ERR_INVALID_ARG:
        return 400;
    case WEBR_ERR_POLICY_DENIED:
    case WEBR_ERR_SSRF_BLOCKED:
        return 403;
    case WEBR_ERR_NOT_FOUND:
        return 404;
    case WEBR_ERR_STALE_NODE:
    case WEBR_ERR_AMBIGUOUS_TARGET:
    case WEBR_ERR_NOT_VISIBLE:
    case WEBR_ERR_DISABLED:
    case WEBR_STATUS_CONFIRMATION_REQ:
    case WEBR_STATUS_ESCALATION_REQUIRED:
        return 409;
    case WEBR_ERR_TIMEOUT:
    case WEBR_ERR_CANCELLED:
        return 504;
    case WEBR_ERR_RESOURCE_LIMIT:
    case WEBR_ERR_OOM:
        return 507;
    case WEBR_ERR_NETWORK:
        return 502;
    default:
        return 500;
    }
}

static const char *http_reason(int status) {
    switch (status) {
    case 101:
        return "Switching Protocols";
    case 200:
        return "OK";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 409:
        return "Conflict";
    case 413:
        return "Payload Too Large";
    case 500:
        return "Internal Server Error";
    case 502:
        return "Bad Gateway";
    case 504:
        return "Gateway Timeout";
    case 507:
        return "Insufficient Storage";
    default:
        return "Error";
    }
}

static const char *webr_status_name(webr_status_t st) {
    switch (st) {
    case WEBR_OK:
        return "OK";
    case WEBR_ERR_INVALID_ARG:
        return "INVALID_ARG";
    case WEBR_ERR_OOM:
        return "OOM";
    case WEBR_ERR_RESOURCE_LIMIT:
        return "RESOURCE_LIMIT";
    case WEBR_ERR_TIMEOUT:
        return "TIMEOUT";
    case WEBR_ERR_CANCELLED:
        return "CANCELLED";
    case WEBR_ERR_NETWORK:
        return "NETWORK";
    case WEBR_ERR_SSRF_BLOCKED:
        return "SSRF_BLOCKED";
    case WEBR_ERR_POLICY_DENIED:
        return "POLICY_DENIED";
    case WEBR_ERR_STALE_NODE:
        return "STALE_NODE";
    case WEBR_ERR_NOT_FOUND:
        return "NOT_FOUND";
    case WEBR_ERR_AMBIGUOUS_TARGET:
        return "AMBIGUOUS_TARGET";
    case WEBR_ERR_NOT_VISIBLE:
        return "NOT_VISIBLE";
    case WEBR_ERR_DISABLED:
        return "DISABLED";
    case WEBR_ERR_JS_EXCEPTION:
        return "JS_EXCEPTION";
    case WEBR_STATUS_CONFIRMATION_REQ:
        return "CONFIRMATION_REQUIRED";
    case WEBR_STATUS_ESCALATION_REQUIRED:
        return "ESCALATION_REQUIRED";
    default:
        return "INTERNAL";
    }
}

/* ==========================================================================
 * Daemon State: Engine, Sessions, Pages, Thread Registry
 * ========================================================================== */
typedef struct webrd_session_entry {
    bool            in_use;
    char            id[WEBRD_ID_MAX];
    webr_session_t *session;
} webrd_session_entry_t;

typedef struct webrd_page_entry {
    bool            in_use;
    char            id[WEBRD_ID_MAX];
    char            session_id[WEBRD_ID_MAX];
    webr_session_t *session;
    webr_page_t    *page;
} webrd_page_entry_t;

typedef struct webrd_thread_node {
    webr_thread_t             tid;
    bool                      done;
    webr_fd_t                 client_fd;
    struct webrd_server      *srv;
    struct webrd_thread_node *next;
} webrd_thread_node_t;

typedef struct webrd_server {
    webrd_config_t         cfg;
    bool                   is_tcp;
    bool                   token_required;
    char                   token[WEBRD_TOKEN_BUF_SIZE];
    webr_fd_t              listen_fd;
    webr_engine_t         *engine;

    webr_mutex_t           mu;
    webrd_session_entry_t *sessions;
    size_t                 sessions_cap;
    webrd_page_entry_t    *pages;
    size_t                 pages_cap;
    uint64_t               next_sid;
    uint64_t               next_pid;

    webr_mutex_t           threads_mu;
    webrd_thread_node_t   *threads;
} webrd_server_t;

static void server_count_locked(const webrd_server_t *srv, size_t *out_sessions, size_t *out_pages) {
    size_t sc = 0;
    size_t pc = 0;
    for (size_t i = 0; i < srv->sessions_cap; i++) {
        if (srv->sessions[i].in_use) {
            sc++;
        }
    }
    for (size_t i = 0; i < srv->pages_cap; i++) {
        if (srv->pages[i].in_use) {
            pc++;
        }
    }
    if (out_sessions) {
        *out_sessions = sc;
    }
    if (out_pages) {
        *out_pages = pc;
    }
}

static webr_status_t server_create_session(webrd_server_t *srv, char out_id[WEBRD_ID_MAX]) {
    webr_mutex_lock(&srv->mu);
    webr_session_t *sess = NULL;
    webr_status_t   st   = webr_session_create(srv->engine, &sess);
    if (st != WEBR_OK) {
        webr_mutex_unlock(&srv->mu);
        return st;
    }

    size_t slot = srv->sessions_cap;
    for (size_t i = 0; i < srv->sessions_cap; i++) {
        if (!srv->sessions[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == srv->sessions_cap) {
        size_t new_cap = srv->sessions_cap ? srv->sessions_cap * 2u : 8u;
        webrd_session_entry_t *arr = (webrd_session_entry_t *)realloc(
            srv->sessions, new_cap * sizeof(webrd_session_entry_t));
        if (!arr) {
            webr_session_destroy(sess);
            webr_mutex_unlock(&srv->mu);
            return WEBR_ERR_OOM;
        }
        memset(arr + srv->sessions_cap, 0,
               (new_cap - srv->sessions_cap) * sizeof(webrd_session_entry_t));
        srv->sessions     = arr;
        slot              = srv->sessions_cap;
        srv->sessions_cap = new_cap;
    }

    uint64_t num = ++srv->next_sid;
    snprintf(srv->sessions[slot].id, WEBRD_ID_MAX, "s_%llu", (unsigned long long)num);
    srv->sessions[slot].session = sess;
    srv->sessions[slot].in_use  = true;
    memcpy(out_id, srv->sessions[slot].id, WEBRD_ID_MAX);

    webr_mutex_unlock(&srv->mu);
    return WEBR_OK;
}

static webr_session_t *server_find_session_locked(webrd_server_t *srv, const char *sid) {
    if (!sid || !*sid) {
        return NULL;
    }
    for (size_t i = 0; i < srv->sessions_cap; i++) {
        if (srv->sessions[i].in_use && strcmp(srv->sessions[i].id, sid) == 0) {
            return srv->sessions[i].session;
        }
    }
    return NULL;
}

static webr_status_t server_destroy_session(webrd_server_t *srv, const char *sid) {
    webr_mutex_lock(&srv->mu);
    size_t slot = srv->sessions_cap;
    for (size_t i = 0; i < srv->sessions_cap; i++) {
        if (srv->sessions[i].in_use && strcmp(srv->sessions[i].id, sid) == 0) {
            slot = i;
            break;
        }
    }
    if (slot == srv->sessions_cap) {
        webr_mutex_unlock(&srv->mu);
        return WEBR_ERR_NOT_FOUND;
    }

    for (size_t i = 0; i < srv->pages_cap; i++) {
        if (srv->pages[i].in_use && strcmp(srv->pages[i].session_id, sid) == 0) {
            webr_page_destroy(srv->pages[i].page);
            memset(&srv->pages[i], 0, sizeof(srv->pages[i]));
        }
    }
    webr_session_destroy(srv->sessions[slot].session);
    memset(&srv->sessions[slot], 0, sizeof(srv->sessions[slot]));
    webr_mutex_unlock(&srv->mu);
    return WEBR_OK;
}

static webr_status_t server_create_page(webrd_server_t *srv, const char *sid,
                                        char out_pid[WEBRD_ID_MAX]) {
    webr_mutex_lock(&srv->mu);
    webr_session_t *sess = server_find_session_locked(srv, sid);
    if (!sess) {
        webr_mutex_unlock(&srv->mu);
        return WEBR_ERR_NOT_FOUND;
    }

    webr_page_t  *page = NULL;
    webr_status_t st   = webr_page_create(sess, &page);
    if (st != WEBR_OK) {
        webr_mutex_unlock(&srv->mu);
        return st;
    }

    size_t slot = srv->pages_cap;
    for (size_t i = 0; i < srv->pages_cap; i++) {
        if (!srv->pages[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot == srv->pages_cap) {
        size_t new_cap = srv->pages_cap ? srv->pages_cap * 2u : 16u;
        webrd_page_entry_t *arr = (webrd_page_entry_t *)realloc(
            srv->pages, new_cap * sizeof(webrd_page_entry_t));
        if (!arr) {
            webr_page_destroy(page);
            webr_mutex_unlock(&srv->mu);
            return WEBR_ERR_OOM;
        }
        memset(arr + srv->pages_cap, 0,
               (new_cap - srv->pages_cap) * sizeof(webrd_page_entry_t));
        srv->pages     = arr;
        slot           = srv->pages_cap;
        srv->pages_cap = new_cap;
    }

    uint64_t num = ++srv->next_pid;
    snprintf(srv->pages[slot].id, WEBRD_ID_MAX, "p_%llu", (unsigned long long)num);
    snprintf(srv->pages[slot].session_id, WEBRD_ID_MAX, "%s", sid);
    srv->pages[slot].session = sess;
    srv->pages[slot].page    = page;
    srv->pages[slot].in_use  = true;
    memcpy(out_pid, srv->pages[slot].id, WEBRD_ID_MAX);

    webr_mutex_unlock(&srv->mu);
    return WEBR_OK;
}

static bool server_find_page_locked(webrd_server_t *srv, const char *pid,
                                    webr_session_t **out_sess, webr_page_t **out_page) {
    if (!pid || !*pid) {
        return false;
    }
    for (size_t i = 0; i < srv->pages_cap; i++) {
        if (srv->pages[i].in_use && strcmp(srv->pages[i].id, pid) == 0) {
            if (out_sess) {
                *out_sess = srv->pages[i].session;
            }
            if (out_page) {
                *out_page = srv->pages[i].page;
            }
            return true;
        }
    }
    return false;
}

static webr_status_t server_destroy_page(webrd_server_t *srv, const char *pid) {
    webr_mutex_lock(&srv->mu);
    for (size_t i = 0; i < srv->pages_cap; i++) {
        if (srv->pages[i].in_use && strcmp(srv->pages[i].id, pid) == 0) {
            webr_page_destroy(srv->pages[i].page);
            memset(&srv->pages[i], 0, sizeof(srv->pages[i]));
            webr_mutex_unlock(&srv->mu);
            return WEBR_OK;
        }
    }
    webr_mutex_unlock(&srv->mu);
    return WEBR_ERR_NOT_FOUND;
}

static void server_cleanup_state(webrd_server_t *srv) {
    webr_mutex_lock(&srv->mu);
    for (size_t i = 0; i < srv->pages_cap; i++) {
        if (srv->pages[i].in_use) {
            webr_page_destroy(srv->pages[i].page);
            srv->pages[i].in_use = false;
        }
    }
    free(srv->pages);
    srv->pages     = NULL;
    srv->pages_cap = 0;

    for (size_t i = 0; i < srv->sessions_cap; i++) {
        if (srv->sessions[i].in_use) {
            webr_session_destroy(srv->sessions[i].session);
            srv->sessions[i].in_use = false;
        }
    }
    free(srv->sessions);
    srv->sessions     = NULL;
    srv->sessions_cap = 0;

    if (srv->engine) {
        webr_engine_destroy(srv->engine);
        srv->engine = NULL;
    }
    webr_mutex_unlock(&srv->mu);
}

/* ==========================================================================
 * Low-level Socket I/O Helpers
 * ========================================================================== */
static bool fd_read_exact(webr_fd_t fd, uint8_t *buf, size_t len, int timeout_ms) {
    size_t got = 0;
    while (got < len) {
        if (g_stop_requested) {
            return false;
        }
        webr_pollfd_t pfd;
#if defined(_WIN32)
        pfd.fd = (SOCKET)fd;
#else
        pfd.fd = (int)fd;
#endif
        pfd.events  = POLLIN;
        pfd.revents = 0;
        int pr      = webr_sock_poll(&pfd, 1, timeout_ms);
        if (pr <= 0) {
            if (pr < 0 && webr_sock_err_intr(webr_sock_last_errno())) {
                continue;
            }
            return false;
        }
        intptr_t n = webr_sock_recv(fd, buf + got, len - got);
        if (n < 0) {
            if (webr_sock_err_intr(webr_sock_last_errno())) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        got += (size_t)n;
    }
    return true;
}

static bool fd_write_all(webr_fd_t fd, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        intptr_t n = webr_sock_send(fd, buf + sent, len - sent);
        if (n < 0) {
            if (webr_sock_err_intr(webr_sock_last_errno())) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static void send_http_json(webr_fd_t fd, int status, const char *body, size_t body_len) {
    char hdr[512];
    int  hlen = snprintf(hdr, sizeof(hdr),
                         "HTTP/1.1 %d %s\r\n"
                         "Content-Type: application/json; charset=utf-8\r\n"
                         "Content-Length: %zu\r\n"
                         "Connection: close\r\n"
                         "X-Content-Type-Options: nosniff\r\n"
                         "\r\n",
                         status, http_reason(status), body_len);
    if (hlen > 0 && (size_t)hlen < sizeof(hdr)) {
        (void)fd_write_all(fd, (const uint8_t *)hdr, (size_t)hlen);
        if (body && body_len > 0) {
            (void)fd_write_all(fd, (const uint8_t *)body, body_len);
        }
    }
}

static void send_http_error(webr_fd_t fd, int status, const char *code_str, const char *msg) {
    webr_sbuf_t sb;
    webr_sbuf_init(&sb, NULL);
    webr_sbuf_append_str(&sb, "{\"ok\":false,\"error\":");
    json_append_quoted(&sb, code_str);
    webr_sbuf_append_str(&sb, ",\"message\":");
    json_append_quoted(&sb, msg ? msg : code_str);
    webr_sbuf_append_char(&sb, '}');
    send_http_json(fd, status, sb.data ? sb.data : "{}", sb.len);
    webr_sbuf_free(&sb);
}

/* ==========================================================================
 * Option Parsing Helpers (Shared between REST & WebSocket JSON-RPC)
 * ========================================================================== */
static bool query_param_bool(const char *query, const char *key, bool default_val) {
    if (!query || !key) {
        return default_val;
    }
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg_len  = amp ? (size_t)(amp - p) : strlen(p);
        if (seg_len > klen + 1u && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *val = p + klen + 1u;
            size_t      vlen = seg_len - klen - 1u;
            if ((vlen == 4u && strncasecmp(val, "true", 4u) == 0) ||
                (vlen == 1u && val[0] == '1')) {
                return true;
            }
            if ((vlen == 5u && strncasecmp(val, "false", 5u) == 0) ||
                (vlen == 1u && val[0] == '0')) {
                return false;
            }
        }
        if (!amp) {
            break;
        }
        p = amp + 1;
    }
    return default_val;
}

static void parse_snapshot_opts_json(yyjson_val *root, webr_snapshot_opts_t *opts) {
    webr_snapshot_opts_init(opts);
    if (!root || !yyjson_is_obj(root)) {
        return;
    }
    yyjson_val *v = NULL;
    if ((v = yyjson_obj_get(root, "mode")) && yyjson_is_str(v)) {
        opts->mode = yyjson_get_str(v);
    }
    if ((v = yyjson_obj_get(root, "since_epoch")) && yyjson_is_int(v)) {
        int64_t ep = yyjson_get_sint(v);
        if (ep > 0) {
            opts->since_epoch = (uint64_t)ep;
        }
    }
    if ((v = yyjson_obj_get(root, "scope_ref")) && yyjson_is_str(v)) {
        opts->scope_ref = yyjson_get_str(v);
    }
    if ((v = yyjson_obj_get(root, "max_nodes")) && yyjson_is_uint(v)) {
        opts->max_nodes = (uint32_t)yyjson_get_uint(v);
    }
    if ((v = yyjson_obj_get(root, "max_text_chars")) && yyjson_is_uint(v)) {
        opts->max_text_chars = (uint32_t)yyjson_get_uint(v);
    }
    if ((v = yyjson_obj_get(root, "include_forms")) && yyjson_is_bool(v)) {
        opts->include_forms = yyjson_get_bool(v);
    }
    if ((v = yyjson_obj_get(root, "include_structured_data")) && yyjson_is_bool(v)) {
        opts->include_structured_data = yyjson_get_bool(v);
    }
    if ((v = yyjson_obj_get(root, "include_tools")) && yyjson_is_bool(v)) {
        opts->include_tools = yyjson_get_bool(v);
    }
}

static void parse_nav_opts_json(yyjson_val *root, webr_nav_opts_t *opts, bool *out_return_snap) {
    webr_nav_opts_init(opts);
    if (out_return_snap) {
        *out_return_snap = false;
    }
    if (!root || !yyjson_is_obj(root)) {
        return;
    }
    yyjson_val *v = NULL;
    if ((v = yyjson_obj_get(root, "tier_policy"))) {
        if (yyjson_is_str(v)) {
            const char *s = yyjson_get_str(v);
            if (strcmp(s, "zero_only") == 0 || strcmp(s, "WEBR_TIER_ZERO_ONLY") == 0) {
                opts->tier_policy = WEBR_TIER_ZERO_ONLY;
            } else if (strcmp(s, "force_js") == 0 || strcmp(s, "WEBR_TIER_FORCE_JS") == 0) {
                opts->tier_policy = WEBR_TIER_FORCE_JS;
            } else {
                opts->tier_policy = WEBR_TIER_AUTO;
            }
        } else if (yyjson_is_uint(v)) {
            uint64_t tp = yyjson_get_uint(v);
            if (tp <= 2u) {
                opts->tier_policy = (webr_tier_policy_t)tp;
            }
        }
    }
    if ((v = yyjson_obj_get(root, "wait_until")) && yyjson_is_str(v)) {
        opts->wait_until = yyjson_get_str(v);
    }
    if ((v = yyjson_obj_get(root, "timeout_ms")) && yyjson_is_uint(v)) {
        opts->timeout_ms = (uint32_t)yyjson_get_uint(v);
    }
    if ((v = yyjson_obj_get(root, "load_stylesheets")) && yyjson_is_bool(v)) {
        opts->load_stylesheets = yyjson_get_bool(v);
    }
    if (out_return_snap && (v = yyjson_obj_get(root, "return_snapshot")) && yyjson_is_bool(v)) {
        *out_return_snap = yyjson_get_bool(v);
    }
}

/* ==========================================================================
 * Core Operation Builders (return JSON into webr_sbuf_t + webr_status_t)
 * ========================================================================== */
static void build_health_json(webrd_server_t *srv, webr_sbuf_t *out) {
    size_t sc = 0;
    size_t pc = 0;
    webr_mutex_lock(&srv->mu);
    server_count_locked(srv, &sc, &pc);
    webr_mutex_unlock(&srv->mu);

    webr_sbuf_appendf(out,
                      "{\"ok\":true,\"version\":\"%s\",\"profile\":\"%s\","
                      "\"isolation\":\"%s\",\"sessions\":%zu,\"pages\":%zu}",
                      webr_version_string(), WEBRD_PROFILE_STR,
                      webrd_isolation_name(srv->cfg.isolation), sc, pc);
}

static webr_status_t op_page_navigate(webrd_server_t *srv, const char *pid, yyjson_val *params,
                                      webr_sbuf_t *out_json, const char **out_err_msg) {
    yyjson_val *url_val = params ? yyjson_obj_get(params, "url") : NULL;
    if (!url_val || !yyjson_is_str(url_val)) {
        *out_err_msg = "missing or invalid 'url'";
        return WEBR_ERR_INVALID_ARG;
    }
    const char *url = yyjson_get_str(url_val);
    webr_nav_opts_t nav_opts;
    bool return_snap = false;
    parse_nav_opts_json(params, &nav_opts, &return_snap);

    webr_status_t st = WEBR_ERR_NOT_FOUND;
    webr_buf_t    snap_buf = { NULL, 0 };

    webr_mutex_lock(&srv->mu);
    webr_session_t *sess = NULL;
    webr_page_t    *page = NULL;
    if (!server_find_page_locked(srv, pid, &sess, &page)) {
        webr_mutex_unlock(&srv->mu);
        *out_err_msg = "page not found";
        return WEBR_ERR_NOT_FOUND;
    }

    st = webr_page_navigate(page, url, &nav_opts);
    const webr_error_info_t *err = webr_session_last_error(sess);
    int32_t http_status = err ? err->http_status : 0;
    const char *err_msg = (err && err->message) ? err->message : webr_status_name(st);

    if (st == WEBR_OK && return_snap) {
        webr_snapshot_opts_t sopts;
        webr_snapshot_opts_init(&sopts);
        (void)webr_page_snapshot_json(page, &sopts, &snap_buf);
    }

    if (st == WEBR_OK) {
        webr_sbuf_append_str(out_json, "{\"ok\":true,\"url\":");
        json_append_quoted(out_json, url);
        webr_sbuf_appendf(out_json, ",\"status\":%d", (int)http_status);
        if (snap_buf.data && snap_buf.len > 0) {
            webr_sbuf_append_str(out_json, ",\"apir\":");
            webr_sbuf_append(out_json, snap_buf.data, snap_buf.len);
        } else {
            webr_sbuf_append_str(out_json, ",\"apir\":null");
        }
        webr_sbuf_append_char(out_json, '}');
    } else {
        *out_err_msg = err_msg;
        webr_sbuf_append_str(out_json, "{\"ok\":false,\"url\":");
        json_append_quoted(out_json, url);
        webr_sbuf_appendf(out_json, ",\"status\":%d,\"error\":", (int)http_status);
        json_append_quoted(out_json, webr_status_name(st));
        webr_sbuf_append_str(out_json, ",\"message\":");
        json_append_quoted(out_json, err_msg);
        webr_sbuf_append_char(out_json, '}');
    }

    webr_mutex_unlock(&srv->mu);
    webr_buf_free(&snap_buf);
    return st;
}

static webr_status_t op_page_snapshot(webrd_server_t *srv, const char *pid, yyjson_val *params,
                                      webr_sbuf_t *out_json, const char **out_err_msg) {
    webr_snapshot_opts_t sopts;
    parse_snapshot_opts_json(params, &sopts);

    webr_mutex_lock(&srv->mu);
    webr_session_t *sess = NULL;
    webr_page_t    *page = NULL;
    if (!server_find_page_locked(srv, pid, &sess, &page)) {
        webr_mutex_unlock(&srv->mu);
        *out_err_msg = "page not found";
        return WEBR_ERR_NOT_FOUND;
    }

    webr_buf_t buf = { NULL, 0 };
    webr_status_t st = webr_page_snapshot_json(page, &sopts, &buf);
    if (st == WEBR_OK && buf.data && buf.len > 0) {
        webr_sbuf_append(out_json, buf.data, buf.len);
    } else {
        const webr_error_info_t *err = webr_session_last_error(sess);
        *out_err_msg = (err && err->message) ? err->message : webr_status_name(st);
    }
    webr_mutex_unlock(&srv->mu);
    webr_buf_free(&buf);
    return st;
}

static webr_status_t op_page_act(webrd_server_t *srv, const char *pid, const char *act_json,
                                 size_t act_len, webr_sbuf_t *out_json, const char **out_err_msg) {
    if (!act_json || act_len == 0) {
        *out_err_msg = "empty action payload";
        return WEBR_ERR_INVALID_ARG;
    }
    webr_mutex_lock(&srv->mu);
    webr_session_t *sess = NULL;
    webr_page_t    *page = NULL;
    if (!server_find_page_locked(srv, pid, &sess, &page)) {
        webr_mutex_unlock(&srv->mu);
        *out_err_msg = "page not found";
        return WEBR_ERR_NOT_FOUND;
    }

    webr_buf_t buf = { NULL, 0 };
    webr_status_t st = webr_page_act_json(page, act_json, act_len, &buf);
    if (buf.data && buf.len > 0) {
        webr_sbuf_append(out_json, buf.data, buf.len);
    }
    if (st != WEBR_OK) {
        const webr_error_info_t *err = webr_session_last_error(sess);
        *out_err_msg = (err && err->message) ? err->message : webr_status_name(st);
    }
    webr_mutex_unlock(&srv->mu);
    webr_buf_free(&buf);
    return st;
}

static webr_status_t op_page_call_tool(webrd_server_t *srv, const char *pid, const char *tool_name,
                                       const char *args_json, size_t args_len,
                                       bool allow_consequential, webr_sbuf_t *out_json,
                                       const char **out_err_msg) {
    if (!tool_name || !*tool_name) {
        *out_err_msg = "missing tool name";
        return WEBR_ERR_INVALID_ARG;
    }
    webr_mutex_lock(&srv->mu);
    webr_session_t *sess = NULL;
    webr_page_t    *page = NULL;
    if (!server_find_page_locked(srv, pid, &sess, &page)) {
        webr_mutex_unlock(&srv->mu);
        *out_err_msg = "page not found";
        return WEBR_ERR_NOT_FOUND;
    }

    webr_buf_t buf = { NULL, 0 };
    webr_status_t st = webr_page_call_tool(page, tool_name, args_json ? args_json : "{}",
                                           args_json ? args_len : 2u, allow_consequential, &buf);
    if (buf.data && buf.len > 0) {
        webr_sbuf_append(out_json, buf.data, buf.len);
    }
    if (st != WEBR_OK) {
        const webr_error_info_t *err = webr_session_last_error(sess);
        *out_err_msg = (err && err->message) ? err->message : webr_status_name(st);
    }
    webr_mutex_unlock(&srv->mu);
    webr_buf_free(&buf);
    return st;
}

static webr_status_t op_page_eval(webrd_server_t *srv, const char *pid, const char *script,
                                  size_t script_len, webr_sbuf_t *out_json,
                                  const char **out_err_msg) {
    if (!script) {
        *out_err_msg = "missing script";
        return WEBR_ERR_INVALID_ARG;
    }
    webr_mutex_lock(&srv->mu);
    webr_session_t *sess = NULL;
    webr_page_t    *page = NULL;
    if (!server_find_page_locked(srv, pid, &sess, &page)) {
        webr_mutex_unlock(&srv->mu);
        *out_err_msg = "page not found";
        return WEBR_ERR_NOT_FOUND;
    }

    webr_buf_t buf = { NULL, 0 };
    webr_status_t st = webr_page_eval_js(page, script, script_len, &buf);
    if (st == WEBR_OK && buf.data && buf.len > 0) {
        webr_sbuf_append(out_json, buf.data, buf.len);
    } else if (st == WEBR_OK) {
        webr_sbuf_append_str(out_json, "null");
    } else {
        const webr_error_info_t *err = webr_session_last_error(sess);
        *out_err_msg = (err && err->message) ? err->message : webr_status_name(st);
    }
    webr_mutex_unlock(&srv->mu);
    webr_buf_free(&buf);
    return st;
}

static webr_status_t op_page_handoff(webrd_server_t *srv, const char *pid, bool include_secrets,
                                     webr_sbuf_t *out_json, const char **out_err_msg) {
    webr_mutex_lock(&srv->mu);
    webr_session_t *sess = NULL;
    webr_page_t    *page = NULL;
    if (!server_find_page_locked(srv, pid, &sess, &page)) {
        webr_mutex_unlock(&srv->mu);
        *out_err_msg = "page not found";
        return WEBR_ERR_NOT_FOUND;
    }

    webr_buf_t buf = { NULL, 0 };
    webr_status_t st = webr_page_export_handoff(page, include_secrets, &buf);
    if (st == WEBR_OK && buf.data && buf.len > 0) {
        webr_sbuf_append(out_json, buf.data, buf.len);
    } else {
        const webr_error_info_t *err = webr_session_last_error(sess);
        *out_err_msg = (err && err->message) ? err->message : webr_status_name(st);
    }
    webr_mutex_unlock(&srv->mu);
    webr_buf_free(&buf);
    return st;
}

/* ==========================================================================
 * RFC 6455 WebSocket Frame I/O & JSON-RPC 2.0 Dispatcher
 * ========================================================================== */
static bool ws_send_frame(webr_fd_t fd, uint8_t opcode, const uint8_t *payload, size_t len) {
    uint8_t hdr[10];
    size_t  hlen = 0;

    hdr[0] = (uint8_t)(0x80u | (opcode & 0x0Fu));
    if (len < 126u) {
        hdr[1] = (uint8_t)len;
        hlen   = 2u;
    } else if (len <= 0xFFFFu) {
        hdr[1] = 126u;
        hdr[2] = (uint8_t)((len >> 8) & 0xFFu);
        hdr[3] = (uint8_t)(len & 0xFFu);
        hlen   = 4u;
    } else {
        hdr[1] = 127u;
        for (int i = 0; i < 8; i++) {
            hdr[2 + i] = (uint8_t)(((uint64_t)len >> (56 - i * 8)) & 0xFFu);
        }
        hlen = 10u;
    }
    if (!fd_write_all(fd, hdr, hlen)) {
        return false;
    }
    if (len > 0 && payload) {
        return fd_write_all(fd, payload, len);
    }
    return true;
}

static bool ws_read_message(webr_fd_t fd, uint8_t *out_opcode, uint8_t **out_data, size_t *out_len) {
    uint8_t *msg_buf  = NULL;
    size_t   msg_len  = 0;
    uint8_t  msg_op   = 0;

    for (;;) {
        uint8_t hdr[2];
        if (!fd_read_exact(fd, hdr, 2u, WEBRD_IO_TIMEOUT_MS)) {
            free(msg_buf);
            return false;
        }
        bool    fin    = (hdr[0] & 0x80u) != 0;
        uint8_t opcode = (uint8_t)(hdr[0] & 0x0Fu);
        bool    masked = (hdr[1] & 0x80u) != 0;
        uint64_t plen  = (uint64_t)(hdr[1] & 0x7Fu);

        if (plen == 126u) {
            uint8_t ext[2];
            if (!fd_read_exact(fd, ext, 2u, WEBRD_IO_TIMEOUT_MS)) {
                free(msg_buf);
                return false;
            }
            plen = ((uint64_t)ext[0] << 8) | (uint64_t)ext[1];
        } else if (plen == 127u) {
            uint8_t ext[8];
            if (!fd_read_exact(fd, ext, 8u, WEBRD_IO_TIMEOUT_MS)) {
                free(msg_buf);
                return false;
            }
            plen = 0;
            for (int i = 0; i < 8; i++) {
                plen = (plen << 8) | (uint64_t)ext[i];
            }
        }

        if (plen > WEBRD_MAX_WS_BYTES || msg_len + (size_t)plen > WEBRD_MAX_WS_BYTES) {
            free(msg_buf);
            return false;
        }

        uint8_t mask[4] = { 0, 0, 0, 0 };
        if (masked && !fd_read_exact(fd, mask, 4u, WEBRD_IO_TIMEOUT_MS)) {
            free(msg_buf);
            return false;
        }

        uint8_t *frame = NULL;
        if (plen > 0) {
            frame = (uint8_t *)malloc((size_t)plen);
            if (!frame || !fd_read_exact(fd, frame, (size_t)plen, WEBRD_IO_TIMEOUT_MS)) {
                free(frame);
                free(msg_buf);
                return false;
            }
            if (masked) {
                for (size_t i = 0; i < (size_t)plen; i++) {
                    frame[i] ^= mask[i & 3u];
                }
            }
        }

        /* Control frames may arrive between fragmented data frames. */
        if (opcode == 0x9u) {
            /* Ping -> Pong */
            (void)ws_send_frame(fd, 0xAu, frame, (size_t)plen);
            free(frame);
            continue;
        }
        if (opcode == 0xAu) {
            /* Pong: ignore */
            free(frame);
            continue;
        }
        if (opcode == 0x8u) {
            /* Close */
            (void)ws_send_frame(fd, 0x8u, NULL, 0);
            free(frame);
            free(msg_buf);
            *out_opcode = 0x8u;
            *out_data   = NULL;
            *out_len    = 0;
            return true;
        }

        if (opcode != 0x0u) {
            msg_op = opcode;
        }
        if (plen > 0) {
            uint8_t *grown = (uint8_t *)realloc(msg_buf, msg_len + (size_t)plen + 1u);
            if (!grown) {
                free(frame);
                free(msg_buf);
                return false;
            }
            msg_buf = grown;
            memcpy(msg_buf + msg_len, frame, (size_t)plen);
            msg_len += (size_t)plen;
            msg_buf[msg_len] = '\0';
        }
        free(frame);

        if (fin) {
            *out_opcode = msg_op;
            *out_data   = msg_buf;
            *out_len    = msg_len;
            return true;
        }
    }
}

static void rpc_append_id(webr_sbuf_t *sb, yyjson_val *id_val) {
    if (!id_val || yyjson_is_null(id_val)) {
        webr_sbuf_append_str(sb, "null");
    } else if (yyjson_is_sint(id_val)) {
        webr_sbuf_appendf(sb, "%lld", (long long)yyjson_get_sint(id_val));
    } else if (yyjson_is_uint(id_val)) {
        webr_sbuf_appendf(sb, "%llu", (unsigned long long)yyjson_get_uint(id_val));
    } else if (yyjson_is_str(id_val)) {
        json_append_quoted(sb, yyjson_get_str(id_val));
    } else {
        webr_sbuf_append_str(sb, "null");
    }
}

static void rpc_send_result(webr_fd_t fd, yyjson_val *id_val, const char *result_json, size_t len) {
    webr_sbuf_t sb;
    webr_sbuf_init(&sb, NULL);
    webr_sbuf_append_str(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    rpc_append_id(&sb, id_val);
    webr_sbuf_append_str(&sb, ",\"result\":");
    if (result_json && len > 0) {
        webr_sbuf_append(&sb, result_json, len);
    } else {
        webr_sbuf_append_str(&sb, "null");
    }
    webr_sbuf_append_char(&sb, '}');
    (void)ws_send_frame(fd, 0x1u, (const uint8_t *)sb.data, sb.len);
    webr_sbuf_free(&sb);
}

static void rpc_send_error(webr_fd_t fd, yyjson_val *id_val, int code, const char *msg,
                           const char *data_json, size_t data_len) {
    webr_sbuf_t sb;
    webr_sbuf_init(&sb, NULL);
    webr_sbuf_append_str(&sb, "{\"jsonrpc\":\"2.0\",\"id\":");
    rpc_append_id(&sb, id_val);
    webr_sbuf_appendf(&sb, ",\"error\":{\"code\":%d,\"message\":", code);
    json_append_quoted(&sb, msg ? msg : "error");
    if (data_json && data_len > 0) {
        webr_sbuf_append_str(&sb, ",\"data\":");
        webr_sbuf_append(&sb, data_json, data_len);
    }
    webr_sbuf_append_str(&sb, "}}");
    (void)ws_send_frame(fd, 0x1u, (const uint8_t *)sb.data, sb.len);
    webr_sbuf_free(&sb);
}

static void handle_ws_rpc_message(webrd_server_t *srv, webr_fd_t fd, const char *msg, size_t len) {
    yyjson_doc *doc = yyjson_read(msg, len, 0);
    if (!doc) {
        rpc_send_error(fd, NULL, -32700, "Parse error", NULL, 0);
        return;
    }
    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        rpc_send_error(fd, NULL, -32600, "Invalid Request", NULL, 0);
        return;
    }

    yyjson_val *id_val     = yyjson_obj_get(root, "id");
    yyjson_val *method_val = yyjson_obj_get(root, "method");
    yyjson_val *params     = yyjson_obj_get(root, "params");

    if (!method_val || !yyjson_is_str(method_val)) {
        rpc_send_error(fd, id_val, -32600, "Missing method", NULL, 0);
        yyjson_doc_free(doc);
        return;
    }

    const char *method = yyjson_get_str(method_val);
    webr_sbuf_t out;
    webr_sbuf_init(&out, NULL);
    const char   *err_msg = NULL;
    webr_status_t st      = WEBR_OK;

    if (strcmp(method, "session.create") == 0) {
        char sid[WEBRD_ID_MAX];
        st = server_create_session(srv, sid);
        if (st == WEBR_OK) {
            webr_sbuf_appendf(&out, "{\"session_id\":\"%s\"}", sid);
            rpc_send_result(fd, id_val, out.data, out.len);
        } else {
            rpc_send_error(fd, id_val, webr_status_to_rpc_code(st), webr_status_name(st), NULL, 0);
        }
    } else if (strcmp(method, "session.destroy") == 0) {
        yyjson_val *sv = params ? yyjson_obj_get(params, "session_id") : NULL;
        if (!sv || !yyjson_is_str(sv)) {
            rpc_send_error(fd, id_val, -32602, "missing session_id", NULL, 0);
        } else {
            st = server_destroy_session(srv, yyjson_get_str(sv));
            if (st == WEBR_OK) {
                rpc_send_result(fd, id_val, "{\"ok\":true}", 11u);
            } else {
                rpc_send_error(fd, id_val, webr_status_to_rpc_code(st), webr_status_name(st), NULL, 0);
            }
        }
    } else if (strcmp(method, "session.exportState") == 0) {
        yyjson_val *sv = params ? yyjson_obj_get(params, "session_id") : NULL;
        if (!sv || !yyjson_is_str(sv)) {
            rpc_send_error(fd, id_val, -32602, "missing session_id", NULL, 0);
        } else {
            bool inc = false;
            yyjson_val *iv = yyjson_obj_get(params, "include_secrets");
            if (iv && yyjson_is_bool(iv)) {
                inc = yyjson_get_bool(iv);
            }
            webr_mutex_lock(&srv->mu);
            webr_session_t *sess = server_find_session_locked(srv, yyjson_get_str(sv));
            if (!sess) {
                webr_mutex_unlock(&srv->mu);
                rpc_send_error(fd, id_val, -32002, "session not found", NULL, 0);
            } else {
                webr_buf_t sbuf = { NULL, 0 };
                st = webr_session_export_state(sess, inc, &sbuf);
                webr_mutex_unlock(&srv->mu);
                if (st == WEBR_OK && sbuf.data) {
                    rpc_send_result(fd, id_val, sbuf.data, sbuf.len);
                } else {
                    rpc_send_error(fd, id_val, webr_status_to_rpc_code(st), webr_status_name(st), NULL, 0);
                }
                webr_buf_free(&sbuf);
            }
        }
    } else if (strcmp(method, "session.importState") == 0) {
        yyjson_val *sv  = params ? yyjson_obj_get(params, "session_id") : NULL;
        yyjson_val *stv = params ? yyjson_obj_get(params, "state") : NULL;
        if (!sv || !yyjson_is_str(sv) || !stv) {
            rpc_send_error(fd, id_val, -32602, "missing session_id or state", NULL, 0);
        } else {
            char *state_str = NULL;
            size_t state_len = 0;
            bool   must_free = false;
            if (yyjson_is_str(stv)) {
                state_str = (char *)(uintptr_t)yyjson_get_str(stv);
                state_len = yyjson_get_len(stv);
            } else {
                state_str = yyjson_val_write(stv, 0, &state_len);
                must_free = true;
            }
            webr_mutex_lock(&srv->mu);
            webr_session_t *sess = server_find_session_locked(srv, yyjson_get_str(sv));
            if (!sess) {
                webr_mutex_unlock(&srv->mu);
                rpc_send_error(fd, id_val, -32002, "session not found", NULL, 0);
            } else {
                st = webr_session_import_state(sess, state_str, state_len);
                webr_mutex_unlock(&srv->mu);
                if (st == WEBR_OK) {
                    rpc_send_result(fd, id_val, "{\"ok\":true}", 11u);
                } else {
                    rpc_send_error(fd, id_val, webr_status_to_rpc_code(st), webr_status_name(st), NULL, 0);
                }
            }
            if (must_free) {
                free(state_str);
            }
        }
    } else if (strcmp(method, "page.create") == 0) {
        yyjson_val *sv = params ? yyjson_obj_get(params, "session_id") : NULL;
        if (!sv || !yyjson_is_str(sv)) {
            rpc_send_error(fd, id_val, -32602, "missing session_id", NULL, 0);
        } else {
            char pid[WEBRD_ID_MAX];
            st = server_create_page(srv, yyjson_get_str(sv), pid);
            if (st == WEBR_OK) {
                webr_sbuf_appendf(&out, "{\"page_id\":\"%s\"}", pid);
                rpc_send_result(fd, id_val, out.data, out.len);
            } else {
                rpc_send_error(fd, id_val, webr_status_to_rpc_code(st), webr_status_name(st), NULL, 0);
            }
        }
    } else if (strcmp(method, "page.destroy") == 0) {
        yyjson_val *pv = params ? yyjson_obj_get(params, "page_id") : NULL;
        if (!pv || !yyjson_is_str(pv)) {
            rpc_send_error(fd, id_val, -32602, "missing page_id", NULL, 0);
        } else {
            st = server_destroy_page(srv, yyjson_get_str(pv));
            if (st == WEBR_OK) {
                rpc_send_result(fd, id_val, "{\"ok\":true}", 11u);
            } else {
                rpc_send_error(fd, id_val, webr_status_to_rpc_code(st), webr_status_name(st), NULL, 0);
            }
        }
    } else if (strcmp(method, "page.navigate") == 0) {
        yyjson_val *pv = params ? yyjson_obj_get(params, "page_id") : NULL;
        if (!pv || !yyjson_is_str(pv)) {
            rpc_send_error(fd, id_val, -32602, "missing page_id", NULL, 0);
        } else {
            st = op_page_navigate(srv, yyjson_get_str(pv), params, &out, &err_msg);
            if (st == WEBR_OK) {
                rpc_send_result(fd, id_val, out.data, out.len);
            } else {
                rpc_send_error(fd, id_val, webr_status_to_rpc_code(st),
                               err_msg ? err_msg : webr_status_name(st), out.data, out.len);
            }
        }
    } else if (strcmp(method, "page.snapshot") == 0) {
        yyjson_val *pv = params ? yyjson_obj_get(params, "page_id") : NULL;
        if (!pv || !yyjson_is_str(pv)) {
            rpc_send_error(fd, id_val, -32602, "missing page_id", NULL, 0);
        } else {
            st = op_page_snapshot(srv, yyjson_get_str(pv), params, &out, &err_msg);
            if (st == WEBR_OK) {
                rpc_send_result(fd, id_val, out.data, out.len);
            } else {
                rpc_send_error(fd, id_val, webr_status_to_rpc_code(st),
                               err_msg ? err_msg : webr_status_name(st), NULL, 0);
            }
        }
    } else if (strcmp(method, "page.act") == 0) {
        yyjson_val *pv = params ? yyjson_obj_get(params, "page_id") : NULL;
        if (!pv || !yyjson_is_str(pv)) {
            rpc_send_error(fd, id_val, -32602, "missing page_id", NULL, 0);
        } else {
            size_t plen = 0;
            char  *pstr = yyjson_val_write(params, 0, &plen);
            st = op_page_act(srv, yyjson_get_str(pv), pstr, plen, &out, &err_msg);
            free(pstr);
            if (st == WEBR_OK) {
                rpc_send_result(fd, id_val, out.data, out.len);
            } else {
                rpc_send_error(fd, id_val, webr_status_to_rpc_code(st),
                               err_msg ? err_msg : webr_status_name(st), out.data, out.len);
            }
        }
    } else if (strcmp(method, "page.callTool") == 0) {
        yyjson_val *pv = params ? yyjson_obj_get(params, "page_id") : NULL;
        yyjson_val *nv = params ? yyjson_obj_get(params, "name") : NULL;
        if (!pv || !yyjson_is_str(pv) || !nv || !yyjson_is_str(nv)) {
            rpc_send_error(fd, id_val, -32602, "missing page_id or name", NULL, 0);
        } else {
            bool allow_c = false;
            yyjson_val *cv = yyjson_obj_get(params, "allow_consequential");
            if (cv && yyjson_is_bool(cv)) {
                allow_c = yyjson_get_bool(cv);
            }
            yyjson_val *av   = yyjson_obj_get(params, "arguments");
            size_t      alen = 0;
            char       *astr = av ? yyjson_val_write(av, 0, &alen) : NULL;
            st = op_page_call_tool(srv, yyjson_get_str(pv), yyjson_get_str(nv),
                                   astr ? astr : "{}", astr ? alen : 2u, allow_c,
                                   &out, &err_msg);
            free(astr);
            if (st == WEBR_OK) {
                rpc_send_result(fd, id_val, out.data, out.len);
            } else {
                rpc_send_error(fd, id_val, webr_status_to_rpc_code(st),
                               err_msg ? err_msg : webr_status_name(st), out.data, out.len);
            }
        }
    } else if (strcmp(method, "page.eval") == 0) {
        yyjson_val *pv  = params ? yyjson_obj_get(params, "page_id") : NULL;
        yyjson_val *scv = params ? yyjson_obj_get(params, "script") : NULL;
        if (!scv && params) {
            scv = yyjson_obj_get(params, "expression");
        }
        if (!pv || !yyjson_is_str(pv) || !scv || !yyjson_is_str(scv)) {
            rpc_send_error(fd, id_val, -32602, "missing page_id or script", NULL, 0);
        } else {
            st = op_page_eval(srv, yyjson_get_str(pv), yyjson_get_str(scv),
                              yyjson_get_len(scv), &out, &err_msg);
            if (st == WEBR_OK) {
                rpc_send_result(fd, id_val, out.data, out.len);
            } else {
                rpc_send_error(fd, id_val, webr_status_to_rpc_code(st),
                               err_msg ? err_msg : webr_status_name(st), NULL, 0);
            }
        }
    } else if (strcmp(method, "page.cancel") == 0) {
        yyjson_val *pv = params ? yyjson_obj_get(params, "page_id") : NULL;
        if (!pv || !yyjson_is_str(pv)) {
            rpc_send_error(fd, id_val, -32602, "missing page_id", NULL, 0);
        } else {
            webr_mutex_lock(&srv->mu);
            webr_session_t *sess = NULL;
            if (server_find_page_locked(srv, yyjson_get_str(pv), &sess, NULL) && sess) {
                webr_session_cancel(sess);
                webr_mutex_unlock(&srv->mu);
                rpc_send_result(fd, id_val, "{\"ok\":true}", 11u);
            } else {
                webr_mutex_unlock(&srv->mu);
                rpc_send_error(fd, id_val, -32002, "page not found", NULL, 0);
            }
        }
    } else {
        rpc_send_error(fd, id_val, -32601, "Method not found", NULL, 0);
    }

    webr_sbuf_free(&out);
    yyjson_doc_free(doc);
}

static void serve_ws_loop(webrd_server_t *srv, webr_fd_t fd) {
    while (!g_stop_requested) {
        uint8_t  opcode = 0;
        uint8_t *data   = NULL;
        size_t   len    = 0;
        if (!ws_read_message(fd, &opcode, &data, &len)) {
            break;
        }
        if (opcode == 0x8u) {
            free(data);
            break;
        }
        if (opcode == 0x1u && data && len > 0) {
            handle_ws_rpc_message(srv, fd, (const char *)data, len);
        }
        free(data);
    }
}

/* ==========================================================================
 * HTTP/1.1 Request Parser & REST Dispatcher
 * ========================================================================== */
typedef struct webrd_http_req {
    char   method[16];
    char   path[512];
    char   query[512];
    char   host[160];
    char   auth[256];
    char   origin[256];
    char   upgrade[64];
    char   connection[128];
    char   ws_key[128];
    size_t content_length;
    char  *body;
    size_t body_len;
} webrd_http_req_t;

static bool read_http_request(webr_fd_t fd, webrd_http_req_t *req) {
    memset(req, 0, sizeof(*req));
    size_t cap = 4096u;
    size_t len = 0;
    char  *buf = (char *)malloc(cap);
    if (!buf) {
        return false;
    }

    const char *hdr_end = NULL;
    while (!hdr_end) {
        if (len + 1u >= cap) {
            if (cap >= WEBRD_MAX_HDR_BYTES) {
                free(buf);
                return false;
            }
            size_t new_cap = cap * 2u;
            if (new_cap > WEBRD_MAX_HDR_BYTES) {
                new_cap = WEBRD_MAX_HDR_BYTES;
            }
            char *grown = (char *)realloc(buf, new_cap);
            if (!grown) {
                free(buf);
                return false;
            }
            buf = grown;
            cap = new_cap;
        }
        webr_pollfd_t pfd;
#if defined(_WIN32)
        pfd.fd = (SOCKET)fd;
#else
        pfd.fd = (int)fd;
#endif
        pfd.events  = POLLIN;
        pfd.revents = 0;
        int pr      = webr_sock_poll(&pfd, 1, WEBRD_IO_TIMEOUT_MS);
        if (pr <= 0) {
            if (pr < 0 && webr_sock_err_intr(webr_sock_last_errno()) && !g_stop_requested) {
                continue;
            }
            free(buf);
            return false;
        }
        intptr_t n = webr_sock_recv(fd, buf + len, cap - len - 1u);
        if (n < 0) {
            if (webr_sock_err_intr(webr_sock_last_errno()) && !g_stop_requested) {
                continue;
            }
            free(buf);
            return false;
        }
        if (n == 0) {
            free(buf);
            return false;
        }
        len += (size_t)n;
        buf[len] = '\0';
        hdr_end = strstr(buf, "\r\n\r\n");
    }

    size_t hdr_bytes = (size_t)(hdr_end - buf) + 4u;
    char  *line_end  = strstr(buf, "\r\n");
    if (!line_end) {
        free(buf);
        return false;
    }
    *line_end = '\0';

    /* Parse request line: METHOD TARGET HTTP/1.x */
    char target[1024];
    if (sscanf(buf, "%15s %1023s", req->method, target) != 2) {
        free(buf);
        return false;
    }
    char *q = strchr(target, '?');
    if (q) {
        *q = '\0';
        size_t qlen = strlen(q + 1);
        if (qlen >= sizeof(req->query)) {
            qlen = sizeof(req->query) - 1u;
        }
        memcpy(req->query, q + 1, qlen);
        req->query[qlen] = '\0';
    }
    size_t tlen = strlen(target);
    if (tlen >= sizeof(req->path)) {
        tlen = sizeof(req->path) - 1u;
    }
    memcpy(req->path, target, tlen);
    req->path[tlen] = '\0';

    /* Parse headers */
    char *cur = line_end + 2;
    while (cur < hdr_end) {
        char *next = strstr(cur, "\r\n");
        if (!next) {
            break;
        }
        *next = '\0';
        char *colon = strchr(cur, ':');
        if (colon) {
            *colon = '\0';
            char *k = trim_inplace(cur);
            char *v = trim_inplace(colon + 1);
            if (str_eq_ci(k, "Host")) {
                snprintf(req->host, sizeof(req->host), "%s", v);
            } else if (str_eq_ci(k, "Authorization")) {
                snprintf(req->auth, sizeof(req->auth), "%s", v);
            } else if (str_eq_ci(k, "Origin")) {
                snprintf(req->origin, sizeof(req->origin), "%s", v);
            } else if (str_eq_ci(k, "Upgrade")) {
                snprintf(req->upgrade, sizeof(req->upgrade), "%s", v);
            } else if (str_eq_ci(k, "Connection")) {
                snprintf(req->connection, sizeof(req->connection), "%s", v);
            } else if (str_eq_ci(k, "Sec-WebSocket-Key")) {
                snprintf(req->ws_key, sizeof(req->ws_key), "%s", v);
            } else if (str_eq_ci(k, "Content-Length")) {
                unsigned long long cl = strtoull(v, NULL, 10);
                if (cl > WEBRD_MAX_BODY_BYTES) {
                    free(buf);
                    return false;
                }
                req->content_length = (size_t)cl;
            }
        }
        cur = next + 2;
    }

    size_t extra = len - hdr_bytes;
    if (req->content_length > 0) {
        req->body = (char *)malloc(req->content_length + 1u);
        if (!req->body) {
            free(buf);
            return false;
        }
        size_t copy_n = extra < req->content_length ? extra : req->content_length;
        if (copy_n > 0) {
            memcpy(req->body, buf + hdr_bytes, copy_n);
        }
        if (copy_n < req->content_length) {
            if (!fd_read_exact(fd, (uint8_t *)req->body + copy_n,
                               req->content_length - copy_n, WEBRD_IO_TIMEOUT_MS)) {
                free(req->body);
                req->body = NULL;
                free(buf);
                return false;
            }
        }
        req->body[req->content_length] = '\0';
        req->body_len = req->content_length;
    }

    free(buf);
    return true;
}

static bool check_bearer_auth(const webrd_server_t *srv, const webrd_http_req_t *req) {
    if (!srv->token_required) {
        return true;
    }
    if (strncasecmp(req->auth, "Bearer ", 7) != 0) {
        return false;
    }
    return ct_streq(req->auth + 7, srv->token);
}

static bool match_prefix_id(const char *path, const char *prefix,
                            char out_id[WEBRD_ID_MAX], const char **out_rest) {
    size_t plen = strlen(prefix);
    if (strncmp(path, prefix, plen) != 0) {
        return false;
    }
    const char *p     = path + plen;
    const char *slash = strchr(p, '/');
    size_t      idlen = slash ? (size_t)(slash - p) : strlen(p);
    if (idlen == 0 || idlen >= WEBRD_ID_MAX) {
        return false;
    }
    memcpy(out_id, p, idlen);
    out_id[idlen] = '\0';
    *out_rest = slash ? slash : "";
    return true;
}

static void handle_client(webrd_server_t *srv, webr_fd_t fd) {
    webrd_http_req_t req;
    if (!read_http_request(fd, &req)) {
        webr_sock_close(fd);
        return;
    }

    if (!is_allowed_host_header(req.host, srv->is_tcp, srv->cfg.unsafe_bind_all)) {
        send_http_error(fd, 403, "FORBIDDEN_HOST", "Host header rejected");
        free(req.body);
        webr_sock_close(fd);
        return;
    }

    /* Health endpoint (exempt from Bearer token on TCP for readiness probes) */
    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/v1/health") == 0) {
        webr_sbuf_t out;
        webr_sbuf_init(&out, NULL);
        build_health_json(srv, &out);
        send_http_json(fd, 200, out.data, out.len);
        webr_sbuf_free(&out);
        free(req.body);
        webr_sock_close(fd);
        return;
    }

    if (!check_bearer_auth(srv, &req)) {
        send_http_error(fd, 401, "UNAUTHORIZED", "Missing or invalid Bearer token");
        free(req.body);
        webr_sock_close(fd);
        return;
    }

    /* WebSocket upgrade: GET /v1/ws */
    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/v1/ws") == 0) {
        if (!str_eq_ci(req.upgrade, "websocket") ||
            !str_contains_token_ci(req.connection, "upgrade") ||
            req.ws_key[0] == '\0') {
            send_http_error(fd, 400, "BAD_WEBSOCKET_REQUEST", "Invalid WebSocket upgrade headers");
            free(req.body);
            webr_sock_close(fd);
            return;
        }
        if (!is_allowed_ws_origin(req.origin)) {
            send_http_error(fd, 403, "FORBIDDEN_ORIGIN", "External WebSocket Origin rejected");
            free(req.body);
            webr_sock_close(fd);
            return;
        }
        char accept[64];
        if (!compute_ws_accept(req.ws_key, accept)) {
            send_http_error(fd, 500, "INTERNAL", "Failed to compute WebSocket accept key");
            free(req.body);
            webr_sock_close(fd);
            return;
        }
        char resp[256];
        int  rlen = snprintf(resp, sizeof(resp),
                             "HTTP/1.1 101 Switching Protocols\r\n"
                             "Upgrade: websocket\r\n"
                             "Connection: Upgrade\r\n"
                             "Sec-WebSocket-Accept: %s\r\n"
                             "\r\n",
                             accept);
        if (rlen > 0 && fd_write_all(fd, (const uint8_t *)resp, (size_t)rlen)) {
            free(req.body);
            req.body = NULL;
            serve_ws_loop(srv, fd);
        } else {
            free(req.body);
        }
        webr_sock_close(fd);
        return;
    }

    webr_sbuf_t out;
    webr_sbuf_init(&out, NULL);
    const char *err_msg = NULL;
    char        id[WEBRD_ID_MAX];
    const char *rest = NULL;

    /* POST /v1/sessions */
    if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/v1/sessions") == 0) {
        char sid[WEBRD_ID_MAX];
        webr_status_t st = server_create_session(srv, sid);
        if (st == WEBR_OK) {
            webr_sbuf_appendf(&out, "{\"session_id\":\"%s\"}", sid);
            send_http_json(fd, 200, out.data, out.len);
        } else {
            send_http_error(fd, webr_status_to_http_code(st), webr_status_name(st), "session create failed");
        }
    }
    /* /v1/sessions/{sid}... */
    else if (match_prefix_id(req.path, "/v1/sessions/", id, &rest)) {
        if (strcmp(req.method, "DELETE") == 0 && rest[0] == '\0') {
            webr_status_t st = server_destroy_session(srv, id);
            if (st == WEBR_OK) {
                send_http_json(fd, 200, "{\"ok\":true}", 11u);
            } else {
                send_http_error(fd, webr_status_to_http_code(st), webr_status_name(st), "session not found");
            }
        } else if (strcmp(req.method, "GET") == 0 && strcmp(rest, "/state") == 0) {
            bool inc = query_param_bool(req.query, "include_secrets", false);
            webr_mutex_lock(&srv->mu);
            webr_session_t *sess = server_find_session_locked(srv, id);
            if (!sess) {
                webr_mutex_unlock(&srv->mu);
                send_http_error(fd, 404, "NOT_FOUND", "session not found");
            } else {
                webr_buf_t sbuf = { NULL, 0 };
                webr_status_t st = webr_session_export_state(sess, inc, &sbuf);
                webr_mutex_unlock(&srv->mu);
                if (st == WEBR_OK && sbuf.data) {
                    send_http_json(fd, 200, sbuf.data, sbuf.len);
                } else {
                    send_http_error(fd, webr_status_to_http_code(st), webr_status_name(st), "export state failed");
                }
                webr_buf_free(&sbuf);
            }
        } else if (strcmp(req.method, "POST") == 0 && strcmp(rest, "/state") == 0) {
            webr_mutex_lock(&srv->mu);
            webr_session_t *sess = server_find_session_locked(srv, id);
            if (!sess) {
                webr_mutex_unlock(&srv->mu);
                send_http_error(fd, 404, "NOT_FOUND", "session not found");
            } else {
                webr_status_t st = webr_session_import_state(sess, req.body ? req.body : "{}",
                                                             req.body ? req.body_len : 2u);
                webr_mutex_unlock(&srv->mu);
                if (st == WEBR_OK) {
                    send_http_json(fd, 200, "{\"ok\":true}", 11u);
                } else {
                    send_http_error(fd, webr_status_to_http_code(st), webr_status_name(st), "import state failed");
                }
            }
        } else if (strcmp(req.method, "POST") == 0 && strcmp(rest, "/pages") == 0) {
            char pid[WEBRD_ID_MAX];
            webr_status_t st = server_create_page(srv, id, pid);
            if (st == WEBR_OK) {
                webr_sbuf_appendf(&out, "{\"page_id\":\"%s\"}", pid);
                send_http_json(fd, 200, out.data, out.len);
            } else {
                send_http_error(fd, webr_status_to_http_code(st), webr_status_name(st), "page create failed");
            }
        } else {
            send_http_error(fd, 404, "NOT_FOUND", "unknown session route");
        }
    }
    /* /v1/pages/{pid}... */
    else if (match_prefix_id(req.path, "/v1/pages/", id, &rest)) {
        if (strcmp(req.method, "DELETE") == 0 && rest[0] == '\0') {
            webr_status_t st = server_destroy_page(srv, id);
            if (st == WEBR_OK) {
                send_http_json(fd, 200, "{\"ok\":true}", 11u);
            } else {
                send_http_error(fd, webr_status_to_http_code(st), webr_status_name(st), "page not found");
            }
        } else if (strcmp(req.method, "POST") == 0 && strcmp(rest, "/navigate") == 0) {
            yyjson_doc *doc = (req.body && req.body_len > 0) ? yyjson_read(req.body, req.body_len, 0) : NULL;
            yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
            webr_status_t st = op_page_navigate(srv, id, root, &out, &err_msg);
            if (out.len > 0) {
                send_http_json(fd, webr_status_to_http_code(st), out.data, out.len);
            } else {
                send_http_error(fd, webr_status_to_http_code(st), webr_status_name(st), err_msg);
            }
            yyjson_doc_free(doc);
        } else if (strcmp(req.method, "POST") == 0 && strcmp(rest, "/snapshot") == 0) {
            yyjson_doc *doc = (req.body && req.body_len > 0) ? yyjson_read(req.body, req.body_len, 0) : NULL;
            yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
            webr_status_t st = op_page_snapshot(srv, id, root, &out, &err_msg);
            if (st == WEBR_OK) {
                send_http_json(fd, 200, out.data, out.len);
            } else {
                send_http_error(fd, webr_status_to_http_code(st), webr_status_name(st), err_msg);
            }
            yyjson_doc_free(doc);
        } else if (strcmp(req.method, "POST") == 0 && strcmp(rest, "/act") == 0) {
            webr_status_t st = op_page_act(srv, id, req.body, req.body_len, &out, &err_msg);
            if (out.len > 0) {
                send_http_json(fd, webr_status_to_http_code(st), out.data, out.len);
            } else {
                send_http_error(fd, webr_status_to_http_code(st), webr_status_name(st), err_msg);
            }
        } else if (strcmp(req.method, "POST") == 0 && strncmp(rest, "/tools/", 7) == 0) {
            const char *tool_name = rest + 7;
            bool allow_c = query_param_bool(req.query, "allow_consequential", false);
            const char *args_ptr = req.body ? req.body : "{}";
            size_t args_len = req.body ? req.body_len : 2u;
            char *extracted = NULL;

            yyjson_doc *doc = (req.body && req.body_len > 0) ? yyjson_read(req.body, req.body_len, 0) : NULL;
            yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
            if (root && yyjson_is_obj(root)) {
                yyjson_val *cv = yyjson_obj_get(root, "allow_consequential");
                if (cv && yyjson_is_bool(cv)) {
                    allow_c = yyjson_get_bool(cv);
                }
                yyjson_val *av = yyjson_obj_get(root, "arguments");
                if (av) {
                    extracted = yyjson_val_write(av, 0, &args_len);
                    args_ptr  = extracted ? extracted : "{}";
                }
            }
            webr_status_t st = op_page_call_tool(srv, id, tool_name, args_ptr, args_len,
                                                 allow_c, &out, &err_msg);
            free(extracted);
            yyjson_doc_free(doc);
            if (out.len > 0) {
                send_http_json(fd, webr_status_to_http_code(st), out.data, out.len);
            } else {
                send_http_error(fd, webr_status_to_http_code(st), webr_status_name(st), err_msg);
            }
        } else if (strcmp(req.method, "POST") == 0 && strcmp(rest, "/eval") == 0) {
            yyjson_doc *doc = (req.body && req.body_len > 0) ? yyjson_read(req.body, req.body_len, 0) : NULL;
            yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
            const char *script = NULL;
            size_t script_len = 0;
            if (root && yyjson_is_obj(root)) {
                yyjson_val *sv = yyjson_obj_get(root, "script");
                if (!sv) {
                    sv = yyjson_obj_get(root, "expression");
                }
                if (sv && yyjson_is_str(sv)) {
                    script     = yyjson_get_str(sv);
                    script_len = yyjson_get_len(sv);
                }
            } else if (req.body && req.body_len > 0) {
                script     = req.body;
                script_len = req.body_len;
            }
            webr_status_t st = op_page_eval(srv, id, script, script_len, &out, &err_msg);
            if (st == WEBR_OK) {
                send_http_json(fd, 200, out.data, out.len);
            } else {
                send_http_error(fd, webr_status_to_http_code(st), webr_status_name(st), err_msg);
            }
            yyjson_doc_free(doc);
        } else if (strcmp(req.method, "GET") == 0 && strcmp(rest, "/handoff") == 0) {
            bool inc = query_param_bool(req.query, "include_secrets", false);
            webr_status_t st = op_page_handoff(srv, id, inc, &out, &err_msg);
            if (st == WEBR_OK) {
                send_http_json(fd, 200, out.data, out.len);
            } else {
                send_http_error(fd, webr_status_to_http_code(st), webr_status_name(st), err_msg);
            }
        } else {
            send_http_error(fd, 404, "NOT_FOUND", "unknown page route");
        }
    } else {
        send_http_error(fd, 404, "NOT_FOUND", "unknown endpoint");
    }

    webr_sbuf_free(&out);
    free(req.body);
    webr_sock_close(fd);
}

/* ==========================================================================
 * Thread Worker Pool (Clean Join on Shutdown)
 * ========================================================================== */
static void *client_thread_main(void *arg) {
    webrd_thread_node_t *node = (webrd_thread_node_t *)arg;
    handle_client(node->srv, node->client_fd);
    webr_mutex_lock(&node->srv->threads_mu);
    node->done = true;
    webr_mutex_unlock(&node->srv->threads_mu);
    return NULL;
}

static void reap_finished_threads(webrd_server_t *srv, bool join_all) {
    webr_mutex_lock(&srv->threads_mu);
    webrd_thread_node_t **pp = &srv->threads;
    while (*pp) {
        webrd_thread_node_t *n = *pp;
        if (join_all || n->done) {
            *pp = n->next;
            webr_mutex_unlock(&srv->threads_mu);
            webr_thread_join(n->tid);
            free(n);
            webr_mutex_lock(&srv->threads_mu);
            pp = &srv->threads;
        } else {
            pp = &n->next;
        }
    }
    webr_mutex_unlock(&srv->threads_mu);
}

static bool spawn_client_thread(webrd_server_t *srv, webr_fd_t client_fd) {
    reap_finished_threads(srv, false);
    webrd_thread_node_t *node = (webrd_thread_node_t *)calloc(1u, sizeof(*node));
    if (!node) {
        return false;
    }
    node->client_fd = client_fd;
    node->srv       = srv;

    webr_mutex_lock(&srv->threads_mu);
    node->next   = srv->threads;
    srv->threads = node;
    webr_mutex_unlock(&srv->threads_mu);

    if (!webr_thread_create(&node->tid, client_thread_main, node)) {
        webr_mutex_lock(&srv->threads_mu);
        if (srv->threads == node) {
            srv->threads = node->next;
        }
        webr_mutex_unlock(&srv->threads_mu);
        free(node);
        return false;
    }
    return true;
}

/* ==========================================================================
 * Socket Creation & Process Isolation Helpers
 * ========================================================================== */
static webr_fd_t open_uds_listener(const char *path) {
#if defined(_WIN32)
    (void)path;
    fprintf(stderr, "[webrd] Unix domain sockets are not supported on Windows; use --listen 127.0.0.1:<port>\n");
    return WEBR_INVALID_FD;
#else
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "[webrd] socket path too long: %s\n", path);
        return WEBR_INVALID_FD;
    }
    (void)unlink(path);

    webr_fd_t fd = webr_sock_create(AF_UNIX, SOCK_STREAM, 0, false, true);
    if (fd == WEBR_INVALID_FD) {
        fprintf(stderr, "[webrd] socket(AF_UNIX) failed: %s\n", strerror(errno));
        return WEBR_INVALID_FD;
    }
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);

    if (bind((int)fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "[webrd] bind(%s) failed: %s\n", path, strerror(errno));
        webr_sock_close(fd);
        return WEBR_INVALID_FD;
    }
    if (chmod(path, 0600) != 0) {
        fprintf(stderr, "[webrd] chmod(0600, %s) failed: %s\n", path, strerror(errno));
        webr_sock_close(fd);
        (void)unlink(path);
        return WEBR_INVALID_FD;
    }
    if (listen((int)fd, 64) != 0) {
        fprintf(stderr, "[webrd] listen(%s) failed: %s\n", path, strerror(errno));
        webr_sock_close(fd);
        (void)unlink(path);
        return WEBR_INVALID_FD;
    }
    return fd;
#endif
}

static webr_fd_t open_tcp_listener(const char *host, uint16_t port) {
    if (!webr_platform_net_init()) {
        fprintf(stderr, "[webrd] network initialization failed\n");
        return WEBR_INVALID_FD;
    }

    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned int)port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags    = AI_PASSIVE;

    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, port_str, &hints, &res);
    if (gai != 0) {
        fprintf(stderr, "[webrd] getaddrinfo(%s:%u) failed: %s\n",
                host, (unsigned int)port, gai_strerror(gai));
        return WEBR_INVALID_FD;
    }

    webr_fd_t fd = WEBR_INVALID_FD;
    for (struct addrinfo *ai = res; ai != NULL; ai = ai->ai_next) {
        fd = webr_sock_create(ai->ai_family, ai->ai_socktype, ai->ai_protocol, false, true);
        if (fd == WEBR_INVALID_FD) {
            continue;
        }
        (void)webr_sock_set_reuseaddr(fd);
#if defined(_WIN32)
        if (bind((SOCKET)fd, ai->ai_addr, (int)ai->ai_addrlen) == 0 && listen((SOCKET)fd, 64) == 0) {
            break;
        }
#else
        if (bind((int)fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen((int)fd, 64) == 0) {
            break;
        }
#endif
        webr_sock_close(fd);
        fd = WEBR_INVALID_FD;
    }
    freeaddrinfo(res);
    if (fd == WEBR_INVALID_FD) {
        char emsg[128];
        fprintf(stderr, "[webrd] failed to bind TCP %s:%u: %s\n",
                host, (unsigned int)port,
                webr_sock_strerror(webr_sock_last_errno(), emsg, sizeof(emsg)));
    }
    return fd;
}

#if !defined(_WIN32)
static void apply_process_sandbox(void) {
#if defined(__linux__)
    if (prctl(PR_SET_NO_NEW_PRIVS, 1L, 0L, 0L, 0L) != 0) {
        fprintf(stderr, "[webrd] warning: PR_SET_NO_NEW_PRIVS failed: %s\n", strerror(errno));
    }
#endif
    struct rlimit rl_core;
    rl_core.rlim_cur = 0;
    rl_core.rlim_max = 0;
    (void)setrlimit(RLIMIT_CORE, &rl_core);

    struct rlimit rl_nofile;
    rl_nofile.rlim_cur = 256;
    rl_nofile.rlim_max = 256;
    (void)setrlimit(RLIMIT_NOFILE, &rl_nofile);
}
#endif

static int run_accept_loop(webrd_server_t *srv) {
    while (!g_stop_requested) {
        webr_pollfd_t pfd;
#if defined(_WIN32)
        pfd.fd = (SOCKET)srv->listen_fd;
#else
        pfd.fd = (int)srv->listen_fd;
#endif
        pfd.events  = POLLIN;
        pfd.revents = 0;
        int pr      = webr_sock_poll(&pfd, 1, 250);
        if (pr < 0) {
            int err = webr_sock_last_errno();
            if (webr_sock_err_intr(err)) {
                continue;
            }
            char emsg[128];
            fprintf(stderr, "[webrd] poll failed: %s\n",
                    webr_sock_strerror(err, emsg, sizeof(emsg)));
            return 1;
        }
        if (pr == 0) {
            if (srv->cfg.isolation == WEBRD_ISOLATION_THREAD) {
                reap_finished_threads(srv, false);
            }
            continue;
        }

        webr_fd_t client_fd = webr_sock_accept(srv->listen_fd, NULL, NULL, false, true);
        if (client_fd == WEBR_INVALID_FD) {
            int err = webr_sock_last_errno();
            if (webr_sock_err_intr(err) || webr_sock_err_wouldblock(err)) {
                continue;
            }
            if (g_stop_requested) {
                break;
            }
            char emsg[128];
            fprintf(stderr, "[webrd] accept failed: %s\n",
                    webr_sock_strerror(err, emsg, sizeof(emsg)));
            continue;
        }

        if (srv->cfg.isolation == WEBRD_ISOLATION_THREAD) {
            if (!spawn_client_thread(srv, client_fd)) {
                send_http_error(client_fd, 500, "INTERNAL", "failed to spawn worker thread");
                webr_sock_close(client_fd);
            }
        } else {
            /* external or isolated process worker */
            handle_client(srv, client_fd);
        }
    }
    return 0;
}

int webrd_server_run(const webrd_config_t *cfg) {
    if (!cfg) {
        return 1;
    }

    if (!webr_platform_net_init()) {
        fprintf(stderr, "[webrd] failed to initialize network subsystem\n");
        return 1;
    }

    g_stop_requested = 0;
    install_signal_handlers();

    webrd_server_t srv;
    memset(&srv, 0, sizeof(srv));
    srv.cfg       = *cfg;
    srv.listen_fd = WEBR_INVALID_FD;
    srv.is_tcp    = (cfg->listen_host != NULL && cfg->listen_port > 0);

    if (srv.is_tcp && is_wildcard_bind(cfg->listen_host) && !cfg->unsafe_bind_all) {
        fprintf(stderr,
                "[webrd] refusing to bind %s without --unsafe-bind-all\n",
                cfg->listen_host);
        return 1;
    }

    if (cfg->bearer_token && cfg->bearer_token[0] != '\0') {
        snprintf(srv.token, sizeof(srv.token), "%s", cfg->bearer_token);
        srv.token_required = true;
    } else if (srv.is_tcp) {
        if (!generate_hex_token(srv.token)) {
            fprintf(stderr, "[webrd] failed to generate bearer token via OS CSPRNG\n");
            return 1;
        }
        srv.token_required = true;
        fprintf(stderr, "[webrd] bearer_token=%s\n", srv.token);
    }

    if (!webr_mutex_init(&srv.mu) || !webr_mutex_init(&srv.threads_mu)) {
        fprintf(stderr, "[webrd] failed to init mutexes\n");
        return 1;
    }

    if (srv.is_tcp) {
        srv.listen_fd = open_tcp_listener(cfg->listen_host, cfg->listen_port);
    } else {
        srv.listen_fd = open_uds_listener(cfg->socket_path);
    }
    if (srv.listen_fd == WEBR_INVALID_FD) {
        webr_mutex_destroy(&srv.threads_mu);
        webr_mutex_destroy(&srv.mu);
        return 1;
    }

    if (srv.is_tcp) {
        fprintf(stderr, "[webrd] listening on http://%s:%u (isolation=%s)\n",
                cfg->listen_host, (unsigned int)cfg->listen_port,
                webrd_isolation_name(cfg->isolation));
    } else {
        fprintf(stderr, "[webrd] listening on unix://%s (isolation=%s)\n",
                cfg->socket_path, webrd_isolation_name(cfg->isolation));
    }
    fflush(stderr);

    int rc = 0;
#if !defined(_WIN32)
    if (cfg->isolation == WEBRD_ISOLATION_PROCESS) {
        webr_fd_t pair[2] = { WEBR_INVALID_FD, WEBR_INVALID_FD };
        if (!webr_sock_pair(pair, false)) {
            fprintf(stderr, "[webrd] socketpair failed: %s\n", strerror(errno));
            rc = 1;
            goto cleanup;
        }
        pid_t child = fork();
        if (child < 0) {
            fprintf(stderr, "[webrd] fork failed: %s\n", strerror(errno));
            webr_sock_close(pair[0]);
            webr_sock_close(pair[1]);
            rc = 1;
            goto cleanup;
        }
        if (child == 0) {
            /* Isolated worker child: PR_SET_NO_NEW_PRIVS (Linux) + RLIMIT_* */
            webr_sock_close(pair[0]);
            apply_process_sandbox();

            webr_engine_config_t ecfg;
            webr_engine_config_init(&ecfg);
            ecfg.block_private_ips = cfg->block_private_ips;
            if (webr_engine_create(&ecfg, &srv.engine) != WEBR_OK) {
                fprintf(stderr, "[webrd] worker webr_engine_create failed\n");
                webr_sock_close(pair[1]);
                _exit(1);
            }
            int wrc = run_accept_loop(&srv);
            server_cleanup_state(&srv);
            webr_sock_close(pair[1]);
            webr_sock_close(srv.listen_fd);
            webr_mutex_destroy(&srv.threads_mu);
            webr_mutex_destroy(&srv.mu);
            _exit(wrc);
        }

        /* Parent monitors worker until stop signal or worker exit */
        webr_sock_close(pair[1]);
        while (!g_stop_requested) {
            int   status = 0;
            pid_t w      = waitpid(child, &status, WNOHANG);
            if (w == child) {
                rc = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
                break;
            }
            webr_pollfd_t pfd;
            pfd.fd      = (int)pair[0];
            pfd.events  = POLLIN;
            pfd.revents = 0;
            (void)webr_sock_poll(&pfd, 1, 200);
        }
        if (g_stop_requested) {
            (void)kill(child, SIGTERM);
            int status = 0;
            (void)waitpid(child, &status, 0);
        }
        webr_sock_close(pair[0]);
        goto cleanup;
    }
#else
    if (cfg->isolation == WEBRD_ISOLATION_PROCESS) {
        fprintf(stderr, "[webrd] note: POSIX fork sandbox unavailable on Windows; running single-worker loop\n");
        fflush(stderr);
    }
#endif

    /* thread / external mode (or Windows single-worker mode): create engine in current process */
    webr_engine_config_t ecfg;
    webr_engine_config_init(&ecfg);
    ecfg.block_private_ips = cfg->block_private_ips;
    if (webr_engine_create(&ecfg, &srv.engine) != WEBR_OK) {
        fprintf(stderr, "[webrd] webr_engine_create failed\n");
        rc = 1;
        goto cleanup;
    }

    rc = run_accept_loop(&srv);
    if (cfg->isolation == WEBRD_ISOLATION_THREAD) {
        reap_finished_threads(&srv, true);
    }

cleanup:
    server_cleanup_state(&srv);
    if (srv.listen_fd != WEBR_INVALID_FD) {
        webr_sock_close(srv.listen_fd);
        srv.listen_fd = WEBR_INVALID_FD;
    }
#if !defined(_WIN32)
    if (!srv.is_tcp && cfg->socket_path) {
        (void)unlink(cfg->socket_path);
    }
#endif
    webr_mutex_destroy(&srv.threads_mu);
    webr_mutex_destroy(&srv.mu);
    return rc;
}
