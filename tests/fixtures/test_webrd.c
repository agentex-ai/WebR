#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "../test_compat.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#  include <sys/wait.h>
#endif

/* ==========================================================================
 * Minimal Standalone C11 End-to-End Daemon Test Suite (webrd — M3/M4)
 * ========================================================================== */

static const char *g_webrd_bin    = NULL;
static int         g_tests_run    = 0;
static int         g_tests_failed = 0;
static int         g_cur_failed   = 0;

#define TEST_IO_TIMEOUT_MS 10000
#define TEST_MAX_HTTP_BUF  (64u * 1024u)
#define TEST_TOKEN         "webrd-e2e-secret-token-0123456789abcdef"

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "  FAIL %s:%d: expected true: %s\n", __FILE__, __LINE__, \
                    #cond);                                                          \
            g_cur_failed = 1;                                                        \
            goto cleanup;                                                            \
        }                                                                            \
    } while (0)

#define CHECK_EQ_INT(actual, expected)                                               \
    do {                                                                             \
        int _a = (int)(actual);                                                      \
        int _e = (int)(expected);                                                    \
        if (_a != _e) {                                                              \
            fprintf(stderr, "  FAIL %s:%d: %s (%d) != %s (%d)\n",                    \
                    __FILE__, __LINE__, #actual, _a, #expected, _e);                 \
            g_cur_failed = 1;                                                        \
            goto cleanup;                                                            \
        }                                                                            \
    } while (0)

#define RUN_TEST(fn)                                                                 \
    do {                                                                             \
        g_tests_run++;                                                               \
        g_cur_failed = 0;                                                            \
        fn();                                                                        \
        if (g_cur_failed) {                                                          \
            g_tests_failed++;                                                        \
            fprintf(stderr, "[FAIL] %s\n", #fn);                                     \
        } else {                                                                     \
            printf("[PASS] %s\n", #fn);                                              \
            fflush(stdout);                                                          \
        }                                                                            \
    } while (0)

/* ==========================================================================
 * Independent RFC 6455 SHA-1 + Base64 Verifier
 * ========================================================================== */

typedef struct sha1_ctx {
    uint32_t state[5];
    uint64_t count;
    uint8_t  block[64];
} sha1_ctx_t;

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
        uint32_t tmp = sha1_rotl(a, 5u) + f + e + k + w[i];
        e = d;
        d = c;
        c = sha1_rotl(b, 30u);
        b = a;
        a = tmp;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
}

static void sha1_init(sha1_ctx_t *ctx) {
    ctx->state[0] = 0x67452301u;
    ctx->state[1] = 0xEFCDAB89u;
    ctx->state[2] = 0x98BADCFEu;
    ctx->state[3] = 0x10325476u;
    ctx->state[4] = 0xC3D2E1F0u;
    ctx->count    = 0;
    memset(ctx->block, 0, sizeof(ctx->block));
}

static void sha1_update(sha1_ctx_t *ctx, const uint8_t *data, size_t len) {
    size_t idx = (size_t)(ctx->count & 63u);
    ctx->count += (uint64_t)len;
    for (size_t i = 0; i < len; i++) {
        ctx->block[idx++] = data[i];
        if (idx == 64u) {
            sha1_transform(ctx->state, ctx->block);
            idx = 0;
        }
    }
}

static void sha1_final(sha1_ctx_t *ctx, uint8_t digest[20]) {
    uint64_t bits = ctx->count * 8u;
    uint8_t  pad  = 0x80u;
    uint8_t  zero = 0u;
    sha1_update(ctx, &pad, 1u);
    while ((ctx->count & 63u) != 56u) {
        sha1_update(ctx, &zero, 1u);
    }
    uint8_t be_len[8];
    for (int i = 0; i < 8; i++) {
        be_len[i] = (uint8_t)((bits >> (56 - i * 8)) & 0xFFu);
    }
    sha1_update(ctx, be_len, 8u);
    for (size_t i = 0; i < 5u; i++) {
        digest[i * 4u]      = (uint8_t)((ctx->state[i] >> 24) & 0xFFu);
        digest[i * 4u + 1u] = (uint8_t)((ctx->state[i] >> 16) & 0xFFu);
        digest[i * 4u + 2u] = (uint8_t)((ctx->state[i] >> 8) & 0xFFu);
        digest[i * 4u + 3u] = (uint8_t)(ctx->state[i] & 0xFFu);
    }
}

static size_t base64_encode(const uint8_t *in, size_t len, char *out, size_t out_cap) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t need = ((len + 2u) / 3u) * 4u;
    if (out_cap < need + 1u) {
        return 0;
    }
    size_t j = 0;
    for (size_t i = 0; i < len; i += 3u) {
        uint32_t v = ((uint32_t)in[i]) << 16;
        if (i + 1u < len) {
            v |= ((uint32_t)in[i + 1u]) << 8;
        }
        if (i + 2u < len) {
            v |= (uint32_t)in[i + 2u];
        }
        out[j++] = tbl[(v >> 18) & 0x3Fu];
        out[j++] = tbl[(v >> 12) & 0x3Fu];
        out[j++] = (i + 1u < len) ? tbl[(v >> 6) & 0x3Fu] : '=';
        out[j++] = (i + 2u < len) ? tbl[v & 0x3Fu] : '=';
    }
    out[j] = '\0';
    return j;
}

static bool compute_expected_ws_accept(const char *client_key, char out_accept[64]) {
    static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    sha1_ctx_t        ctx;
    uint8_t           digest[20];
    sha1_init(&ctx);
    sha1_update(&ctx, (const uint8_t *)client_key, strlen(client_key));
    sha1_update(&ctx, (const uint8_t *)guid, sizeof(guid) - 1u);
    sha1_final(&ctx, digest);
    return base64_encode(digest, sizeof(digest), out_accept, 64u) > 0;
}

/* ==========================================================================
 * Socket & Process Helpers
 * ========================================================================== */

static uint16_t alloc_ephemeral_port(void) {
    uint16_t    port = 0;
    test_sock_t fd   = test_tcp_listen_loopback(&port);
    if (fd != TEST_INVALID_SOCK) {
        test_sock_close(fd);
    }
    return port;
}

static test_sock_t tcp_connect_loopback(uint16_t port) {
    return test_tcp_connect_loopback(port);
}

static bool sock_write_all(test_sock_t fd, const void *buf, size_t len) {
    const uint8_t *p    = (const uint8_t *)buf;
    size_t         sent = 0;
    while (sent < len) {
        ssize_t n = test_sock_send(fd, p + sent, len - sent);
        if (n < 0) {
            if (test_sock_last_intr()) {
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

static bool sock_read_exact(test_sock_t fd, uint8_t *buf, size_t len, int timeout_ms) {
    size_t got = 0;
    while (got < len) {
        int pr = test_sock_poll_read(fd, timeout_ms);
        if (pr <= 0) {
            if (pr < 0 && test_sock_last_intr()) {
                continue;
            }
            return false;
        }
        ssize_t n = test_sock_recv(fd, buf + got, len - got);
        if (n < 0) {
            if (test_sock_last_intr()) {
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

/* ==========================================================================
 * Minimal HTTP/1.1 Client & JSON Extraction Helpers
 * ========================================================================== */

typedef struct http_resp {
    int   status;
    char *raw;
    char *headers;
    char *body;
    size_t body_len;
} http_resp_t;

static void http_resp_free(http_resp_t *r) {
    if (!r) {
        return;
    }
    free(r->raw);
    memset(r, 0, sizeof(*r));
}

static bool extract_http_header(const char *headers, const char *name,
                                char *out, size_t out_cap) {
    out[0]      = '\0';
    size_t nlen = strlen(name);
    const char *p = headers;
    while (p && *p) {
        const char *eol = strstr(p, "\r\n");
        size_t      len = eol ? (size_t)(eol - p) : strlen(p);
        if (len == 0) {
            break;
        }
        if (len > nlen + 1u && strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *v = p + nlen + 1u;
            const char *end = p + len;
            while (v < end && (*v == ' ' || *v == '\t')) {
                v++;
            }
            while (end > v && (end[-1] == ' ' || end[-1] == '\t')) {
                end--;
            }
            size_t vlen = (size_t)(end - v);
            if (vlen >= out_cap) {
                vlen = out_cap - 1u;
            }
            memcpy(out, v, vlen);
            out[vlen] = '\0';
            return true;
        }
        if (!eol) {
            break;
        }
        p = eol + 2;
    }
    return false;
}

static bool http_request(uint16_t port, const char *method, const char *path,
                         const char *host_override, const char *bearer_token,
                         const char *body, http_resp_t *out) {
    memset(out, 0, sizeof(*out));
    test_sock_t fd = tcp_connect_loopback(port);
    if (fd == TEST_INVALID_SOCK) {
        return false;
    }

    char   req[2048];
    size_t blen = body ? strlen(body) : 0u;
    char   host_hdr[128];
    if (host_override) {
        (void)snprintf(host_hdr, sizeof(host_hdr), "%s", host_override);
    } else {
        (void)snprintf(host_hdr, sizeof(host_hdr), "127.0.0.1:%u", (unsigned)port);
    }

    int rlen = 0;
    if (bearer_token) {
        rlen = snprintf(req, sizeof(req),
                        "%s %s HTTP/1.1\r\n"
                        "Host: %s\r\n"
                        "Authorization: Bearer %s\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        method, path, host_hdr, bearer_token, blen);
    } else {
        rlen = snprintf(req, sizeof(req),
                        "%s %s HTTP/1.1\r\n"
                        "Host: %s\r\n"
                        "Content-Type: application/json\r\n"
                        "Content-Length: %zu\r\n"
                        "Connection: close\r\n"
                        "\r\n",
                        method, path, host_hdr, blen);
    }
    if (rlen <= 0 || (size_t)rlen >= sizeof(req)) {
        test_sock_close(fd);
        return false;
    }

    if (!sock_write_all(fd, req, (size_t)rlen) ||
        (blen > 0 && !sock_write_all(fd, body, blen))) {
        test_sock_close(fd);
        return false;
    }

    size_t cap = 4096u;
    size_t len = 0;
    char  *buf = (char *)malloc(cap);
    if (!buf) {
        test_sock_close(fd);
        return false;
    }

    for (;;) {
        if (len + 1u >= cap) {
            if (cap >= TEST_MAX_HTTP_BUF) {
                break;
            }
            size_t new_cap = cap * 2u;
            if (new_cap > TEST_MAX_HTTP_BUF) {
                new_cap = TEST_MAX_HTTP_BUF;
            }
            char *grown = (char *)realloc(buf, new_cap);
            if (!grown) {
                free(buf);
                test_sock_close(fd);
                return false;
            }
            buf = grown;
            cap = new_cap;
        }
        int pr = test_sock_poll_read(fd, TEST_IO_TIMEOUT_MS);
        if (pr <= 0) {
            if (pr < 0 && test_sock_last_intr()) {
                continue;
            }
            free(buf);
            test_sock_close(fd);
            return false;
        }
        ssize_t n = test_sock_recv(fd, buf + len, cap - len - 1u);
        if (n < 0) {
            if (test_sock_last_intr()) {
                continue;
            }
            free(buf);
            test_sock_close(fd);
            return false;
        }
        if (n == 0) {
            break;
        }
        len += (size_t)n;
    }
    test_sock_close(fd);
    buf[len] = '\0';

    char *sep = strstr(buf, "\r\n\r\n");
    if (!sep) {
        free(buf);
        return false;
    }
    *sep = '\0';

    int status = 0;
    if (sscanf(buf, "HTTP/%*s %d", &status) != 1) {
        free(buf);
        return false;
    }

    out->status   = status;
    out->raw      = buf;
    out->headers  = buf;
    out->body     = sep + 4;
    out->body_len = len - (size_t)((sep + 4) - buf);
    return true;
}

static bool json_extract_string(const char *json, const char *key, char *out, size_t out_cap) {
    if (!json || !key || !out || out_cap == 0) {
        return false;
    }
    out[0] = '\0';
    char pat[128];
    int  plen = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (plen <= 0 || (size_t)plen >= sizeof(pat)) {
        return false;
    }
    const char *p = strstr(json, pat);
    if (!p) {
        return false;
    }
    p += plen;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (*p != ':') {
        return false;
    }
    p++;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (*p != '"') {
        return false;
    }
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1u < out_cap) {
        if (*p == '\\' && p[1] != '\0') {
            p++;
        }
        out[i++] = *p++;
    }
    out[i] = '\0';
    return *p == '"' && i > 0;
}

/* ==========================================================================
 * RFC 6455 Client WebSocket Handshake & Masked Framing
 * ========================================================================== */

static bool read_http_header_block(test_sock_t fd, char *buf, size_t cap, int *out_status) {
    size_t len = 0;
    while (len + 1u < cap) {
        uint8_t ch = 0;
        if (!sock_read_exact(fd, &ch, 1u, TEST_IO_TIMEOUT_MS)) {
            return false;
        }
        buf[len++] = (char)ch;
        buf[len]   = '\0';
        if (len >= 4u && memcmp(buf + len - 4u, "\r\n\r\n", 4u) == 0) {
            int st = 0;
            if (sscanf(buf, "HTTP/%*s %d", &st) != 1) {
                return false;
            }
            if (out_status) {
                *out_status = st;
            }
            return true;
        }
    }
    return false;
}

static bool ws_send_masked_frame(test_sock_t fd, uint8_t opcode, const uint8_t *payload,
                                 size_t len, const uint8_t mask_key[4]) {
    uint8_t hdr[14];
    size_t  hlen = 0;

    hdr[0] = (uint8_t)(0x80u | (opcode & 0x0Fu));
    if (len < 126u) {
        hdr[1] = (uint8_t)(0x80u | (uint8_t)len);
        hlen   = 2u;
    } else if (len <= 0xFFFFu) {
        hdr[1] = (uint8_t)(0x80u | 126u);
        hdr[2] = (uint8_t)((len >> 8) & 0xFFu);
        hdr[3] = (uint8_t)(len & 0xFFu);
        hlen   = 4u;
    } else {
        hdr[1] = (uint8_t)(0x80u | 127u);
        for (int i = 0; i < 8; i++) {
            hdr[2 + i] = (uint8_t)(((uint64_t)len >> (56 - i * 8)) & 0xFFu);
        }
        hlen = 10u;
    }
    memcpy(hdr + hlen, mask_key, 4u);
    hlen += 4u;

    if (!sock_write_all(fd, hdr, hlen)) {
        return false;
    }
    if (len == 0) {
        return true;
    }

    uint8_t *masked = (uint8_t *)malloc(len);
    if (!masked) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        masked[i] = (uint8_t)(payload[i] ^ mask_key[i & 3u]);
    }
    bool ok = sock_write_all(fd, masked, len);
    free(masked);
    return ok;
}

static bool ws_recv_frame(test_sock_t fd, uint8_t *out_opcode, uint8_t *buf, size_t cap, size_t *out_len) {
    uint8_t hdr[2];
    if (!sock_read_exact(fd, hdr, 2u, TEST_IO_TIMEOUT_MS)) {
        return false;
    }
    uint8_t  opcode = (uint8_t)(hdr[0] & 0x0Fu);
    bool     masked = (hdr[1] & 0x80u) != 0;
    uint64_t plen   = (uint64_t)(hdr[1] & 0x7Fu);

    if (plen == 126u) {
        uint8_t ext[2];
        if (!sock_read_exact(fd, ext, 2u, TEST_IO_TIMEOUT_MS)) {
            return false;
        }
        plen = ((uint64_t)ext[0] << 8) | (uint64_t)ext[1];
    } else if (plen == 127u) {
        uint8_t ext[8];
        if (!sock_read_exact(fd, ext, 8u, TEST_IO_TIMEOUT_MS)) {
            return false;
        }
        plen = 0;
        for (int i = 0; i < 8; i++) {
            plen = (plen << 8) | (uint64_t)ext[i];
        }
    }

    uint8_t mask[4] = { 0, 0, 0, 0 };
    if (masked && !sock_read_exact(fd, mask, 4u, TEST_IO_TIMEOUT_MS)) {
        return false;
    }
    if (plen + 1u > cap) {
        return false;
    }
    if (plen > 0) {
        if (!sock_read_exact(fd, buf, (size_t)plen, TEST_IO_TIMEOUT_MS)) {
            return false;
        }
        if (masked) {
            for (size_t i = 0; i < (size_t)plen; i++) {
                buf[i] ^= mask[i & 3u];
            }
        }
    }
    buf[plen] = '\0';
    if (out_opcode) {
        *out_opcode = opcode;
    }
    if (out_len) {
        *out_len = (size_t)plen;
    }
    return true;
}

/* ==========================================================================
 * Daemon Spawn / Health Wait / Graceful SIGTERM Shutdown
 * ========================================================================== */

typedef struct daemon_proc {
#if defined(_WIN32)
    HANDLE   hproc;
    DWORD    pid;
#else
    pid_t    pid;
#endif
    uint16_t port;
} daemon_proc_t;

static void daemon_proc_init(daemon_proc_t *dp) {
    memset(dp, 0, sizeof(*dp));
#if !defined(_WIN32)
    dp->pid = -1;
#endif
}

static bool daemon_start(daemon_proc_t *dp, const char *isolation, const char *token) {
    daemon_proc_init(dp);
    dp->port = alloc_ephemeral_port();
    if (dp->port == 0) {
        return false;
    }

    char listen_arg[64];
    (void)snprintf(listen_arg, sizeof(listen_arg), "127.0.0.1:%u", (unsigned)dp->port);

#if defined(_WIN32)
    char cmdline[1024];
    (void)snprintf(cmdline, sizeof(cmdline),
                   "\"%s\" --listen %s --token %s --isolation %s --block-private-ips=0",
                   g_webrd_bin, listen_arg, token, isolation);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    if (!CreateProcessA(NULL, cmdline, NULL, NULL, FALSE,
                        CREATE_NEW_PROCESS_GROUP, NULL, NULL, &si, &pi)) {
        fprintf(stderr, "CreateProcessA(%s) failed: err=%lu\n",
                g_webrd_bin, (unsigned long)GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    dp->hproc = pi.hProcess;
    dp->pid   = pi.dwProcessId;
#else
    pid_t pid = fork();
    if (pid < 0) {
        return false;
    }
    if (pid == 0) {
        char *argv_exec[10];
        int   argc_exec = 0;
        argv_exec[argc_exec++] = (char *)(uintptr_t)g_webrd_bin;
        argv_exec[argc_exec++] = "--listen";
        argv_exec[argc_exec++] = listen_arg;
        argv_exec[argc_exec++] = "--token";
        argv_exec[argc_exec++] = (char *)(uintptr_t)token;
        argv_exec[argc_exec++] = "--isolation";
        argv_exec[argc_exec++] = (char *)(uintptr_t)isolation;
        argv_exec[argc_exec++] = "--block-private-ips=0";
        argv_exec[argc_exec]   = NULL;

        execv(g_webrd_bin, argv_exec);
        fprintf(stderr, "execv(%s) failed: %s\n", g_webrd_bin, strerror(errno));
        _exit(127);
    }
    dp->pid = pid;
#endif

    /* Wait up to 8 seconds for /v1/health to return 200 OK */
    for (int attempt = 0; attempt < 400; attempt++) {
#if defined(_WIN32)
        if (WaitForSingleObject(dp->hproc, 0) != WAIT_TIMEOUT) {
            DWORD code = 0;
            (void)GetExitCodeProcess(dp->hproc, &code);
            fprintf(stderr, "webrd exited prematurely (code=%lu)\n", (unsigned long)code);
            CloseHandle(dp->hproc);
            dp->hproc = NULL;
            dp->pid   = 0;
            return false;
        }
#else
        int   st = 0;
        pid_t w  = waitpid(dp->pid, &st, WNOHANG);
        if (w == dp->pid) {
            fprintf(stderr, "webrd exited prematurely (status=0x%x)\n", st);
            dp->pid = -1;
            return false;
        }
#endif
        http_resp_t resp;
        if (http_request(dp->port, "GET", "/v1/health", NULL, NULL, NULL, &resp)) {
            bool ok = (resp.status == 200);
            http_resp_free(&resp);
            if (ok) {
                return true;
            }
        }
        test_sleep_ms(20u);
    }
    return false;
}

static bool daemon_stop(daemon_proc_t *dp, bool require_clean_zero) {
#if defined(_WIN32)
    (void)require_clean_zero;
    if (!dp || !dp->hproc) {
        return true;
    }
    HANDLE h = dp->hproc;
    DWORD  p = dp->pid;
    dp->hproc = NULL;
    dp->pid   = 0;
    (void)GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, p);
    if (WaitForSingleObject(h, 1500) != WAIT_OBJECT_0) {
        (void)TerminateProcess(h, 0);
        (void)WaitForSingleObject(h, 3000);
    }
    CloseHandle(h);
    return true;
#else
    if (!dp || dp->pid <= 0) {
        return true;
    }
    pid_t pid = dp->pid;
    dp->pid   = -1;

    (void)kill(pid, SIGTERM);
    int  status = 0;
    bool reaped = false;
    for (int i = 0; i < 400; i++) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            reaped = true;
            break;
        }
        test_sleep_ms(20u);
    }
    if (!reaped) {
        (void)kill(pid, SIGKILL);
        (void)waitpid(pid, &status, 0);
        fprintf(stderr, "webrd pid %ld did not stop on SIGTERM; killed\n", (long)pid);
        return false;
    }
    if (!require_clean_zero) {
        return true;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "webrd pid %ld exited abnormally: status=0x%x\n", (long)pid, status);
        return false;
    }
    return true;
#endif
}

/* ==========================================================================
 * Test 1: HTTP/1.1 REST API (thread isolation)
 * ========================================================================== */

static void test_http_rest_lifecycle(void) {
    daemon_proc_t dp;
    daemon_proc_init(&dp);
    http_resp_t resp;
    memset(&resp, 0, sizeof(resp));

    CHECK(daemon_start(&dp, "thread", TEST_TOKEN));

    /* 1. GET /v1/health (exempt from Bearer auth) */
    CHECK(http_request(dp.port, "GET", "/v1/health", NULL, NULL, NULL, &resp));
    CHECK_EQ_INT(resp.status, 200);
    CHECK(strstr(resp.body, "\"ok\":true") != NULL);
    CHECK(strstr(resp.body, "\"isolation\":\"thread\"") != NULL);
    CHECK(strstr(resp.body, "\"sessions\":0") != NULL);
    http_resp_free(&resp);

    /* 2. DNS Rebinding protection: external Host header rejected with 403 */
    CHECK(http_request(dp.port, "GET", "/v1/health", "evil.example.com", NULL, NULL, &resp));
    CHECK_EQ_INT(resp.status, 403);
    http_resp_free(&resp);

    /* 3. Unauthorized 401: missing token & wrong token */
    CHECK(http_request(dp.port, "POST", "/v1/sessions", NULL, NULL, "{}", &resp));
    CHECK_EQ_INT(resp.status, 401);
    http_resp_free(&resp);

    CHECK(http_request(dp.port, "POST", "/v1/sessions", NULL, "wrong-token", "{}", &resp));
    CHECK_EQ_INT(resp.status, 401);
    http_resp_free(&resp);

    /* 4. POST /v1/sessions */
    CHECK(http_request(dp.port, "POST", "/v1/sessions", NULL, TEST_TOKEN, "{}", &resp));
    CHECK_EQ_INT(resp.status, 200);
    char sid[64];
    CHECK(json_extract_string(resp.body, "session_id", sid, sizeof(sid)));
    http_resp_free(&resp);

    /* 5. POST /v1/sessions/{sid}/pages */
    char path[256];
    (void)snprintf(path, sizeof(path), "/v1/sessions/%s/pages", sid);
    CHECK(http_request(dp.port, "POST", path, NULL, TEST_TOKEN, "{}", &resp));
    CHECK_EQ_INT(resp.status, 200);
    char pid[64];
    CHECK(json_extract_string(resp.body, "page_id", pid, sizeof(pid)));
    http_resp_free(&resp);

    /* 6. POST /v1/pages/{pid}/eval */
    (void)snprintf(path, sizeof(path), "/v1/pages/%s/eval", pid);
    CHECK(http_request(dp.port, "POST", path, NULL, TEST_TOKEN,
                       "{\"script\":\"21 * 2\"}", &resp));
    CHECK_EQ_INT(resp.status, 200);
    CHECK(strcmp(resp.body, "42") == 0);
    http_resp_free(&resp);

    /* 7. GET /v1/sessions/{sid}/state */
    (void)snprintf(path, sizeof(path), "/v1/sessions/%s/state", sid);
    CHECK(http_request(dp.port, "GET", path, NULL, TEST_TOKEN, NULL, &resp));
    CHECK_EQ_INT(resp.status, 200);
    CHECK(strstr(resp.body, "\"cookies\"") != NULL);
    CHECK(strstr(resp.body, "\"localStorage\"") != NULL);
    http_resp_free(&resp);

    /* 8. Verify health reflects active session + page */
    CHECK(http_request(dp.port, "GET", "/v1/health", NULL, NULL, NULL, &resp));
    CHECK_EQ_INT(resp.status, 200);
    CHECK(strstr(resp.body, "\"sessions\":1") != NULL);
    CHECK(strstr(resp.body, "\"pages\":1") != NULL);
    http_resp_free(&resp);

    /* 9. DELETE /v1/pages/{pid} & DELETE /v1/sessions/{sid} */
    (void)snprintf(path, sizeof(path), "/v1/pages/%s", pid);
    CHECK(http_request(dp.port, "DELETE", path, NULL, TEST_TOKEN, NULL, &resp));
    CHECK_EQ_INT(resp.status, 200);
    CHECK(strstr(resp.body, "\"ok\":true") != NULL);
    http_resp_free(&resp);

    (void)snprintf(path, sizeof(path), "/v1/sessions/%s", sid);
    CHECK(http_request(dp.port, "DELETE", path, NULL, TEST_TOKEN, NULL, &resp));
    CHECK_EQ_INT(resp.status, 200);
    CHECK(strstr(resp.body, "\"ok\":true") != NULL);
    http_resp_free(&resp);

    CHECK(http_request(dp.port, "GET", "/v1/health", NULL, NULL, NULL, &resp));
    CHECK_EQ_INT(resp.status, 200);
    CHECK(strstr(resp.body, "\"sessions\":0") != NULL);
    CHECK(strstr(resp.body, "\"pages\":0") != NULL);
    http_resp_free(&resp);

    CHECK(daemon_stop(&dp, true));

cleanup:
    http_resp_free(&resp);
    (void)daemon_stop(&dp, false);
}

/* ==========================================================================
 * Test 2: RFC 6455 WebSocket JSON-RPC 2.0 + CSWSH Protection
 * ========================================================================== */

static void test_ws_jsonrpc_and_cswsh(void) {
    daemon_proc_t dp;
    daemon_proc_init(&dp);
    test_sock_t ws_fd = TEST_INVALID_SOCK;

    CHECK(daemon_start(&dp, "thread", TEST_TOKEN));

    static const char ws_key[] = "dGhlIHNhbXBsZSBub25jZQ==";
    char              expected_accept[64];
    CHECK(compute_expected_ws_accept(ws_key, expected_accept));
    CHECK(strcmp(expected_accept, "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=") == 0);

    /* (a) CSWSH protection: evil Origin MUST be rejected with 403 */
    ws_fd = tcp_connect_loopback(dp.port);
    CHECK(ws_fd != TEST_INVALID_SOCK);
    {
        char req[1024];
        int  rlen = snprintf(req, sizeof(req),
                             "GET /v1/ws HTTP/1.1\r\n"
                             "Host: 127.0.0.1:%u\r\n"
                             "Authorization: Bearer %s\r\n"
                             "Origin: https://evil.example.com\r\n"
                             "Upgrade: websocket\r\n"
                             "Connection: Upgrade\r\n"
                             "Sec-WebSocket-Key: %s\r\n"
                             "Sec-WebSocket-Version: 13\r\n"
                             "\r\n",
                             (unsigned)dp.port, TEST_TOKEN, ws_key);
        CHECK(rlen > 0 && (size_t)rlen < sizeof(req));
        CHECK(sock_write_all(ws_fd, req, (size_t)rlen));

        char hdrs[2048];
        int  status = 0;
        CHECK(read_http_header_block(ws_fd, hdrs, sizeof(hdrs), &status));
        CHECK_EQ_INT(status, 403);
    }
    test_sock_close(ws_fd);
    ws_fd = TEST_INVALID_SOCK;

    /* (b) Valid RFC 6455 Upgrade handshake */
    ws_fd = tcp_connect_loopback(dp.port);
    CHECK(ws_fd != TEST_INVALID_SOCK);
    {
        char req[1024];
        int  rlen = snprintf(req, sizeof(req),
                             "GET /v1/ws HTTP/1.1\r\n"
                             "Host: 127.0.0.1:%u\r\n"
                             "Authorization: Bearer %s\r\n"
                             "Upgrade: websocket\r\n"
                             "Connection: Upgrade\r\n"
                             "Sec-WebSocket-Key: %s\r\n"
                             "Sec-WebSocket-Version: 13\r\n"
                             "\r\n",
                             (unsigned)dp.port, TEST_TOKEN, ws_key);
        CHECK(rlen > 0 && (size_t)rlen < sizeof(req));
        CHECK(sock_write_all(ws_fd, req, (size_t)rlen));

        char hdrs[2048];
        int  status = 0;
        CHECK(read_http_header_block(ws_fd, hdrs, sizeof(hdrs), &status));
        CHECK_EQ_INT(status, 101);

        char got_accept[128];
        CHECK(extract_http_header(hdrs, "Sec-WebSocket-Accept", got_accept, sizeof(got_accept)));
        CHECK(strcmp(got_accept, expected_accept) == 0);
    }

    static const uint8_t mask1[4] = { 0x37u, 0xFAu, 0x21u, 0x3Du };
    static const uint8_t mask2[4] = { 0xA5u, 0x5Au, 0xF0u, 0x0Fu };
    uint8_t              rx_buf[8192];
    uint8_t              rx_op  = 0;
    size_t               rx_len = 0;

    /* 1. session.create */
    {
        static const char msg[] =
            "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"session.create\",\"params\":{}}";
        CHECK(ws_send_masked_frame(ws_fd, 0x1u, (const uint8_t *)msg, sizeof(msg) - 1u, mask1));
        CHECK(ws_recv_frame(ws_fd, &rx_op, rx_buf, sizeof(rx_buf), &rx_len));
        CHECK_EQ_INT(rx_op, 0x1);
        CHECK(strstr((const char *)rx_buf, "\"id\":1") != NULL);
    }
    char sid[64];
    CHECK(json_extract_string((const char *)rx_buf, "session_id", sid, sizeof(sid)));

    /* 2. page.create */
    {
        char msg[256];
        int  mlen = snprintf(msg, sizeof(msg),
                             "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"page.create\","
                             "\"params\":{\"session_id\":\"%s\"}}",
                             sid);
        CHECK(mlen > 0 && (size_t)mlen < sizeof(msg));
        CHECK(ws_send_masked_frame(ws_fd, 0x1u, (const uint8_t *)msg, (size_t)mlen, mask2));
        CHECK(ws_recv_frame(ws_fd, &rx_op, rx_buf, sizeof(rx_buf), &rx_len));
        CHECK_EQ_INT(rx_op, 0x1);
        CHECK(strstr((const char *)rx_buf, "\"id\":2") != NULL);
    }
    char pid[64];
    CHECK(json_extract_string((const char *)rx_buf, "page_id", pid, sizeof(pid)));

    /* 3. page.eval ("21 * 2" -> 42) */
    {
        char msg[256];
        int  mlen = snprintf(msg, sizeof(msg),
                             "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"page.eval\","
                             "\"params\":{\"page_id\":\"%s\",\"script\":\"21 * 2\"}}",
                             pid);
        CHECK(mlen > 0 && (size_t)mlen < sizeof(msg));
        CHECK(ws_send_masked_frame(ws_fd, 0x1u, (const uint8_t *)msg, (size_t)mlen, mask1));
        CHECK(ws_recv_frame(ws_fd, &rx_op, rx_buf, sizeof(rx_buf), &rx_len));
        CHECK_EQ_INT(rx_op, 0x1);
        CHECK(strstr((const char *)rx_buf, "\"id\":3") != NULL);
        CHECK(strstr((const char *)rx_buf, "\"result\":42") != NULL);
    }

    /* 4. Invalid method -> JSON-RPC -32601 */
    {
        static const char msg[] =
            "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"nonexistent.method\",\"params\":{}}";
        CHECK(ws_send_masked_frame(ws_fd, 0x1u, (const uint8_t *)msg, sizeof(msg) - 1u, mask2));
        CHECK(ws_recv_frame(ws_fd, &rx_op, rx_buf, sizeof(rx_buf), &rx_len));
        CHECK_EQ_INT(rx_op, 0x1);
        CHECK(strstr((const char *)rx_buf, "\"id\":4") != NULL);
        CHECK(strstr((const char *)rx_buf, "-32601") != NULL);
    }

    /* 5. Ping -> Pong frame verification */
    {
        static const char ping_payload[] = "webr-ping";
        CHECK(ws_send_masked_frame(ws_fd, 0x9u, (const uint8_t *)ping_payload,
                                   sizeof(ping_payload) - 1u, mask1));
        CHECK(ws_recv_frame(ws_fd, &rx_op, rx_buf, sizeof(rx_buf), &rx_len));
        CHECK_EQ_INT(rx_op, 0xA);
        CHECK(rx_len == sizeof(ping_payload) - 1u);
        CHECK(memcmp(rx_buf, ping_payload, rx_len) == 0);
    }

    /* 6. page.destroy */
    {
        char msg[256];
        int  mlen = snprintf(msg, sizeof(msg),
                             "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"page.destroy\","
                             "\"params\":{\"page_id\":\"%s\"}}",
                             pid);
        CHECK(mlen > 0 && (size_t)mlen < sizeof(msg));
        CHECK(ws_send_masked_frame(ws_fd, 0x1u, (const uint8_t *)msg, (size_t)mlen, mask2));
        CHECK(ws_recv_frame(ws_fd, &rx_op, rx_buf, sizeof(rx_buf), &rx_len));
        CHECK_EQ_INT(rx_op, 0x1);
        CHECK(strstr((const char *)rx_buf, "\"id\":5") != NULL);
        CHECK(strstr((const char *)rx_buf, "\"ok\":true") != NULL);
    }

    /* 7. session.destroy */
    {
        char msg[256];
        int  mlen = snprintf(msg, sizeof(msg),
                             "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"session.destroy\","
                             "\"params\":{\"session_id\":\"%s\"}}",
                             sid);
        CHECK(mlen > 0 && (size_t)mlen < sizeof(msg));
        CHECK(ws_send_masked_frame(ws_fd, 0x1u, (const uint8_t *)msg, (size_t)mlen, mask1));
        CHECK(ws_recv_frame(ws_fd, &rx_op, rx_buf, sizeof(rx_buf), &rx_len));
        CHECK_EQ_INT(rx_op, 0x1);
        CHECK(strstr((const char *)rx_buf, "\"id\":6") != NULL);
        CHECK(strstr((const char *)rx_buf, "\"ok\":true") != NULL);
    }

    /* 8. Close frame handshake */
    {
        static const uint8_t close_code[2] = { 0x03u, 0xE8u }; /* 1000 Normal Closure */
        CHECK(ws_send_masked_frame(ws_fd, 0x8u, close_code, sizeof(close_code), mask2));
        CHECK(ws_recv_frame(ws_fd, &rx_op, rx_buf, sizeof(rx_buf), &rx_len));
        CHECK_EQ_INT(rx_op, 0x8);
    }
    test_sock_close(ws_fd);
    ws_fd = TEST_INVALID_SOCK;

    CHECK(daemon_stop(&dp, true));

cleanup:
    if (ws_fd != TEST_INVALID_SOCK) {
        test_sock_close(ws_fd);
    }
    (void)daemon_stop(&dp, false);
}

/* ==========================================================================
 * Test 3: --isolation external (AIOS Passthrough Mode)
 * ========================================================================== */

static void test_isolation_external(void) {
    daemon_proc_t dp;
    daemon_proc_init(&dp);
    http_resp_t resp;
    memset(&resp, 0, sizeof(resp));

    CHECK(daemon_start(&dp, "external", TEST_TOKEN));

    CHECK(http_request(dp.port, "GET", "/v1/health", NULL, NULL, NULL, &resp));
    CHECK_EQ_INT(resp.status, 200);
    CHECK(strstr(resp.body, "\"ok\":true") != NULL);
    CHECK(strstr(resp.body, "\"isolation\":\"external\"") != NULL);
    http_resp_free(&resp);

    CHECK(daemon_stop(&dp, true));

cleanup:
    http_resp_free(&resp);
    (void)daemon_stop(&dp, false);
}

/* ==========================================================================
 * Test 4: --isolation process (Fork Worker Isolation Mode)
 * ========================================================================== */

static void test_isolation_process(void) {
    daemon_proc_t dp;
    daemon_proc_init(&dp);
    http_resp_t resp;
    memset(&resp, 0, sizeof(resp));

    CHECK(daemon_start(&dp, "process", TEST_TOKEN));

    CHECK(http_request(dp.port, "GET", "/v1/health", NULL, NULL, NULL, &resp));
    CHECK_EQ_INT(resp.status, 200);
    CHECK(strstr(resp.body, "\"ok\":true") != NULL);
    CHECK(strstr(resp.body, "\"isolation\":\"process\"") != NULL);
    http_resp_free(&resp);

    /* Session create -> page create -> eval -> cleanup inside forked worker */
    CHECK(http_request(dp.port, "POST", "/v1/sessions", NULL, TEST_TOKEN, "{}", &resp));
    CHECK_EQ_INT(resp.status, 200);
    char sid[64];
    CHECK(json_extract_string(resp.body, "session_id", sid, sizeof(sid)));
    http_resp_free(&resp);

    char path[256];
    (void)snprintf(path, sizeof(path), "/v1/sessions/%s/pages", sid);
    CHECK(http_request(dp.port, "POST", path, NULL, TEST_TOKEN, "{}", &resp));
    CHECK_EQ_INT(resp.status, 200);
    char pid[64];
    CHECK(json_extract_string(resp.body, "page_id", pid, sizeof(pid)));
    http_resp_free(&resp);

    (void)snprintf(path, sizeof(path), "/v1/pages/%s/eval", pid);
    CHECK(http_request(dp.port, "POST", path, NULL, TEST_TOKEN,
                       "{\"script\":\"21 * 2\"}", &resp));
    CHECK_EQ_INT(resp.status, 200);
    CHECK(strcmp(resp.body, "42") == 0);
    http_resp_free(&resp);

    (void)snprintf(path, sizeof(path), "/v1/pages/%s", pid);
    CHECK(http_request(dp.port, "DELETE", path, NULL, TEST_TOKEN, NULL, &resp));
    CHECK_EQ_INT(resp.status, 200);
    http_resp_free(&resp);

    (void)snprintf(path, sizeof(path), "/v1/sessions/%s", sid);
    CHECK(http_request(dp.port, "DELETE", path, NULL, TEST_TOKEN, NULL, &resp));
    CHECK_EQ_INT(resp.status, 200);
    http_resp_free(&resp);

    CHECK(daemon_stop(&dp, true));

cleanup:
    http_resp_free(&resp);
    (void)daemon_stop(&dp, false);
}

int main(int argc, char **argv) {
#if !defined(_WIN32)
    signal(SIGPIPE, SIG_IGN);
#endif
    test_net_init();

    if (argc >= 2 && argv[1] && argv[1][0] != '\0') {
        g_webrd_bin = argv[1];
    } else {
        g_webrd_bin = getenv("WEBRD_BIN");
    }
    if (!g_webrd_bin || g_webrd_bin[0] == '\0') {
        fprintf(stderr, "Usage: %s <path-to-webrd>  (or set WEBRD_BIN)\n", argv[0]);
        return 2;
    }

    printf("=== WebR Daemon E2E Tests (webrd=%s) ===\n", g_webrd_bin);
    RUN_TEST(test_http_rest_lifecycle);
    RUN_TEST(test_ws_jsonrpc_and_cswsh);
    RUN_TEST(test_isolation_external);
    RUN_TEST(test_isolation_process);
    printf("=== Results: %d run, %d failed ===\n", g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
