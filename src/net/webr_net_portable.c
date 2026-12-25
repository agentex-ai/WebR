#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "net/webr_net.h"
#include "base/webr_platform.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#  include <wincrypt.h>
#endif

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/ssl.h>
#if defined(_WIN32) && defined(MBEDTLS_THREADING_ALT)
#  include <mbedtls/threading.h>
#endif
#include <mbedtls/x509_crt.h>
#if defined(MBEDTLS_PSA_CRYPTO_C)
#  include <psa/crypto.h>
#endif

#include <miniz.h>

/* ==========================================================================
 * Constants & Internal Types
 * ========================================================================== */

#define WEBR_NET_DEFAULT_UA          "WebR/0.1 (AI Agent Web Runtime)"
#define WEBR_NET_DEFAULT_TIMEOUT_MS  15000u
#define WEBR_PORTABLE_MAX_HDR_BYTES  (128u * 1024u)
#define WEBR_PORTABLE_MAX_TRAILERS   (64u * 1024u)
#define WEBR_PORTABLE_IO_CHUNK       16384u
#define WEBR_PORTABLE_PROXY_MAX_HDR  (16u * 1024u)

#if defined(_WIN32) && defined(MBEDTLS_THREADING_ALT)
static void win_mbedtls_mutex_init(mbedtls_threading_mutex_t *m) {
    if (!m) {
        return;
    }
    InitializeSRWLock((PSRWLOCK)&m->lock);
    m->is_valid = 1;
}

static void win_mbedtls_mutex_free(mbedtls_threading_mutex_t *m) {
    if (!m) {
        return;
    }
    m->is_valid = 0;
    m->lock     = NULL;
}

static int win_mbedtls_mutex_lock(mbedtls_threading_mutex_t *m) {
    if (!m || !m->is_valid) {
        return MBEDTLS_ERR_THREADING_BAD_INPUT_DATA;
    }
    AcquireSRWLockExclusive((PSRWLOCK)&m->lock);
    return 0;
}

static int win_mbedtls_mutex_unlock(mbedtls_threading_mutex_t *m) {
    if (!m || !m->is_valid) {
        return MBEDTLS_ERR_THREADING_BAD_INPUT_DATA;
    }
    ReleaseSRWLockExclusive((PSRWLOCK)&m->lock);
    return 0;
}
#endif

static webr_once_t g_tls_global_once = WEBR_ONCE_INIT;
#if defined(MBEDTLS_PSA_CRYPTO_C)
static psa_status_t g_psa_init_rc = PSA_SUCCESS;
#endif

static void tls_global_init_once_fn(void) {
#if defined(_WIN32) && defined(MBEDTLS_THREADING_ALT)
    mbedtls_threading_set_alt(win_mbedtls_mutex_init, win_mbedtls_mutex_free,
                              win_mbedtls_mutex_lock, win_mbedtls_mutex_unlock);
#endif
#if defined(MBEDTLS_PSA_CRYPTO_C)
    g_psa_init_rc = psa_crypto_init();
#endif
}

struct webr_net_async_req;

struct webr_net_client {
    webr_loop_t               *loop;
    webr_cookie_jar_t         *cookies;
    webr_budget_t             *budget;
    webr_err_state_t          *err;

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

    /* Lazily initialized TLS client state (zero overhead for plaintext HTTP) */
    bool                       tls_ready;
    mbedtls_entropy_context    entropy;
    mbedtls_ctr_drbg_context   ctr_drbg;
    mbedtls_x509_crt           ca_chain;
    mbedtls_ssl_config         ssl_conf;

    struct webr_net_async_req *async_head;
    size_t                     inflight_count;
};

typedef enum webr_content_enc {
    WEBR_ENC_NONE    = 0,
    WEBR_ENC_GZIP    = 1,
    WEBR_ENC_DEFLATE = 2
} webr_content_enc_t;

typedef enum webr_gz_state {
    GZ_ST_HDR_FIXED  = 0,
    GZ_ST_EXTRA_LEN  = 1,
    GZ_ST_EXTRA_DATA = 2,
    GZ_ST_FNAME      = 3,
    GZ_ST_FCOMMENT   = 4,
    GZ_ST_FHCRC      = 5,
    GZ_ST_DATA       = 6,
    GZ_ST_TRAILER    = 7,
    GZ_ST_DONE       = 8
} webr_gz_state_t;

typedef enum webr_def_state {
    DEF_ST_DETECT = 0,
    DEF_ST_DATA   = 1,
    DEF_ST_DONE   = 2
} webr_def_state_t;

typedef struct webr_inflate_ctx {
    tinfl_decompressor decomp;
    uint8_t            dict[TINFL_LZ_DICT_SIZE];
    size_t             dict_ofs;
    webr_content_enc_t mode;
    uint64_t           raw_in_bytes;

    /* Gzip (RFC 1952) framing state */
    webr_gz_state_t    gz_state;
    uint8_t            gz_buf[10];
    size_t             gz_buf_len;
    uint8_t            gz_flags;
    uint16_t           gz_extra_rem;
    mz_ulong           gz_crc32;
    uint32_t           gz_isize;

    /* Deflate (RFC 1950 zlib vs RFC 1951 raw) auto-detect state */
    webr_def_state_t   def_state;
    uint8_t            def_probe[2];
    size_t             def_probe_len;
    bool               def_zlib_hdr;
} webr_inflate_ctx_t;

typedef enum webr_chunk_state {
    CHUNK_ST_SIZE     = 0,
    CHUNK_ST_DATA     = 1,
    CHUNK_ST_DATA_CR  = 2,
    CHUNK_ST_DATA_LF  = 3,
    CHUNK_ST_TRAILERS = 4,
    CHUNK_ST_DONE     = 5
} webr_chunk_state_t;

typedef enum webr_hop_state {
    HOP_ST_INIT        = 0,
    HOP_ST_CONNECTING  = 1,
    HOP_ST_PROXY_WRITE = 2,
    HOP_ST_PROXY_READ  = 3,
    HOP_ST_TLS_HS      = 4,
    HOP_ST_WRITE_REQ   = 5,
    HOP_ST_READ_HDR    = 6,
    HOP_ST_READ_BODY   = 7,
    HOP_ST_DONE        = 8
} webr_hop_state_t;

typedef struct webr_portable_hop {
    webr_net_client_t         *client;
    struct webr_net_async_req *async_req;
    char                      *current_url;
    bool                       is_head_method;
    bool                       is_https;
    bool                       use_proxy_tunnel;
    uint32_t                   redirect_count;
    bool                       follow_redirects;
    size_t                     max_resp_bytes;
    webr_net_headers_cb        on_headers;
    webr_net_chunk_cb          on_chunk;
    void                      *cb_ud;

    /* Socket & loop watcher state */
    webr_fd_t                  fd;
    uint32_t                   watched_events;
    webr_hop_state_t           state;

    /* TLS session (active only when tls_active == true) */
    bool                       tls_active;
    mbedtls_ssl_context        ssl;
    char                       tls_hostname[256];

    /* Proxy CONNECT tunnel buffer (only when use_proxy_tunnel == true) */
    webr_sbuf_t                proxy_req_buf;
    size_t                     proxy_req_sent;
    webr_sbuf_t                proxy_resp_buf;

    /* Serialized HTTP/1.1 request buffer */
    webr_sbuf_t                req_buf;
    size_t                     req_sent;

    /* Raw response header accumulation buffer */
    webr_sbuf_t                hdr_buf;

    /* Per-hop parsed response metadata */
    int32_t                    status_code;
    webr_http_header_t        *headers;
    size_t                     header_count;
    size_t                     header_cap;
    char                      *location;
    char                      *content_type;
    char                      *charset;

    /* Body framing & encoding */
    bool                       is_chunked;
    bool                       has_content_length;
    uint64_t                   content_length;
    uint64_t                   raw_body_read;
    webr_content_enc_t         content_encoding;

    /* Chunked decoder state */
    webr_chunk_state_t         chunk_state;
    char                       chunk_line[64];
    size_t                     chunk_line_len;
    uint64_t                   chunk_rem;
    size_t                     trailer_line_len;
    size_t                     trailer_total_bytes;

    /* Streaming inflate context (allocated lazily for gzip/deflate) */
    webr_inflate_ctx_t        *inflate;

    /* Body accumulation (when on_chunk == NULL) */
    webr_sbuf_t                body_buf;
    size_t                     body_received;

    /* Outcome flags */
    bool                       will_redirect;
    bool                       headers_notified;
    bool                       exceeded_limit;
    bool                       aborted_by_cb;
    bool                       oom;
    bool                       done;
    webr_status_t              result_status;
    char                       err_msg[256];
} webr_portable_hop_t;

/* ==========================================================================
 * Helpers: Strings, Header Parsing, URL & IP Checks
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

static bool has_crlf_chars(const char *s) {
    if (!s) {
        return false;
    }
    for (; *s; s++) {
        if (*s == '\r' || *s == '\n') {
            return true;
        }
    }
    return false;
}

static char *parse_charset_from_ct(const char *ct) {
    if (!ct) {
        return NULL;
    }
    const char *p = ct;
    while (*p) {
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

static bool parse_u64_decimal(const char *s, size_t len, uint64_t *out) {
    if (!s || len == 0 || !out) {
        return false;
    }
    uint64_t val = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < '0' || c > '9') {
            return false;
        }
        uint64_t digit = (uint64_t)(c - '0');
        if (val > (UINT64_MAX - digit) / 10u) {
            return false;
        }
        val = val * 10u + digit;
    }
    *out = val;
    return true;
}

static bool header_tokens_contain_ci(const char *val, size_t vlen, const char *token) {
    size_t tlen = strlen(token);
    size_t pos  = 0;
    while (pos < vlen) {
        while (pos < vlen && (val[pos] == ' ' || val[pos] == '\t' || val[pos] == ',')) {
            pos++;
        }
        size_t start = pos;
        while (pos < vlen && val[pos] != ',') {
            pos++;
        }
        size_t end = pos;
        while (end > start && (val[end - 1u] == ' ' || val[end - 1u] == '\t')) {
            end--;
        }
        if ((end - start) == tlen && strncasecmp(val + start, token, tlen) == 0) {
            return true;
        }
    }
    return false;
}

static bool parse_hex_chunk_size(const char *line, size_t len, uint64_t *out) {
    size_t pos = 0;
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) {
        pos++;
    }
    uint64_t val       = 0;
    size_t   hex_count = 0;
    while (pos < len) {
        unsigned char c = (unsigned char)line[pos];
        uint64_t      d = 0;
        if (c >= '0' && c <= '9') {
            d = (uint64_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (uint64_t)(10u + (c - 'a'));
        } else if (c >= 'A' && c <= 'F') {
            d = (uint64_t)(10u + (c - 'A'));
        } else {
            break;
        }
        if (val > (UINT64_MAX - d) / 16u) {
            return false;
        }
        val = val * 16u + d;
        hex_count++;
        pos++;
    }
    if (hex_count == 0) {
        return false;
    }
    while (pos < len && (line[pos] == ' ' || line[pos] == '\t')) {
        pos++;
    }
    /* Optional ;chunk-ext allowed per RFC 9112 §7.1.1 */
    if (pos < len && line[pos] != ';') {
        return false;
    }
    *out = val;
    return true;
}

static bool find_header_end(const char *buf, size_t len, size_t *out_hdr_len, size_t *out_delim_len) {
    if (len < 4u) {
        return false;
    }
    for (size_t i = 0; i + 3u < len; i++) {
        if (buf[i] == '\r' && buf[i + 1u] == '\n' &&
            buf[i + 2u] == '\r' && buf[i + 3u] == '\n') {
            *out_hdr_len   = i;
            *out_delim_len = 4u;
            return true;
        }
    }
    return false;
}

static void hop_reset_headers(webr_portable_hop_t *h) {
    for (size_t i = 0; i < h->header_count; i++) {
        free(h->headers[i].name);
        free(h->headers[i].value);
    }
    free(h->headers);
    h->headers      = NULL;
    h->header_count = 0;
    h->header_cap   = 0;

    free(h->location);
    h->location = NULL;
    free(h->content_type);
    h->content_type = NULL;
    free(h->charset);
    h->charset = NULL;

    h->status_code        = 0;
    h->is_chunked         = false;
    h->has_content_length = false;
    h->content_length     = 0;
    h->content_encoding   = WEBR_ENC_NONE;
    h->will_redirect      = false;
}

static bool hop_append_header(webr_portable_hop_t *h, const char *name, size_t nlen,
                              const char *val, size_t vlen) {
    if (h->header_count == h->header_cap) {
        size_t new_cap = (h->header_cap == 0) ? 16u : h->header_cap * 2u;
        webr_http_header_t *next = (webr_http_header_t *)realloc(
            h->headers, new_cap * sizeof(webr_http_header_t));
        if (!next) {
            return false;
        }
        h->headers    = next;
        h->header_cap = new_cap;
    }
    char *ncopy = raw_strndup(name, nlen);
    char *vcopy = raw_strndup(val, vlen);
    if (!ncopy || !vcopy) {
        free(ncopy);
        free(vcopy);
        return false;
    }
    h->headers[h->header_count].name  = ncopy;
    h->headers[h->header_count].value = vcopy;
    h->header_count++;
    return true;
}

/* ==========================================================================
 * Mbed TLS Lazy Client Context & Non-Blocking Socket BIO
 * ========================================================================== */

static int tls_bio_send(void *ctx, const unsigned char *buf, size_t len) {
    webr_fd_t fd = *(const webr_fd_t *)ctx;
    if (fd == WEBR_INVALID_FD) {
        return MBEDTLS_ERR_NET_INVALID_CONTEXT;
    }
    for (;;) {
        intptr_t n = webr_sock_send(fd, buf, len);
        if (n >= 0) {
            return (int)n;
        }
        int err = webr_sock_last_errno();
        if (webr_sock_err_intr(err)) {
            continue;
        }
        if (webr_sock_err_wouldblock(err)) {
            return MBEDTLS_ERR_SSL_WANT_WRITE;
        }
#if defined(_WIN32)
        if (err == WSAECONNRESET || err == WSAECONNABORTED) {
            return MBEDTLS_ERR_NET_CONN_RESET;
        }
#else
        if (err == EPIPE || err == ECONNRESET) {
            return MBEDTLS_ERR_NET_CONN_RESET;
        }
#endif
        return MBEDTLS_ERR_NET_SEND_FAILED;
    }
}

static int tls_bio_recv(void *ctx, unsigned char *buf, size_t len) {
    webr_fd_t fd = *(const webr_fd_t *)ctx;
    if (fd == WEBR_INVALID_FD) {
        return MBEDTLS_ERR_NET_INVALID_CONTEXT;
    }
    for (;;) {
        intptr_t n = webr_sock_recv(fd, buf, len);
        if (n >= 0) {
            return (int)n;
        }
        int err = webr_sock_last_errno();
        if (webr_sock_err_intr(err)) {
            continue;
        }
        if (webr_sock_err_wouldblock(err)) {
            return MBEDTLS_ERR_SSL_WANT_READ;
        }
#if defined(_WIN32)
        if (err == WSAECONNRESET || err == WSAECONNABORTED) {
            return MBEDTLS_ERR_NET_CONN_RESET;
        }
#else
        if (err == ECONNRESET) {
            return MBEDTLS_ERR_NET_CONN_RESET;
        }
#endif
        return MBEDTLS_ERR_NET_RECV_FAILED;
    }
}

static bool load_ca_bundle_file(mbedtls_x509_crt *chain, const char *path) {
    if (!path || path[0] == '\0') {
        return false;
    }
    int rc = mbedtls_x509_crt_parse_file(chain, path);
    /* Positive rc indicates some legacy certs (e.g. SHA-1) skipped while valid certs loaded */
    return rc >= 0 && chain->raw.p != NULL;
}

#if defined(_WIN32)
static bool load_windows_root_cas(mbedtls_x509_crt *chain) {
    HCERTSTORE store = CertOpenSystemStoreA(0, "ROOT");
    if (!store) {
        return false;
    }
    PCCERT_CONTEXT ctx    = NULL;
    size_t         loaded = 0;
    while ((ctx = CertEnumCertificatesInStore(store, ctx)) != NULL) {
        if (ctx->dwCertEncodingType == X509_ASN_ENCODING &&
            ctx->pbCertEncoded && ctx->cbCertEncoded > 0) {
            if (mbedtls_x509_crt_parse_der(chain, ctx->pbCertEncoded,
                                           (size_t)ctx->cbCertEncoded) == 0) {
                loaded++;
            }
        }
    }
    (void)CertCloseStore(store, 0);
    return loaded > 0 && chain->raw.p != NULL;
}
#endif

static bool client_ensure_tls(webr_net_client_t *client, char *err_buf, size_t err_cap) {
    if (client->tls_ready) {
        return true;
    }

    webr_call_once(&g_tls_global_once, tls_global_init_once_fn);
#if defined(MBEDTLS_PSA_CRYPTO_C)
    if (g_psa_init_rc != PSA_SUCCESS) {
        (void)snprintf(err_buf, err_cap, "PSA crypto initialization failed (%d)",
                       (int)g_psa_init_rc);
        return false;
    }
#endif

    mbedtls_entropy_init(&client->entropy);
    mbedtls_ctr_drbg_init(&client->ctr_drbg);
    mbedtls_x509_crt_init(&client->ca_chain);
    mbedtls_ssl_config_init(&client->ssl_conf);

    static const unsigned char k_pers[] = "webr-portable-tls";
    int rc = mbedtls_ctr_drbg_seed(&client->ctr_drbg, mbedtls_entropy_func, &client->entropy,
                                   k_pers, sizeof(k_pers) - 1u);
    if (rc != 0) {
        (void)snprintf(err_buf, err_cap, "TLS RNG seed failed (-0x%04X)", (unsigned)(-rc));
        goto fail;
    }

    bool ca_loaded = false;
    if (client->ca_bundle_path && client->ca_bundle_path[0] != '\0') {
        ca_loaded = load_ca_bundle_file(&client->ca_chain, client->ca_bundle_path);
        if (!ca_loaded) {
            (void)snprintf(err_buf, err_cap, "failed to load configured CA bundle '%.160s'",
                           client->ca_bundle_path);
            goto fail;
        }
    } else {
        const char *env_file = getenv("SSL_CERT_FILE");
        if (env_file && env_file[0] != '\0') {
            ca_loaded = load_ca_bundle_file(&client->ca_chain, env_file);
        }
#if defined(_WIN32)
        if (!ca_loaded) {
            ca_loaded = load_windows_root_cas(&client->ca_chain);
        }
#else
        static const char *const k_ca_paths[] = {
            "/etc/ssl/certs/ca-certificates.crt",
            "/etc/pki/tls/certs/ca-bundle.crt",
            "/etc/ssl/ca-bundle.pem",
            "/etc/ssl/cert.pem"
        };
        for (size_t i = 0; !ca_loaded && i < sizeof(k_ca_paths) / sizeof(k_ca_paths[0]); i++) {
            ca_loaded = load_ca_bundle_file(&client->ca_chain, k_ca_paths[i]);
        }
        if (!ca_loaded) {
            const char *env_dir = getenv("SSL_CERT_DIR");
            const char *ca_dir  = (env_dir && env_dir[0] != '\0') ? env_dir : "/etc/ssl/certs";
            int         prc     = mbedtls_x509_crt_parse_path(&client->ca_chain, ca_dir);
            ca_loaded           = (prc >= 0 && client->ca_chain.raw.p != NULL);
        }
#endif
        if (!ca_loaded) {
            (void)snprintf(err_buf, err_cap, "failed to load system CA certificate bundle");
            goto fail;
        }
    }

    rc = mbedtls_ssl_config_defaults(&client->ssl_conf,
                                     MBEDTLS_SSL_IS_CLIENT,
                                     MBEDTLS_SSL_TRANSPORT_STREAM,
                                     MBEDTLS_SSL_PRESET_DEFAULT);
    if (rc != 0) {
        (void)snprintf(err_buf, err_cap, "TLS config defaults failed (-0x%04X)", (unsigned)(-rc));
        goto fail;
    }

    mbedtls_ssl_conf_authmode(&client->ssl_conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&client->ssl_conf, &client->ca_chain, NULL);
    mbedtls_ssl_conf_rng(&client->ssl_conf, mbedtls_ctr_drbg_random, &client->ctr_drbg);
    mbedtls_ssl_conf_min_tls_version(&client->ssl_conf, MBEDTLS_SSL_VERSION_TLS1_2);

#if defined(MBEDTLS_SSL_ALPN)
    static const char *k_alpn_protos[] = { "http/1.1", NULL };
    (void)mbedtls_ssl_conf_alpn_protocols(&client->ssl_conf, k_alpn_protos);
#endif

    client->tls_ready = true;
    return true;

fail:
    mbedtls_ssl_config_free(&client->ssl_conf);
    mbedtls_x509_crt_free(&client->ca_chain);
    mbedtls_ctr_drbg_free(&client->ctr_drbg);
    mbedtls_entropy_free(&client->entropy);
    return false;
}

/* ==========================================================================
 * Streaming Gzip / Deflate Decompressor (miniz tinfl_decompress)
 * ========================================================================== */

static webr_inflate_ctx_t *inflate_ctx_create(webr_content_enc_t mode) {
    webr_inflate_ctx_t *inf = (webr_inflate_ctx_t *)calloc(1u, sizeof(*inf));
    if (!inf) {
        return NULL;
    }
    tinfl_init(&inf->decomp);
    inf->mode      = mode;
    inf->gz_state  = GZ_ST_HDR_FIXED;
    inf->gz_crc32  = MZ_CRC32_INIT;
    inf->def_state = DEF_ST_DETECT;
    return inf;
}

static bool hop_emit_body(webr_portable_hop_t *h, const char *data, size_t len) {
    if (len == 0) {
        return true;
    }
    if (h->will_redirect) {
        return true;
    }
    if (len > h->max_resp_bytes || h->body_received > h->max_resp_bytes - len) {
        h->exceeded_limit = true;
        return false;
    }
    h->body_received += len;

    if (h->on_chunk) {
        if (!h->on_chunk(data, len, h->cb_ud)) {
            h->aborted_by_cb = true;
            return false;
        }
    } else {
        if (!webr_sbuf_append(&h->body_buf, data, len)) {
            h->oom = true;
            return false;
        }
    }
    return true;
}

static uint32_t read_le32(const uint8_t p[4]) {
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static bool inflate_advance_gz_hdr_state(webr_inflate_ctx_t *inf) {
    if (inf->gz_state == GZ_ST_HDR_FIXED) {
        if (inf->gz_flags & 0x04u) {
            inf->gz_state   = GZ_ST_EXTRA_LEN;
            inf->gz_buf_len = 0;
            return true;
        }
        inf->gz_state = GZ_ST_EXTRA_DATA;
    }
    if (inf->gz_state == GZ_ST_EXTRA_DATA) {
        if (inf->gz_flags & 0x08u) {
            inf->gz_state = GZ_ST_FNAME;
            return true;
        }
        inf->gz_state = GZ_ST_FNAME;
    }
    if (inf->gz_state == GZ_ST_FNAME) {
        if (inf->gz_flags & 0x10u) {
            inf->gz_state = GZ_ST_FCOMMENT;
            return true;
        }
        inf->gz_state = GZ_ST_FCOMMENT;
    }
    if (inf->gz_state == GZ_ST_FCOMMENT) {
        if (inf->gz_flags & 0x02u) {
            inf->gz_state   = GZ_ST_FHCRC;
            inf->gz_buf_len = 0;
            return true;
        }
    }
    inf->gz_state = GZ_ST_DATA;
    return true;
}

static bool inflate_pump_tinfl(webr_portable_hop_t *h, webr_inflate_ctx_t *inf,
                               const uint8_t *in_ptr, size_t in_len, size_t *out_consumed,
                               mz_uint32 base_flags, bool is_gzip, bool *out_stream_done) {
    size_t consumed  = 0;
    *out_stream_done = false;

    for (;;) {
        size_t       in_avail  = in_len - consumed;
        size_t       out_avail = TINFL_LZ_DICT_SIZE - inf->dict_ofs;
        tinfl_status st        = tinfl_decompress(&inf->decomp,
                                                  in_ptr + consumed, &in_avail,
                                                  inf->dict, inf->dict + inf->dict_ofs,
                                                  &out_avail, base_flags);
        consumed += in_avail;

        if (out_avail > 0) {
            const uint8_t *produced = inf->dict + inf->dict_ofs;
            if (is_gzip) {
                inf->gz_crc32 = mz_crc32(inf->gz_crc32, produced, out_avail);
                inf->gz_isize += (uint32_t)out_avail;
            }
            if (!hop_emit_body(h, (const char *)produced, out_avail)) {
                *out_consumed = consumed;
                return false;
            }
            inf->dict_ofs = (inf->dict_ofs + out_avail) & (TINFL_LZ_DICT_SIZE - 1u);
        }

        if (st == TINFL_STATUS_DONE) {
            *out_stream_done = true;
            *out_consumed    = consumed;
            return true;
        }
        if (st == TINFL_STATUS_HAS_MORE_OUTPUT) {
            continue;
        }
        if (st == TINFL_STATUS_NEEDS_MORE_INPUT) {
            *out_consumed = consumed;
            return true;
        }

        /* Corrupted deflate stream or Adler32 mismatch */
        (void)snprintf(h->err_msg, sizeof(h->err_msg),
                       "corrupt compressed HTTP response (tinfl status=%d)", (int)st);
        *out_consumed = consumed;
        return false;
    }
}

static bool inflate_feed_gzip(webr_portable_hop_t *h, webr_inflate_ctx_t *inf,
                              const uint8_t *data, size_t len, bool is_eof) {
    size_t pos = 0;

    while (pos < len) {
        switch (inf->gz_state) {
            case GZ_ST_HDR_FIXED: {
                size_t need = 10u - inf->gz_buf_len;
                size_t take = (len - pos < need) ? (len - pos) : need;
                memcpy(inf->gz_buf + inf->gz_buf_len, data + pos, take);
                inf->gz_buf_len += take;
                pos += take;
                if (inf->gz_buf_len == 10u) {
                    if (inf->gz_buf[0] != 0x1Fu || inf->gz_buf[1] != 0x8Bu ||
                        inf->gz_buf[2] != 8u) {
                        (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                       "invalid gzip response header");
                        return false;
                    }
                    inf->gz_flags = inf->gz_buf[3];
                    (void)inflate_advance_gz_hdr_state(inf);
                }
                break;
            }

            case GZ_ST_EXTRA_LEN: {
                size_t need = 2u - inf->gz_buf_len;
                size_t take = (len - pos < need) ? (len - pos) : need;
                memcpy(inf->gz_buf + inf->gz_buf_len, data + pos, take);
                inf->gz_buf_len += take;
                pos += take;
                if (inf->gz_buf_len == 2u) {
                    inf->gz_extra_rem = (uint16_t)((uint16_t)inf->gz_buf[0] |
                                                   ((uint16_t)inf->gz_buf[1] << 8));
                    inf->gz_state     = GZ_ST_EXTRA_DATA;
                    if (inf->gz_extra_rem == 0) {
                        (void)inflate_advance_gz_hdr_state(inf);
                    }
                }
                break;
            }

            case GZ_ST_EXTRA_DATA: {
                size_t take = ((len - pos) < (size_t)inf->gz_extra_rem)
                                  ? (len - pos)
                                  : (size_t)inf->gz_extra_rem;
                pos += take;
                inf->gz_extra_rem = (uint16_t)(inf->gz_extra_rem - take);
                if (inf->gz_extra_rem == 0) {
                    (void)inflate_advance_gz_hdr_state(inf);
                }
                break;
            }

            case GZ_ST_FNAME:
            case GZ_ST_FCOMMENT: {
                while (pos < len) {
                    uint8_t b = data[pos++];
                    if (b == 0u) {
                        (void)inflate_advance_gz_hdr_state(inf);
                        break;
                    }
                }
                break;
            }

            case GZ_ST_FHCRC: {
                size_t need = 2u - inf->gz_buf_len;
                size_t take = (len - pos < need) ? (len - pos) : need;
                inf->gz_buf_len += take;
                pos += take;
                if (inf->gz_buf_len == 2u) {
                    inf->gz_state = GZ_ST_DATA;
                }
                break;
            }

            case GZ_ST_DATA: {
                size_t    consumed    = 0;
                bool      stream_done = false;
                mz_uint32 flags       = is_eof ? 0u : (mz_uint32)TINFL_FLAG_HAS_MORE_INPUT;
                if (!inflate_pump_tinfl(h, inf, data + pos, len - pos, &consumed,
                                        flags, true, &stream_done)) {
                    return false;
                }
                pos += consumed;
                if (stream_done) {
                    inf->gz_state   = GZ_ST_TRAILER;
                    inf->gz_buf_len = 0;
                } else if (consumed == 0) {
                    (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                   "gzip decompression stalled");
                    return false;
                }
                break;
            }

            case GZ_ST_TRAILER: {
                size_t need = 8u - inf->gz_buf_len;
                size_t take = (len - pos < need) ? (len - pos) : need;
                memcpy(inf->gz_buf + inf->gz_buf_len, data + pos, take);
                inf->gz_buf_len += take;
                pos += take;
                if (inf->gz_buf_len == 8u) {
                    uint32_t expected_crc   = read_le32(inf->gz_buf);
                    uint32_t expected_isize = read_le32(inf->gz_buf + 4u);
                    if (expected_crc != (uint32_t)inf->gz_crc32 ||
                        expected_isize != inf->gz_isize) {
                        (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                       "gzip CRC32/ISIZE trailer mismatch");
                        return false;
                    }
                    inf->gz_state = GZ_ST_DONE;
                }
                break;
            }

            case GZ_ST_DONE: {
                /* Support concatenated multi-member gzip streams (RFC 1952) */
                if (data[pos] == 0x1Fu) {
                    tinfl_init(&inf->decomp);
                    inf->dict_ofs   = 0;
                    inf->gz_state   = GZ_ST_HDR_FIXED;
                    inf->gz_buf_len = 0;
                    inf->gz_crc32   = MZ_CRC32_INIT;
                    inf->gz_isize   = 0;
                } else {
                    /* Ignore trailing padding bytes after valid gzip stream */
                    pos = len;
                }
                break;
            }
        }
    }

    if (is_eof) {
        if (inf->raw_in_bytes == 0) {
            return true;
        }
        if (inf->gz_state == GZ_ST_DATA) {
            size_t consumed    = 0;
            bool   stream_done = false;
            if (!inflate_pump_tinfl(h, inf, NULL, 0, &consumed, 0u, true, &stream_done)) {
                return false;
            }
            if (!stream_done) {
                (void)snprintf(h->err_msg, sizeof(h->err_msg), "truncated gzip stream");
                return false;
            }
            inf->gz_state = GZ_ST_TRAILER;
        }
        if (inf->gz_state != GZ_ST_DONE) {
            (void)snprintf(h->err_msg, sizeof(h->err_msg), "truncated gzip response");
            return false;
        }
    }
    return true;
}

static bool inflate_feed_deflate(webr_portable_hop_t *h, webr_inflate_ctx_t *inf,
                                 const uint8_t *data, size_t len, bool is_eof) {
    size_t pos = 0;

    if (inf->def_state == DEF_ST_DETECT) {
        size_t need = 2u - inf->def_probe_len;
        size_t take = (len < need) ? len : need;
        if (take > 0) {
            memcpy(inf->def_probe + inf->def_probe_len, data, take);
            inf->def_probe_len += take;
            pos += take;
        }
        if (inf->def_probe_len < 2u && !is_eof) {
            return true;
        }
        if (inf->def_probe_len == 0 && is_eof) {
            inf->def_state = DEF_ST_DONE;
            return true;
        }

        /* Auto-detect RFC 1950 zlib header vs RFC 1951 raw deflate */
        bool looks_zlib = false;
        if (inf->def_probe_len == 2u) {
            uint8_t  cmf = inf->def_probe[0];
            uint8_t  flg = inf->def_probe[1];
            uint16_t hdr = (uint16_t)(((uint16_t)cmf << 8) | flg);
            if ((cmf & 0x0Fu) == 8u && (cmf >> 4) <= 7u && (hdr % 31u) == 0u) {
                looks_zlib = true;
            }
        }
        inf->def_zlib_hdr = looks_zlib;
        inf->def_state    = DEF_ST_DATA;

        mz_uint32 flags = inf->def_zlib_hdr ? (mz_uint32)TINFL_FLAG_PARSE_ZLIB_HEADER : 0u;
        if (!is_eof || pos < len) {
            flags |= (mz_uint32)TINFL_FLAG_HAS_MORE_INPUT;
        }
        size_t consumed    = 0;
        bool   stream_done = false;
        if (!inflate_pump_tinfl(h, inf, inf->def_probe, inf->def_probe_len, &consumed,
                                flags, false, &stream_done)) {
            return false;
        }
        if (stream_done) {
            inf->def_state = DEF_ST_DONE;
        }
    }

    if (inf->def_state == DEF_ST_DATA && (pos < len || is_eof)) {
        mz_uint32 flags = inf->def_zlib_hdr ? (mz_uint32)TINFL_FLAG_PARSE_ZLIB_HEADER : 0u;
        if (!is_eof) {
            flags |= (mz_uint32)TINFL_FLAG_HAS_MORE_INPUT;
        }
        size_t consumed    = 0;
        bool   stream_done = false;
        if (!inflate_pump_tinfl(h, inf, data + pos, len - pos, &consumed,
                                flags, false, &stream_done)) {
            return false;
        }
        if (stream_done) {
            inf->def_state = DEF_ST_DONE;
        }
    }

    if (is_eof && inf->raw_in_bytes > 0 && inf->def_state != DEF_ST_DONE) {
        (void)snprintf(h->err_msg, sizeof(h->err_msg), "truncated deflate response");
        return false;
    }
    return true;
}

static bool hop_feed_body_bytes(webr_portable_hop_t *h, const char *data, size_t len, bool is_eof) {
    if (h->will_redirect) {
        return true;
    }
    if (h->content_encoding == WEBR_ENC_NONE) {
        return hop_emit_body(h, data, len);
    }

    if (!h->inflate) {
        if (len == 0 && is_eof) {
            return true;
        }
        h->inflate = inflate_ctx_create(h->content_encoding);
        if (!h->inflate) {
            h->oom = true;
            return false;
        }
    }

    h->inflate->raw_in_bytes += (uint64_t)len;
    if (h->content_encoding == WEBR_ENC_GZIP) {
        return inflate_feed_gzip(h, h->inflate, (const uint8_t *)data, len, is_eof);
    }
    return inflate_feed_deflate(h, h->inflate, (const uint8_t *)data, len, is_eof);
}

/* ==========================================================================
 * Non-Blocking Hop State Machine (HTTP/1.1 + Optional TLS + Epoll)
 * ========================================================================== */

static void async_on_hop_done(struct webr_net_async_req *areq);
static void hop_io_cb(webr_fd_t fd, uint32_t events, void *ud);

static void hop_stop_io(webr_portable_hop_t *h) {
    if (!h) {
        return;
    }
    if (h->tls_active) {
        /* Best-effort close_notify if socket still open and hop succeeded */
        if (h->fd != WEBR_INVALID_FD && h->result_status == WEBR_OK) {
            (void)mbedtls_ssl_close_notify(&h->ssl);
        }
        mbedtls_ssl_free(&h->ssl);
        h->tls_active = false;
    }
    if (h->fd != WEBR_INVALID_FD) {
        if (h->watched_events != 0 && h->client && h->client->loop) {
            (void)webr_loop_unwatch_fd(h->client->loop, h->fd);
        }
        h->watched_events = 0;
        webr_sock_close(h->fd);
        h->fd = WEBR_INVALID_FD;
    }
    free(h->inflate);
    h->inflate = NULL;
    webr_sbuf_free(&h->proxy_req_buf);
    webr_sbuf_free(&h->proxy_resp_buf);
    webr_sbuf_free(&h->req_buf);
    webr_sbuf_free(&h->hdr_buf);
}

static void hop_cleanup(webr_portable_hop_t *h) {
    if (!h) {
        return;
    }
    hop_stop_io(h);
    hop_reset_headers(h);
    webr_sbuf_free(&h->body_buf);
}

static void hop_finish(webr_portable_hop_t *h, webr_status_t status, const char *err_msg) {
    if (h->done) {
        return;
    }
    h->done          = true;
    h->state         = HOP_ST_DONE;
    h->result_status = status;
    if (err_msg && err_msg[0] != '\0' && h->err_msg[0] == '\0') {
        (void)snprintf(h->err_msg, sizeof(h->err_msg), "%s", err_msg);
    }

    hop_stop_io(h);

    if (h->async_req) {
        async_on_hop_done(h->async_req);
    }
}

static bool hop_watch(webr_portable_hop_t *h, uint32_t want_events) {
    if (h->fd == WEBR_INVALID_FD || !h->client || !h->client->loop) {
        return false;
    }
    if (h->watched_events == want_events) {
        return true;
    }
    bool ok = false;
    if (h->watched_events == 0) {
        ok = webr_loop_watch_fd(h->client->loop, h->fd, want_events, hop_io_cb, h);
    } else {
        ok = webr_loop_mod_fd(h->client->loop, h->fd, want_events, hop_io_cb, h);
    }
    if (ok) {
        h->watched_events = want_events;
    }
    return ok;
}

typedef enum webr_io_rc {
    IO_RC_OK         = 0,
    IO_RC_EOF        = 1,
    IO_RC_WANT_READ  = 2,
    IO_RC_WANT_WRITE = 3,
    IO_RC_ERROR      = 4
} webr_io_rc_t;

static webr_io_rc_t hop_write_some(webr_portable_hop_t *h, const char *buf, size_t len,
                                   size_t *out_written) {
    *out_written = 0;
    if (h->tls_active) {
        for (;;) {
            int rc = mbedtls_ssl_write(&h->ssl, (const unsigned char *)buf, len);
            if (rc > 0) {
                *out_written = (size_t)rc;
                return IO_RC_OK;
            }
            if (rc == MBEDTLS_ERR_SSL_WANT_READ) {
                return IO_RC_WANT_READ;
            }
            if (rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
                return IO_RC_WANT_WRITE;
            }
#if defined(MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
            if (rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
                continue;
            }
#endif
            (void)snprintf(h->err_msg, sizeof(h->err_msg),
                           "TLS write failed (-0x%04X)", (unsigned)(-rc));
            return IO_RC_ERROR;
        }
    }

    for (;;) {
        intptr_t n = webr_sock_send(h->fd, buf, len);
        if (n > 0) {
            *out_written = (size_t)n;
            return IO_RC_OK;
        }
        if (n == 0) {
            return IO_RC_EOF;
        }
        int err = webr_sock_last_errno();
        if (webr_sock_err_intr(err)) {
            continue;
        }
        if (webr_sock_err_wouldblock(err)) {
            return IO_RC_WANT_WRITE;
        }
        char emsg[128];
        (void)snprintf(h->err_msg, sizeof(h->err_msg), "socket write failed: %s",
                       webr_sock_strerror(err, emsg, sizeof(emsg)));
        return IO_RC_ERROR;
    }
}

static webr_io_rc_t hop_read_some(webr_portable_hop_t *h, char *buf, size_t cap,
                                  size_t *out_read) {
    *out_read = 0;
    if (h->tls_active) {
        for (;;) {
            int rc = mbedtls_ssl_read(&h->ssl, (unsigned char *)buf, cap);
            if (rc > 0) {
                *out_read = (size_t)rc;
                return IO_RC_OK;
            }
            if (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
                return IO_RC_EOF;
            }
            if (rc == MBEDTLS_ERR_SSL_WANT_READ) {
                return IO_RC_WANT_READ;
            }
            if (rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
                return IO_RC_WANT_WRITE;
            }
#if defined(MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
            if (rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
                continue;
            }
#endif
            (void)snprintf(h->err_msg, sizeof(h->err_msg),
                           "TLS read failed (-0x%04X)", (unsigned)(-rc));
            return IO_RC_ERROR;
        }
    }

    for (;;) {
        intptr_t n = webr_sock_recv(h->fd, buf, cap);
        if (n > 0) {
            *out_read = (size_t)n;
            return IO_RC_OK;
        }
        if (n == 0) {
            return IO_RC_EOF;
        }
        int err = webr_sock_last_errno();
        if (webr_sock_err_intr(err)) {
            continue;
        }
        if (webr_sock_err_wouldblock(err)) {
            return IO_RC_WANT_READ;
        }
        char emsg[128];
        (void)snprintf(h->err_msg, sizeof(h->err_msg), "socket read failed: %s",
                       webr_sock_strerror(err, emsg, sizeof(emsg)));
        return IO_RC_ERROR;
    }
}

static bool hop_parse_headers_block(webr_portable_hop_t *h, const char *block, size_t len) {
    hop_reset_headers(h);

    /* 1. Status line */
    const char *p   = block;
    const char *end = block + len;
    const char *eol = (const char *)memchr(p, '\n', (size_t)(end - p));
    const char *line_end = eol ? eol : end;
    size_t      line_len = (size_t)(line_end - p);
    if (line_len > 0 && p[line_len - 1u] == '\r') {
        line_len--;
    }

    if (line_len < 9u || strncasecmp(p, "HTTP/", 5u) != 0) {
        (void)snprintf(h->err_msg, sizeof(h->err_msg), "malformed HTTP status line");
        return false;
    }
    const char *sp = (const char *)memchr(p, ' ', line_len);
    if (!sp) {
        (void)snprintf(h->err_msg, sizeof(h->err_msg), "HTTP status line missing status code");
        return false;
    }
    while (sp < p + line_len && *sp == ' ') {
        sp++;
    }
    int code   = 0;
    int digits = 0;
    while (sp < p + line_len && *sp >= '0' && *sp <= '9' && digits < 3) {
        code = code * 10 + (*sp - '0');
        sp++;
        digits++;
    }
    if (digits != 3) {
        (void)snprintf(h->err_msg, sizeof(h->err_msg), "invalid HTTP status code");
        return false;
    }
    h->status_code = (int32_t)code;

    if (!eol) {
        return true;
    }
    p = eol + 1u;

    /* 2. Header lines */
    while (p < end) {
        eol      = (const char *)memchr(p, '\n', (size_t)(end - p));
        line_end = eol ? eol : end;
        line_len = (size_t)(line_end - p);
        if (line_len > 0 && p[line_len - 1u] == '\r') {
            line_len--;
        }

        if (line_len > 0) {
            const char *colon = (const char *)memchr(p, ':', line_len);
            if (colon) {
                const char *name = p;
                size_t      nlen = (size_t)(colon - p);
                const char *val  = colon + 1u;
                size_t      vlen = line_len - nlen - 1u;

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

                if (nlen > 0) {
                    if (!hop_append_header(h, name, nlen, val, vlen)) {
                        h->oom = true;
                        return false;
                    }

                    if (nlen == 10u && strncasecmp(name, "Set-Cookie", 10u) == 0) {
                        if (h->client->cookies && vlen > 0) {
                            (void)webr_cookie_jar_set(h->client->cookies, h->current_url,
                                                      val, vlen, false);
                        }
                    } else if (nlen == 8u && strncasecmp(name, "Location", 8u) == 0) {
                        free(h->location);
                        h->location = raw_strndup(val, vlen);
                        if (!h->location) {
                            h->oom = true;
                            return false;
                        }
                    } else if (nlen == 12u && strncasecmp(name, "Content-Type", 12u) == 0) {
                        free(h->content_type);
                        free(h->charset);
                        h->content_type = raw_strndup(val, vlen);
                        if (!h->content_type) {
                            h->charset = NULL;
                            h->oom     = true;
                            return false;
                        }
                        h->charset = parse_charset_from_ct(h->content_type);
                    } else if (nlen == 17u && strncasecmp(name, "Transfer-Encoding", 17u) == 0) {
                        if (header_tokens_contain_ci(val, vlen, "chunked")) {
                            h->is_chunked = true;
                        }
                    } else if (nlen == 14u && strncasecmp(name, "Content-Length", 14u) == 0) {
                        uint64_t cl = 0;
                        if (!parse_u64_decimal(val, vlen, &cl)) {
                            (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                           "invalid Content-Length header");
                            return false;
                        }
                        if (h->has_content_length && h->content_length != cl) {
                            (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                           "conflicting Content-Length headers");
                            return false;
                        }
                        h->has_content_length = true;
                        h->content_length     = cl;
                    } else if (nlen == 16u && strncasecmp(name, "Content-Encoding", 16u) == 0) {
                        if ((vlen == 4u && strncasecmp(val, "gzip", 4u) == 0) ||
                            (vlen == 6u && strncasecmp(val, "x-gzip", 6u) == 0)) {
                            h->content_encoding = WEBR_ENC_GZIP;
                        } else if (vlen == 7u && strncasecmp(val, "deflate", 7u) == 0) {
                            h->content_encoding = WEBR_ENC_DEFLATE;
                        } else if (vlen == 8u && strncasecmp(val, "identity", 8u) == 0) {
                            h->content_encoding = WEBR_ENC_NONE;
                        }
                    }
                }
            }
        }

        if (!eol) {
            break;
        }
        p = eol + 1u;
    }

    /* RFC 9112 §6.3: Transfer-Encoding overrides Content-Length */
    if (h->is_chunked) {
        h->has_content_length = false;
        h->content_length     = 0;
    }
    return true;
}

static bool hop_consume_chunked(webr_portable_hop_t *h, const char *data, size_t len,
                                bool *out_complete) {
    size_t pos    = 0;
    *out_complete = false;

    while (pos < len) {
        switch (h->chunk_state) {
            case CHUNK_ST_SIZE: {
                char c = data[pos++];
                if (c == '\n') {
                    size_t slen = h->chunk_line_len;
                    if (slen > 0 && h->chunk_line[slen - 1u] == '\r') {
                        slen--;
                    }
                    uint64_t sz = 0;
                    if (!parse_hex_chunk_size(h->chunk_line, slen, &sz)) {
                        (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                       "malformed chunked transfer size");
                        return false;
                    }
                    h->chunk_line_len = 0;
                    if (sz == 0) {
                        h->chunk_state      = CHUNK_ST_TRAILERS;
                        h->trailer_line_len = 0;
                    } else {
                        h->chunk_rem   = sz;
                        h->chunk_state = CHUNK_ST_DATA;
                    }
                } else {
                    if (h->chunk_line_len + 1u >= sizeof(h->chunk_line)) {
                        (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                       "chunked size line too long");
                        return false;
                    }
                    h->chunk_line[h->chunk_line_len++] = c;
                }
                break;
            }

            case CHUNK_ST_DATA: {
                size_t avail = len - pos;
                size_t take  = ((uint64_t)avail > h->chunk_rem) ? (size_t)h->chunk_rem : avail;
                if (!hop_feed_body_bytes(h, data + pos, take, false)) {
                    return false;
                }
                pos += take;
                h->chunk_rem -= (uint64_t)take;
                if (h->chunk_rem == 0) {
                    h->chunk_state = CHUNK_ST_DATA_CR;
                }
                break;
            }

            case CHUNK_ST_DATA_CR: {
                char c = data[pos++];
                if (c == '\r') {
                    h->chunk_state = CHUNK_ST_DATA_LF;
                } else if (c == '\n') {
                    h->chunk_state    = CHUNK_ST_SIZE;
                    h->chunk_line_len = 0;
                } else {
                    (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                   "malformed chunk terminator");
                    return false;
                }
                break;
            }

            case CHUNK_ST_DATA_LF: {
                char c = data[pos++];
                if (c != '\n') {
                    (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                   "expected LF after chunk CR");
                    return false;
                }
                h->chunk_state    = CHUNK_ST_SIZE;
                h->chunk_line_len = 0;
                break;
            }

            case CHUNK_ST_TRAILERS: {
                char c = data[pos++];
                h->trailer_total_bytes++;
                if (h->trailer_total_bytes > WEBR_PORTABLE_MAX_TRAILERS) {
                    (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                   "chunked trailer section too large");
                    return false;
                }
                if (c == '\n') {
                    if (h->trailer_line_len == 0) {
                        h->chunk_state = CHUNK_ST_DONE;
                        *out_complete  = true;
                        return true;
                    }
                    h->trailer_line_len = 0;
                } else if (c != '\r') {
                    h->trailer_line_len++;
                }
                break;
            }

            case CHUNK_ST_DONE:
                *out_complete = true;
                return true;
        }
    }
    return true;
}

static bool hop_process_body_chunk(webr_portable_hop_t *h, const char *data, size_t len,
                                   bool *out_complete) {
    *out_complete = false;

    if (h->is_chunked) {
        return hop_consume_chunked(h, data, len, out_complete);
    }

    if (h->has_content_length) {
        uint64_t rem  = (h->content_length > h->raw_body_read)
                            ? (h->content_length - h->raw_body_read)
                            : 0u;
        size_t   take = ((uint64_t)len > rem) ? (size_t)rem : len;
        if (take > 0) {
            if (!hop_feed_body_bytes(h, data, take, false)) {
                return false;
            }
            h->raw_body_read += (uint64_t)take;
        }
        if (h->raw_body_read >= h->content_length) {
            *out_complete = true;
        }
        return true;
    }

    /* Close-delimited body */
    if (len > 0) {
        if (!hop_feed_body_bytes(h, data, len, false)) {
            return false;
        }
        h->raw_body_read += (uint64_t)len;
    }
    return true;
}

static webr_status_t hop_body_error_status(const webr_portable_hop_t *h) {
    if (h->exceeded_limit) {
        return WEBR_ERR_RESOURCE_LIMIT;
    }
    if (h->oom) {
        return WEBR_ERR_OOM;
    }
    if (h->aborted_by_cb) {
        return WEBR_ERR_CANCELLED;
    }
    return WEBR_ERR_NETWORK;
}

static bool hop_begin_tls(webr_portable_hop_t *h) {
    if (!client_ensure_tls(h->client, h->err_msg, sizeof(h->err_msg))) {
        return false;
    }

    mbedtls_ssl_init(&h->ssl);
    h->tls_active = true;

    int rc = mbedtls_ssl_setup(&h->ssl, &h->client->ssl_conf);
    if (rc != 0) {
        (void)snprintf(h->err_msg, sizeof(h->err_msg),
                       "TLS session setup failed (-0x%04X)", (unsigned)(-rc));
        return false;
    }

    rc = mbedtls_ssl_set_hostname(&h->ssl, h->tls_hostname);
    if (rc != 0) {
        (void)snprintf(h->err_msg, sizeof(h->err_msg),
                       "TLS SNI hostname setup failed (-0x%04X)", (unsigned)(-rc));
        return false;
    }

    mbedtls_ssl_set_bio(&h->ssl, &h->fd, tls_bio_send, tls_bio_recv, NULL);
    h->state = HOP_ST_TLS_HS;
    return true;
}

static void hop_drive(webr_portable_hop_t *h) {
    for (;;) {
        if (h->done) {
            return;
        }

        switch (h->state) {
            case HOP_ST_CONNECTING: {
                int so_err = webr_sock_get_error(h->fd);
                if (so_err != 0) {
                    char emsg[128];
                    (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                   "TCP connect failed: %s",
                                   webr_sock_strerror(so_err, emsg, sizeof(emsg)));
                    hop_finish(h, WEBR_ERR_NETWORK, h->err_msg);
                    return;
                }
                if (h->use_proxy_tunnel) {
                    h->state = HOP_ST_PROXY_WRITE;
                } else if (h->is_https) {
                    if (!hop_begin_tls(h)) {
                        hop_finish(h, WEBR_ERR_NETWORK, h->err_msg);
                        return;
                    }
                } else {
                    h->state = HOP_ST_WRITE_REQ;
                }
                break;
            }

            case HOP_ST_PROXY_WRITE: {
                while (h->proxy_req_sent < h->proxy_req_buf.len) {
                    size_t       written = 0;
                    webr_io_rc_t r       = hop_write_some(
                        h, h->proxy_req_buf.data + h->proxy_req_sent,
                        h->proxy_req_buf.len - h->proxy_req_sent, &written);
                    if (r == IO_RC_OK) {
                        h->proxy_req_sent += written;
                        continue;
                    }
                    if (r == IO_RC_WANT_WRITE) {
                        if (!hop_watch(h, WEBR_IO_WRITE)) {
                            hop_finish(h, WEBR_ERR_INTERNAL, "failed to watch socket for proxy write");
                        }
                        return;
                    }
                    hop_finish(h, WEBR_ERR_NETWORK, "proxy CONNECT write failed");
                    return;
                }
                h->state = HOP_ST_PROXY_READ;
                break;
            }

            case HOP_ST_PROXY_READ: {
                char         tmp[1024];
                size_t       got = 0;
                webr_io_rc_t r   = hop_read_some(h, tmp, sizeof(tmp), &got);
                if (r == IO_RC_WANT_READ) {
                    if (!hop_watch(h, WEBR_IO_READ)) {
                        hop_finish(h, WEBR_ERR_INTERNAL, "failed to watch socket for proxy read");
                    }
                    return;
                }
                if (r != IO_RC_OK) {
                    hop_finish(h, WEBR_ERR_NETWORK, "proxy CONNECT response failed");
                    return;
                }
                if (h->proxy_resp_buf.len + got > WEBR_PORTABLE_PROXY_MAX_HDR) {
                    hop_finish(h, WEBR_ERR_NETWORK, "proxy CONNECT response headers too large");
                    return;
                }
                if (!webr_sbuf_append(&h->proxy_resp_buf, tmp, got)) {
                    h->oom = true;
                    hop_finish(h, WEBR_ERR_OOM, "out of memory reading proxy response");
                    return;
                }
                size_t hdr_len   = 0;
                size_t delim_len = 0;
                if (!find_header_end(h->proxy_resp_buf.data, h->proxy_resp_buf.len,
                                     &hdr_len, &delim_len)) {
                    continue;
                }
                /* Verify 2xx status code from proxy */
                const char *sp   = (const char *)memchr(h->proxy_resp_buf.data, ' ', hdr_len);
                int         code = sp ? atoi(sp + 1) : 0;
                if (code < 200 || code >= 300) {
                    (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                   "proxy CONNECT rejected with status %d", code);
                    hop_finish(h, WEBR_ERR_NETWORK, h->err_msg);
                    return;
                }
                webr_sbuf_free(&h->proxy_req_buf);
                webr_sbuf_free(&h->proxy_resp_buf);
                if (!hop_begin_tls(h)) {
                    hop_finish(h, WEBR_ERR_NETWORK, h->err_msg);
                    return;
                }
                break;
            }

            case HOP_ST_TLS_HS: {
                int rc = mbedtls_ssl_handshake(&h->ssl);
                if (rc == 0) {
                    uint32_t vflags = mbedtls_ssl_get_verify_result(&h->ssl);
                    if (vflags != 0) {
                        (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                       "TLS certificate verification failed (0x%08X)", vflags);
                        hop_finish(h, WEBR_ERR_NETWORK, h->err_msg);
                        return;
                    }
                    h->state = HOP_ST_WRITE_REQ;
                    break;
                }
                if (rc == MBEDTLS_ERR_SSL_WANT_READ) {
                    if (!hop_watch(h, WEBR_IO_READ)) {
                        hop_finish(h, WEBR_ERR_INTERNAL, "failed to watch socket for TLS read");
                    }
                    return;
                }
                if (rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
                    if (!hop_watch(h, WEBR_IO_WRITE)) {
                        hop_finish(h, WEBR_ERR_INTERNAL, "failed to watch socket for TLS write");
                    }
                    return;
                }
#if defined(MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
                if (rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
                    continue;
                }
#endif
                if (rc == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
                    uint32_t vflags = mbedtls_ssl_get_verify_result(&h->ssl);
                    (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                   "TLS certificate verify failed (0x%08X)", vflags);
                } else {
                    (void)snprintf(h->err_msg, sizeof(h->err_msg),
                                   "TLS handshake failed (-0x%04X)", (unsigned)(-rc));
                }
                hop_finish(h, WEBR_ERR_NETWORK, h->err_msg);
                return;
            }

            case HOP_ST_WRITE_REQ: {
                while (h->req_sent < h->req_buf.len) {
                    size_t       written = 0;
                    webr_io_rc_t r       = hop_write_some(
                        h, h->req_buf.data + h->req_sent,
                        h->req_buf.len - h->req_sent, &written);
                    if (r == IO_RC_OK) {
                        h->req_sent += written;
                        continue;
                    }
                    if (r == IO_RC_WANT_WRITE) {
                        if (!hop_watch(h, WEBR_IO_WRITE)) {
                            hop_finish(h, WEBR_ERR_INTERNAL, "failed to watch socket for write");
                        }
                        return;
                    }
                    if (r == IO_RC_WANT_READ) {
                        if (!hop_watch(h, WEBR_IO_READ)) {
                            hop_finish(h, WEBR_ERR_INTERNAL, "failed to watch socket for TLS write");
                        }
                        return;
                    }
                    hop_finish(h, WEBR_ERR_NETWORK,
                               h->err_msg[0] ? h->err_msg : "HTTP request write failed");
                    return;
                }
                webr_sbuf_free(&h->req_buf);
                h->state = HOP_ST_READ_HDR;
                break;
            }

            case HOP_ST_READ_HDR: {
                size_t hdr_len   = 0;
                size_t delim_len = 0;
                while (!find_header_end(h->hdr_buf.data ? h->hdr_buf.data : "",
                                        h->hdr_buf.len, &hdr_len, &delim_len)) {
                    char         tmp[4096];
                    size_t       got = 0;
                    webr_io_rc_t r   = hop_read_some(h, tmp, sizeof(tmp), &got);
                    if (r == IO_RC_WANT_READ) {
                        if (!hop_watch(h, WEBR_IO_READ)) {
                            hop_finish(h, WEBR_ERR_INTERNAL, "failed to watch socket for read");
                        }
                        return;
                    }
                    if (r == IO_RC_WANT_WRITE) {
                        if (!hop_watch(h, WEBR_IO_WRITE)) {
                            hop_finish(h, WEBR_ERR_INTERNAL, "failed to watch socket for TLS read");
                        }
                        return;
                    }
                    if (r == IO_RC_EOF) {
                        hop_finish(h, WEBR_ERR_NETWORK, "unexpected EOF while reading HTTP headers");
                        return;
                    }
                    if (r == IO_RC_ERROR) {
                        hop_finish(h, WEBR_ERR_NETWORK, h->err_msg);
                        return;
                    }
                    if (h->hdr_buf.len + got > WEBR_PORTABLE_MAX_HDR_BYTES) {
                        hop_finish(h, WEBR_ERR_NETWORK, "HTTP response headers exceeded limit");
                        return;
                    }
                    if (!webr_sbuf_append(&h->hdr_buf, tmp, got)) {
                        h->oom = true;
                        hop_finish(h, WEBR_ERR_OOM, "out of memory reading HTTP headers");
                        return;
                    }
                }

                if (!hop_parse_headers_block(h, h->hdr_buf.data, hdr_len)) {
                    hop_finish(h, h->oom ? WEBR_ERR_OOM : WEBR_ERR_NETWORK, h->err_msg);
                    return;
                }

                size_t consumed  = hdr_len + delim_len;
                size_t extra_len = h->hdr_buf.len - consumed;

                /* Discard intermediate 1xx informational headers (100 Continue, 103 Early Hints) */
                if (h->status_code >= 100 && h->status_code < 200 && h->status_code != 101) {
                    if (extra_len > 0) {
                        memmove(h->hdr_buf.data, h->hdr_buf.data + consumed, extra_len);
                    }
                    h->hdr_buf.len = extra_len;
                    if (h->hdr_buf.data) {
                        h->hdr_buf.data[extra_len] = '\0';
                    }
                    continue;
                }

                h->will_redirect = h->follow_redirects &&
                                   is_redirect_status(h->status_code) &&
                                   h->location != NULL;

                if (!h->will_redirect && !h->headers_notified && h->on_headers) {
                    h->headers_notified = true;
                    webr_http_resp_t meta;
                    memset(&meta, 0, sizeof(meta));
                    meta.status_code    = h->status_code;
                    meta.final_url      = h->current_url;
                    meta.content_type   = h->content_type;
                    meta.charset        = h->charset;
                    meta.headers        = h->headers;
                    meta.header_count   = h->header_count;
                    meta.redirect_count = h->redirect_count;
                    if (!h->on_headers(&meta, h->cb_ud)) {
                        h->aborted_by_cb = true;
                        hop_finish(h, WEBR_ERR_CANCELLED, "HTTP transfer aborted by callback");
                        return;
                    }
                }

                /* Responses with no body or redirect hops we are immediately following */
                bool no_body = h->will_redirect ||
                               h->is_head_method ||
                               h->status_code == 204 ||
                               h->status_code == 304 ||
                               (!h->is_chunked && h->has_content_length && h->content_length == 0);
                if (no_body) {
                    hop_finish(h, WEBR_OK, NULL);
                    return;
                }

                h->state       = HOP_ST_READ_BODY;
                h->chunk_state = CHUNK_ST_SIZE;

                /* Process any body bytes already buffered after \r\n\r\n */
                if (extra_len > 0) {
                    bool complete = false;
                    if (!hop_process_body_chunk(h, h->hdr_buf.data + consumed, extra_len,
                                                &complete)) {
                        hop_finish(h, hop_body_error_status(h), h->err_msg);
                        return;
                    }
                    if (complete) {
                        if (!hop_feed_body_bytes(h, NULL, 0, true)) {
                            hop_finish(h, hop_body_error_status(h), h->err_msg);
                            return;
                        }
                        hop_finish(h, WEBR_OK, NULL);
                        return;
                    }
                }
                webr_sbuf_free(&h->hdr_buf);
                break;
            }

            case HOP_ST_READ_BODY: {
                char         tmp[WEBR_PORTABLE_IO_CHUNK];
                size_t       got = 0;
                webr_io_rc_t r   = hop_read_some(h, tmp, sizeof(tmp), &got);
                if (r == IO_RC_OK) {
                    bool complete = false;
                    if (!hop_process_body_chunk(h, tmp, got, &complete)) {
                        hop_finish(h, hop_body_error_status(h), h->err_msg);
                        return;
                    }
                    if (complete) {
                        if (!hop_feed_body_bytes(h, NULL, 0, true)) {
                            hop_finish(h, hop_body_error_status(h), h->err_msg);
                            return;
                        }
                        hop_finish(h, WEBR_OK, NULL);
                        return;
                    }
                    continue;
                }
                if (r == IO_RC_WANT_READ) {
                    if (!hop_watch(h, WEBR_IO_READ)) {
                        hop_finish(h, WEBR_ERR_INTERNAL, "failed to watch socket for body read");
                    }
                    return;
                }
                if (r == IO_RC_WANT_WRITE) {
                    if (!hop_watch(h, WEBR_IO_WRITE)) {
                        hop_finish(h, WEBR_ERR_INTERNAL, "failed to watch socket for TLS body read");
                    }
                    return;
                }
                if (r == IO_RC_EOF) {
                    if (h->is_chunked && h->chunk_state != CHUNK_ST_DONE) {
                        hop_finish(h, WEBR_ERR_NETWORK, "unexpected EOF in chunked response");
                        return;
                    }
                    if (h->has_content_length && h->raw_body_read < h->content_length) {
                        hop_finish(h, WEBR_ERR_NETWORK, "unexpected EOF before Content-Length");
                        return;
                    }
                    if (!hop_feed_body_bytes(h, NULL, 0, true)) {
                        hop_finish(h, hop_body_error_status(h), h->err_msg);
                        return;
                    }
                    hop_finish(h, WEBR_OK, NULL);
                    return;
                }
                hop_finish(h, WEBR_ERR_NETWORK, h->err_msg);
                return;
            }

            case HOP_ST_INIT:
            case HOP_ST_DONE:
                return;
        }
    }
}

static void hop_io_cb(webr_fd_t fd, uint32_t events, void *ud) {
    (void)events;
    webr_portable_hop_t *h = (webr_portable_hop_t *)ud;
    if (!h || h->done || fd != h->fd) {
        return;
    }
    hop_drive(h);
}

/* ==========================================================================
 * Request Serialization & Non-Blocking DNS-Pinned Connect
 * ========================================================================== */

static bool serialize_http_request(webr_net_client_t *client, const webr_parsed_url_t *parsed,
                                   const char *current_url, const char *current_method,
                                   const char *orig_method, const webr_http_header_t *headers,
                                   size_t header_count, const void *current_body,
                                   size_t current_blen, const char *current_ct,
                                   bool crossed_origin, bool is_same_site, bool send_cookies,
                                   bool is_top_level_nav, bool use_proxy_abs_uri,
                                   webr_sbuf_t *out_req) {
    if (has_crlf_chars(current_method)) {
        return false;
    }

    /* Request line: METHOD target HTTP/1.1\r\n */
    if (!webr_sbuf_appendf(out_req, "%s ", current_method)) {
        return false;
    }
    if (use_proxy_abs_uri) {
        /* Strip optional #fragment for proxy request-target */
        const char *hash = strchr(current_url, '#');
        size_t      ulen = hash ? (size_t)(hash - current_url) : strlen(current_url);
        if (!webr_sbuf_append(out_req, current_url, ulen)) {
            return false;
        }
    } else {
        const char *path = (parsed->path && parsed->path[0] != '\0') ? parsed->path : "/";
        if (!webr_sbuf_append_str(out_req, path)) {
            return false;
        }
        if (parsed->query != NULL) {
            if (!webr_sbuf_append_char(out_req, '?') ||
                !webr_sbuf_append_str(out_req, parsed->query)) {
                return false;
            }
        }
    }
    if (!webr_sbuf_append_str(out_req, " HTTP/1.1\r\n")) {
        return false;
    }

    /* Scan caller-supplied headers for overrides */
    bool has_manual_host   = false;
    bool has_manual_ua     = false;
    bool has_manual_accept = false;
    bool has_manual_ae     = false;
    bool has_manual_cookie = false;
    bool has_manual_ct     = false;

    for (size_t i = 0; i < header_count; i++) {
        const char *hname = headers[i].name;
        if (!hname || hname[0] == '\0') {
            continue;
        }
        if (crossed_origin && is_sensitive_header_name(hname)) {
            continue;
        }
        if (strcasecmp(hname, "Host") == 0) {
            has_manual_host = true;
        } else if (strcasecmp(hname, "User-Agent") == 0) {
            has_manual_ua = true;
        } else if (strcasecmp(hname, "Accept") == 0) {
            has_manual_accept = true;
        } else if (strcasecmp(hname, "Accept-Encoding") == 0) {
            has_manual_ae = true;
        } else if (strcasecmp(hname, "Cookie") == 0) {
            has_manual_cookie = true;
        } else if (strcasecmp(hname, "Content-Type") == 0) {
            if (!current_body && current_blen == 0 && strcmp(current_method, "GET") == 0 &&
                orig_method && strcasecmp(orig_method, "GET") != 0) {
                continue;
            }
            has_manual_ct = true;
        }
    }

    /* Host header */
    if (!has_manual_host) {
        uint16_t def_port = (strcmp(parsed->scheme, "https") == 0) ? 443u : 80u;
        bool     is_v6    = (strchr(parsed->host, ':') != NULL);
        bool     show_p   = (parsed->port != 0 && parsed->port != def_port);
        if (is_v6) {
            if (show_p) {
                if (!webr_sbuf_appendf(out_req, "Host: [%s]:%u\r\n",
                                       parsed->host, (unsigned)parsed->port)) {
                    return false;
                }
            } else {
                if (!webr_sbuf_appendf(out_req, "Host: [%s]\r\n", parsed->host)) {
                    return false;
                }
            }
        } else {
            if (show_p) {
                if (!webr_sbuf_appendf(out_req, "Host: %s:%u\r\n",
                                       parsed->host, (unsigned)parsed->port)) {
                    return false;
                }
            } else {
                if (!webr_sbuf_appendf(out_req, "Host: %s\r\n", parsed->host)) {
                    return false;
                }
            }
        }
    }

    /* Standard client headers */
    if (!has_manual_ua && client->user_agent) {
        if (!webr_sbuf_appendf(out_req, "User-Agent: %s\r\n", client->user_agent)) {
            return false;
        }
    }
    if (!has_manual_accept) {
        if (!webr_sbuf_append_str(out_req, "Accept: */*\r\n")) {
            return false;
        }
    }
    if (!has_manual_ae) {
        if (!webr_sbuf_append_str(out_req, "Accept-Encoding: gzip, deflate\r\n")) {
            return false;
        }
    }
    if (!webr_sbuf_append_str(out_req, "Connection: close\r\n")) {
        return false;
    }

    /* Caller-supplied headers */
    for (size_t i = 0; i < header_count; i++) {
        const char *hname = headers[i].name;
        const char *hval  = headers[i].value ? headers[i].value : "";
        if (!hname || hname[0] == '\0') {
            continue;
        }
        if (has_crlf_chars(hname) || has_crlf_chars(hval)) {
            continue;
        }
        if (crossed_origin && is_sensitive_header_name(hname)) {
            continue;
        }
        if (strcasecmp(hname, "Connection") == 0 ||
            strcasecmp(hname, "Content-Length") == 0 ||
            strcasecmp(hname, "Transfer-Encoding") == 0 ||
            strcasecmp(hname, "Expect") == 0) {
            continue;
        }
        if (strcasecmp(hname, "Content-Type") == 0 && !current_body && current_blen == 0 &&
            strcmp(current_method, "GET") == 0 && orig_method &&
            strcasecmp(orig_method, "GET") != 0) {
            continue;
        }
        if (!webr_sbuf_appendf(out_req, "%s: %s\r\n", hname, hval)) {
            return false;
        }
    }

    /* Explicit content_type if not already provided */
    if (current_ct && current_ct[0] != '\0' && !has_manual_ct && !has_crlf_chars(current_ct)) {
        if (!webr_sbuf_appendf(out_req, "Content-Type: %s\r\n", current_ct)) {
            return false;
        }
    }

    /* Cookie header from RFC 6265 Cookie Jar */
    if (send_cookies && client->cookies && !has_manual_cookie) {
        webr_sbuf_t cookie_val;
        webr_sbuf_init(&cookie_val, NULL);
        if (webr_cookie_jar_build_header(client->cookies, current_url,
                                         false, is_same_site, is_top_level_nav,
                                         &cookie_val) &&
            cookie_val.len > 0) {
            bool ok = webr_sbuf_appendf(out_req, "Cookie: %s\r\n", cookie_val.data);
            webr_sbuf_free(&cookie_val);
            if (!ok) {
                return false;
            }
        } else {
            webr_sbuf_free(&cookie_val);
        }
    }

    /* Request body framing */
    if (current_body && current_blen > 0) {
        if (!webr_sbuf_appendf(out_req, "Content-Length: %zu\r\n", current_blen)) {
            return false;
        }
    } else if (strcasecmp(current_method, "POST") == 0 ||
               strcasecmp(current_method, "PUT") == 0 ||
               strcasecmp(current_method, "PATCH") == 0) {
        if (!webr_sbuf_append_str(out_req, "Content-Length: 0\r\n")) {
            return false;
        }
    }

    if (!webr_sbuf_append_str(out_req, "\r\n")) {
        return false;
    }

    if (current_body && current_blen > 0) {
        if (!webr_sbuf_append(out_req, current_body, current_blen)) {
            return false;
        }
    }
    return true;
}

static bool build_sockaddr_from_ip(const char *ip, uint16_t port,
                                   struct sockaddr_storage *out_ss, socklen_t *out_len) {
    memset(out_ss, 0, sizeof(*out_ss));
    struct sockaddr_in *sa4 = (struct sockaddr_in *)out_ss;
    if (inet_pton(AF_INET, ip, &sa4->sin_addr) == 1) {
        sa4->sin_family = AF_INET;
        sa4->sin_port   = htons(port);
        *out_len        = (socklen_t)sizeof(struct sockaddr_in);
        return true;
    }
    struct sockaddr_in6 *sa6 = (struct sockaddr_in6 *)out_ss;
    if (inet_pton(AF_INET6, ip, &sa6->sin6_addr) == 1) {
        sa6->sin6_family = AF_INET6;
        sa6->sin6_port   = htons(port);
        *out_len         = (socklen_t)sizeof(struct sockaddr_in6);
        return true;
    }
    return false;
}

static bool hop_start(webr_portable_hop_t *h, const webr_parsed_url_t *parsed,
                      const char *connect_ip, uint16_t connect_port,
                      bool use_proxy_abs_uri, bool use_proxy_tunnel,
                      const char *current_method, const char *orig_method,
                      const webr_http_header_t *headers, size_t header_count,
                      const void *current_body, size_t current_blen, const char *current_ct,
                      bool crossed_origin, bool is_same_site, bool send_cookies,
                      bool is_top_level_nav) {
    h->fd               = WEBR_INVALID_FD;
    h->is_head_method   = (strcasecmp(current_method, "HEAD") == 0);
    h->is_https         = (strcmp(parsed->scheme, "https") == 0);
    h->use_proxy_tunnel = use_proxy_tunnel;
    (void)snprintf(h->tls_hostname, sizeof(h->tls_hostname), "%s", parsed->host);

    webr_sbuf_init(&h->proxy_req_buf, NULL);
    webr_sbuf_init(&h->proxy_resp_buf, NULL);
    webr_sbuf_init(&h->req_buf, NULL);
    webr_sbuf_init(&h->hdr_buf, NULL);
    webr_sbuf_init(&h->body_buf, NULL);

    if (use_proxy_tunnel) {
        bool is_v6 = (strchr(parsed->host, ':') != NULL);
        bool ok;
        if (is_v6) {
            ok = webr_sbuf_appendf(&h->proxy_req_buf,
                                   "CONNECT [%s]:%u HTTP/1.1\r\nHost: [%s]:%u\r\n\r\n",
                                   parsed->host, (unsigned)parsed->port,
                                   parsed->host, (unsigned)parsed->port);
        } else {
            ok = webr_sbuf_appendf(&h->proxy_req_buf,
                                   "CONNECT %s:%u HTTP/1.1\r\nHost: %s:%u\r\n\r\n",
                                   parsed->host, (unsigned)parsed->port,
                                   parsed->host, (unsigned)parsed->port);
        }
        if (!ok) {
            h->oom = true;
            return false;
        }
    }

    if (!serialize_http_request(h->client, parsed, h->current_url, current_method, orig_method,
                                headers, header_count, current_body, current_blen, current_ct,
                                crossed_origin, is_same_site, send_cookies, is_top_level_nav,
                                use_proxy_abs_uri, &h->req_buf)) {
        h->oom = true;
        return false;
    }

    struct sockaddr_storage ss;
    socklen_t               ss_len = 0;
    if (!build_sockaddr_from_ip(connect_ip, connect_port, &ss, &ss_len)) {
        (void)snprintf(h->err_msg, sizeof(h->err_msg), "invalid resolved IP '%s'", connect_ip);
        return false;
    }

    webr_fd_t fd = webr_sock_create((int)ss.ss_family, SOCK_STREAM, 0, true, true);
    if (fd == WEBR_INVALID_FD) {
        char emsg[128];
        (void)snprintf(h->err_msg, sizeof(h->err_msg), "socket() failed: %s",
                       webr_sock_strerror(webr_sock_last_errno(), emsg, sizeof(emsg)));
        return false;
    }
    (void)webr_sock_set_nodelay(fd);

#if defined(_WIN32)
    int rc = connect((SOCKET)fd, (const struct sockaddr *)&ss, (int)ss_len);
#else
    int rc = connect((int)fd, (const struct sockaddr *)&ss, ss_len);
#endif
    if (rc < 0) {
        int err = webr_sock_last_errno();
        if (!webr_sock_err_inprogress(err)) {
            char emsg[128];
            (void)snprintf(h->err_msg, sizeof(h->err_msg), "connect() failed: %s",
                           webr_sock_strerror(err, emsg, sizeof(emsg)));
            webr_sock_close(fd);
            return false;
        }
    }

    h->fd = fd;
    if (rc == 0) {
        /* Immediate connect completion (common on loopback) */
        if (h->use_proxy_tunnel) {
            h->state = HOP_ST_PROXY_WRITE;
        } else if (h->is_https) {
            if (!hop_begin_tls(h)) {
                hop_stop_io(h);
                return false;
            }
        } else {
            h->state = HOP_ST_WRITE_REQ;
        }
        hop_drive(h);
    } else {
        h->state = HOP_ST_CONNECTING;
        if (!hop_watch(h, WEBR_IO_WRITE)) {
            (void)snprintf(h->err_msg, sizeof(h->err_msg), "failed to watch connecting socket");
            hop_stop_io(h);
            return false;
        }
    }
    return true;
}

static bool resolve_hop_endpoint(webr_net_client_t *client, const webr_parsed_url_t *parsed,
                                 char *out_ip, size_t out_ip_cap, uint16_t *out_port,
                                 bool *out_proxy_abs_uri, bool *out_proxy_tunnel,
                                 webr_status_t *out_status, char *err_buf, size_t err_cap) {
    *out_proxy_abs_uri = false;
    *out_proxy_tunnel  = false;

    /* Always enforce SSRF target validation when block_private_ips is enabled */
    char          target_ip[INET6_ADDRSTRLEN];
    webr_status_t res_st = webr_net_resolve_host(parsed->host, parsed->port,
                                                 client->block_private_ips,
                                                 target_ip, sizeof(target_ip),
                                                 client->err);
    if (res_st != WEBR_OK) {
        if (err_buf && err_cap > 0) {
            if (res_st == WEBR_ERR_SSRF_BLOCKED) {
                (void)snprintf(err_buf, err_cap, "SSRF blocked host '%.180s'", parsed->host);
            } else {
                (void)snprintf(err_buf, err_cap, "DNS resolution failed for '%.180s'",
                               parsed->host);
            }
        }
        *out_status = res_st;
        return false;
    }

    if (client->proxy_url && client->proxy_url[0] != '\0') {
        webr_parsed_url_t purl;
        if (!webr_url_parse(client->proxy_url, NULL, &purl) ||
            strcmp(purl.scheme, "http") != 0 || purl.host[0] == '\0') {
            webr_url_free(&purl);
            if (err_buf && err_cap > 0) {
                (void)snprintf(err_buf, err_cap, "unsupported proxy_url '%.160s'",
                               client->proxy_url);
            }
            webr_err_set(client->err, WEBR_ERR_INVALID_ARG,
                         "portable profile supports http:// proxy_url only");
            *out_status = WEBR_ERR_INVALID_ARG;
            return false;
        }
        uint16_t pport = (purl.port > 0) ? purl.port : 80u;
        res_st         = webr_net_resolve_host(purl.host, pport, false,
                                               out_ip, out_ip_cap, client->err);
        webr_url_free(&purl);
        if (res_st != WEBR_OK) {
            if (err_buf && err_cap > 0) {
                (void)snprintf(err_buf, err_cap, "failed to resolve proxy host");
            }
            *out_status = res_st;
            return false;
        }
        *out_port = pport;
        if (strcmp(parsed->scheme, "https") == 0) {
            *out_proxy_tunnel = true;
        } else {
            *out_proxy_abs_uri = true;
        }
        *out_status = WEBR_OK;
        return true;
    }

    (void)snprintf(out_ip, out_ip_cap, "%s", target_ip);
    *out_port   = parsed->port;
    *out_status = WEBR_OK;
    return true;
}

static bool hop_is_done_pred(void *ud) {
    const webr_portable_hop_t *h = (const webr_portable_hop_t *)ud;
    return h->done;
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

    return c;
}

void webr_net_client_destroy(webr_net_client_t *client) {
    if (!client) {
        return;
    }
    while (client->async_head) {
        webr_net_fetch_cancel(client->async_head);
    }
    if (client->tls_ready) {
        mbedtls_ssl_config_free(&client->ssl_conf);
        mbedtls_x509_crt_free(&client->ca_chain);
        mbedtls_ctr_drbg_free(&client->ctr_drbg);
        mbedtls_entropy_free(&client->entropy);
        client->tls_ready = false;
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

        if (webr_now_ms() >= deadline_ms) {
            webr_err_set(client->err, WEBR_ERR_TIMEOUT, "HTTP request timed out");
            final_status = WEBR_ERR_TIMEOUT;
            break;
        }

        /* 1. Parse and validate URL scheme */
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

        /* 3. DNS resolution + SSRF guard + DNS pinning */
        char          connect_ip[INET6_ADDRSTRLEN];
        uint16_t      connect_port  = 0;
        bool          proxy_abs_uri = false;
        bool          proxy_tunnel  = false;
        webr_status_t res_st        = WEBR_OK;
        if (!resolve_hop_endpoint(client, &parsed, connect_ip, sizeof(connect_ip), &connect_port,
                                  &proxy_abs_uri, &proxy_tunnel, &res_st, NULL, 0)) {
            webr_url_free(&parsed);
            final_status = res_st;
            break;
        }

        /* 4. Drive non-blocking HTTP/1.1 (+ optional TLS) hop on epoll loop */
        webr_portable_hop_t hop;
        memset(&hop, 0, sizeof(hop));
        hop.client           = client;
        hop.current_url      = current_url;
        hop.redirect_count   = redirect_count;
        hop.follow_redirects = req->follow_redirects;
        hop.max_resp_bytes   = max_resp_bytes;
        hop.on_headers       = on_headers;
        hop.on_chunk         = on_chunk;
        hop.cb_ud            = cb_ud;
        hop.fd               = -1;

        bool started = hop_start(&hop, &parsed, connect_ip, connect_port,
                                 proxy_abs_uri, proxy_tunnel, current_method, req->method,
                                 req->headers, req->header_count, current_body, current_blen,
                                 current_ct, crossed_origin, is_same_site, req->send_cookies,
                                 req->is_top_level_nav);
        webr_url_free(&parsed);

        if (!started) {
            webr_status_t st = hop.oom ? WEBR_ERR_OOM : WEBR_ERR_NETWORK;
            webr_err_set(client->err, st,
                         hop.err_msg[0] ? hop.err_msg : "failed to start HTTP request");
            hop_cleanup(&hop);
            final_status = st;
            break;
        }

        webr_status_t loop_st = WEBR_OK;
        if (!hop.done) {
            loop_st = webr_loop_run_until(client->loop, hop_is_done_pred, &hop, deadline_ms);
        }
        hop_stop_io(&hop);

        /* Evaluate transfer outcome */
        if (loop_st == WEBR_ERR_CANCELLED || webr_loop_is_cancelled(client->loop)) {
            webr_err_set(client->err, WEBR_ERR_CANCELLED, "HTTP request cancelled");
            hop_cleanup(&hop);
            final_status = WEBR_ERR_CANCELLED;
            break;
        }
        if (hop.exceeded_limit) {
            webr_err_setf(client->err, WEBR_ERR_RESOURCE_LIMIT,
                          "response body exceeded max_resp_bytes (%zu)", max_resp_bytes);
            hop_cleanup(&hop);
            final_status = WEBR_ERR_RESOURCE_LIMIT;
            break;
        }
        if (hop.oom) {
            webr_err_set(client->err, WEBR_ERR_OOM, "out of memory reading HTTP response");
            hop_cleanup(&hop);
            final_status = WEBR_ERR_OOM;
            break;
        }
        if (hop.aborted_by_cb) {
            webr_err_set(client->err, WEBR_ERR_CANCELLED, "HTTP transfer aborted by callback");
            hop_cleanup(&hop);
            final_status = WEBR_ERR_CANCELLED;
            break;
        }
        if (loop_st == WEBR_ERR_TIMEOUT) {
            webr_err_set(client->err, WEBR_ERR_TIMEOUT, "HTTP request timed out");
            hop_cleanup(&hop);
            final_status = WEBR_ERR_TIMEOUT;
            break;
        }
        if (hop.result_status != WEBR_OK) {
            webr_err_set(client->err, hop.result_status,
                         hop.err_msg[0] ? hop.err_msg : "HTTP transport error");
            final_status = hop.result_status;
            hop_cleanup(&hop);
            break;
        }

        /* 5. Handle Redirects (301/302/303/307/308) */
        if (req->follow_redirects && is_redirect_status(hop.status_code) && hop.location) {
            if (redirect_count >= WEBR_NET_MAX_REDIRECTS) {
                webr_err_setf(client->err, WEBR_ERR_NETWORK,
                              "exceeded max redirects (%u)", WEBR_NET_MAX_REDIRECTS);
                hop_cleanup(&hop);
                final_status = WEBR_ERR_NETWORK;
                break;
            }

            webr_parsed_url_t next_u;
            if (!webr_url_parse(hop.location, current_url, &next_u)) {
                webr_err_setf(client->err, WEBR_ERR_NETWORK,
                              "invalid redirect Location '%s'", hop.location);
                hop_cleanup(&hop);
                final_status = WEBR_ERR_NETWORK;
                break;
            }

            bool same_orig = webr_url_same_origin(current_url, next_u.href);
            if (!same_orig) {
                crossed_origin = true;
                is_same_site   = false;
            }

            if (hop.status_code == 303) {
                if (strcasecmp(current_method, "HEAD") != 0) {
                    current_method = "GET";
                }
                current_body = NULL;
                current_blen = 0;
                current_ct   = NULL;
            } else if ((hop.status_code == 301 || hop.status_code == 302) &&
                       strcasecmp(current_method, "POST") == 0) {
                current_method = "GET";
                current_body   = NULL;
                current_blen   = 0;
                current_ct     = NULL;
            }

            char *next_url = raw_strdup(next_u.href);
            webr_url_free(&next_u);
            hop_cleanup(&hop);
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
            out_resp->status_code    = hop.status_code;
            out_resp->final_url      = current_url;
            current_url              = NULL;
            out_resp->content_type   = hop.content_type;
            hop.content_type         = NULL;
            out_resp->charset        = hop.charset;
            hop.charset              = NULL;
            out_resp->headers        = hop.headers;
            out_resp->header_count   = hop.header_count;
            hop.headers              = NULL;
            hop.header_count         = 0;
            hop.header_cap           = 0;
            out_resp->redirect_count = redirect_count;

            if (!on_chunk) {
                webr_buf_t detached = { NULL, 0 };
                if (!webr_sbuf_detach(&hop.body_buf, &detached)) {
                    hop_cleanup(&hop);
                    webr_http_resp_free(out_resp);
                    webr_err_set(client->err, WEBR_ERR_OOM, "out of memory detaching body");
                    final_status = WEBR_ERR_OOM;
                    break;
                }
                out_resp->body     = detached.data;
                out_resp->body_len = detached.len;
            }
        }

        hop_cleanup(&hop);
        final_status = WEBR_OK;
        break;
    }

    free(current_url);
    return final_status;
}

/* ==========================================================================
 * Public API: Non-Blocking Async Fetch on Shared webr_loop_t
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

    /* Active non-blocking hop */
    webr_portable_hop_t        hop;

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

static void async_req_free(webr_net_async_req_t *areq) {
    if (!areq) {
        return;
    }
    async_cancel_timer(areq);
    hop_cleanup(&areq->hop);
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
        return;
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
    hop_cleanup(&areq->hop);

    webr_net_client_t *client = areq->client;
    if (client && client->loop &&
        webr_loop_post_task(client->loop, WEBR_TASK_P2_IO, async_deliver_task_cb,
                            (void *)areq->delivery_id)) {
        return;
    }

    if (areq->in_start) {
        areq->post_failed = true;
        return;
    }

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

    if (webr_now_ms() >= areq->deadline_ms) {
        webr_err_set(client->err, WEBR_ERR_TIMEOUT, "HTTP request timed out");
        async_schedule_done(areq, WEBR_ERR_TIMEOUT, "HTTP request timed out");
        return;
    }

    /* 1. Parse and validate URL scheme */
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

    /* 3. DNS resolution + SSRF guard + DNS pinning */
    char          connect_ip[INET6_ADDRSTRLEN];
    uint16_t      connect_port  = 0;
    bool          proxy_abs_uri = false;
    bool          proxy_tunnel  = false;
    webr_status_t res_st        = WEBR_OK;
    char          err_buf[256];
    err_buf[0] = '\0';
    if (!resolve_hop_endpoint(client, &parsed, connect_ip, sizeof(connect_ip), &connect_port,
                              &proxy_abs_uri, &proxy_tunnel, &res_st,
                              err_buf, sizeof(err_buf))) {
        webr_url_free(&parsed);
        async_schedule_done(areq, res_st, err_buf[0] ? err_buf : "DNS resolution failed");
        return;
    }

    /* 4. Start non-blocking hop on client->loop */
    memset(&areq->hop, 0, sizeof(areq->hop));
    areq->hop.client           = client;
    areq->hop.async_req        = areq;
    areq->hop.current_url      = areq->current_url;
    areq->hop.redirect_count   = areq->redirect_count;
    areq->hop.follow_redirects = areq->follow_redirects;
    areq->hop.max_resp_bytes   = areq->max_resp_bytes;
    areq->hop.fd               = -1;

    bool started = hop_start(&areq->hop, &parsed, connect_ip, connect_port,
                             proxy_abs_uri, proxy_tunnel, areq->current_method,
                             areq->orig_method, areq->req_headers, areq->req_header_count,
                             areq->body, areq->body_len, areq->content_type,
                             areq->crossed_origin, areq->is_same_site, areq->send_cookies,
                             areq->is_top_level_nav);
    webr_url_free(&parsed);

    if (!started) {
        webr_status_t st = areq->hop.oom ? WEBR_ERR_OOM : WEBR_ERR_NETWORK;
        char          msg[256];
        (void)snprintf(msg, sizeof(msg), "%s",
                       areq->hop.err_msg[0] ? areq->hop.err_msg : "failed to start HTTP request");
        webr_err_set(client->err, st, msg);
        async_schedule_done(areq, st, msg);
        return;
    }
}

static void async_on_hop_done(webr_net_async_req_t *areq) {
    if (!areq || areq->finishing) {
        return;
    }
    webr_net_client_t *client = areq->client;

    if (webr_loop_is_cancelled(client->loop)) {
        webr_err_set(client->err, WEBR_ERR_CANCELLED, "HTTP request cancelled");
        async_schedule_done(areq, WEBR_ERR_CANCELLED, "HTTP request cancelled");
        return;
    }
    if (areq->hop.exceeded_limit) {
        char msg[256];
        (void)snprintf(msg, sizeof(msg), "response body exceeded max_resp_bytes (%zu)",
                       areq->max_resp_bytes);
        webr_err_set(client->err, WEBR_ERR_RESOURCE_LIMIT, msg);
        async_schedule_done(areq, WEBR_ERR_RESOURCE_LIMIT, msg);
        return;
    }
    if (areq->hop.oom) {
        webr_err_set(client->err, WEBR_ERR_OOM, "out of memory reading HTTP response");
        async_schedule_done(areq, WEBR_ERR_OOM, "out of memory reading HTTP response");
        return;
    }
    if (areq->hop.aborted_by_cb) {
        webr_err_set(client->err, WEBR_ERR_CANCELLED, "HTTP transfer aborted by callback");
        async_schedule_done(areq, WEBR_ERR_CANCELLED, "HTTP transfer aborted by callback");
        return;
    }
    if (areq->hop.result_status != WEBR_OK) {
        char msg[256];
        (void)snprintf(msg, sizeof(msg), "%s",
                       areq->hop.err_msg[0] ? areq->hop.err_msg : "HTTP transport error");
        webr_err_set(client->err, areq->hop.result_status, msg);
        async_schedule_done(areq, areq->hop.result_status, msg);
        return;
    }

    /* Handle redirects (301/302/303/307/308) */
    if (areq->follow_redirects && is_redirect_status(areq->hop.status_code) &&
        areq->hop.location) {
        if (areq->redirect_count >= WEBR_NET_MAX_REDIRECTS) {
            char msg[256];
            (void)snprintf(msg, sizeof(msg), "exceeded max redirects (%u)",
                           WEBR_NET_MAX_REDIRECTS);
            webr_err_set(client->err, WEBR_ERR_NETWORK, msg);
            async_schedule_done(areq, WEBR_ERR_NETWORK, msg);
            return;
        }

        webr_parsed_url_t next_u;
        if (!webr_url_parse(areq->hop.location, areq->current_url, &next_u)) {
            char msg[256];
            (void)snprintf(msg, sizeof(msg), "invalid redirect Location '%.180s'",
                           areq->hop.location);
            webr_err_set(client->err, WEBR_ERR_NETWORK, msg);
            async_schedule_done(areq, WEBR_ERR_NETWORK, msg);
            return;
        }

        bool same_orig = webr_url_same_origin(areq->current_url, next_u.href);
        if (!same_orig) {
            areq->crossed_origin = true;
            areq->is_same_site   = false;
        }

        bool drop_body = false;
        bool force_get = false;
        if (areq->hop.status_code == 303) {
            if (strcasecmp(areq->current_method, "HEAD") != 0) {
                force_get = true;
            }
            drop_body = true;
        } else if ((areq->hop.status_code == 301 || areq->hop.status_code == 302) &&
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
        hop_cleanup(&areq->hop);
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

    /* Final non-redirect response: populate areq->resp */
    webr_buf_t detached = { NULL, 0 };
    if (!webr_sbuf_detach(&areq->hop.body_buf, &detached)) {
        webr_err_set(client->err, WEBR_ERR_OOM, "out of memory detaching body");
        async_schedule_done(areq, WEBR_ERR_OOM, "out of memory detaching body");
        return;
    }

    areq->resp.status_code    = areq->hop.status_code;
    areq->resp.final_url      = areq->current_url;
    areq->current_url         = NULL;
    areq->resp.content_type   = areq->hop.content_type;
    areq->hop.content_type    = NULL;
    areq->resp.charset        = areq->hop.charset;
    areq->hop.charset         = NULL;
    areq->resp.headers        = areq->hop.headers;
    areq->resp.header_count   = areq->hop.header_count;
    areq->hop.headers         = NULL;
    areq->hop.header_count    = 0;
    areq->hop.header_cap      = 0;
    areq->resp.redirect_count = areq->redirect_count;
    areq->resp.body           = detached.data;
    areq->resp.body_len       = detached.len;

    hop_cleanup(&areq->hop);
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
    areq->hop.fd           = -1;

    const char *method   = (req->method && req->method[0] != '\0') ? req->method : "GET";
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
    hop_cleanup(&areq->hop);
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
