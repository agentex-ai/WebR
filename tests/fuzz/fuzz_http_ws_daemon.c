#include "webr/webr.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool fuzz_deny_all_urls(void *ud, const char *url, const char *resolved_ip, const char *method) {
    (void)ud;
    (void)url;
    (void)resolved_ip;
    (void)method;
    return false;
}

/* Locate HTTP/1.1 header-body delimiter "\r\n\r\n" inside arbitrary bytes. */
static const uint8_t *find_http_body(const uint8_t *data, size_t size, size_t *out_len) {
    *out_len = 0;
    if (!data || size < 4u) {
        return NULL;
    }
    for (size_t i = 0; i + 4u <= size; i++) {
        if (data[i] == '\r' && data[i + 1u] == '\n' &&
            data[i + 2u] == '\r' && data[i + 3u] == '\n') {
            *out_len = size - (i + 4u);
            return data + i + 4u;
        }
    }
    return NULL;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!data && size > 0) {
        return 0;
    }
    if (size > 131072u) {
        return 0;
    }

    webr_host_hooks_t hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.struct_size      = (uint32_t)sizeof(hooks);
    hooks.policy_check_url = fuzz_deny_all_urls;

    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);
    cfg.block_private_ips     = true;
    cfg.default_doc_mem_limit = 8u * 1024u * 1024u;
    cfg.default_timeout_ms    = 500u;
    cfg.host_hooks            = &hooks;

    webr_engine_t  *engine  = NULL;
    webr_session_t *session = NULL;
    webr_page_t    *page    = NULL;

    if (webr_engine_create(&cfg, &engine) != WEBR_OK) {
        return 0;
    }
    if (webr_session_create(engine, &session) != WEBR_OK) {
        webr_engine_destroy(engine);
        return 0;
    }
    if (webr_page_create(session, &page) != WEBR_OK) {
        webr_session_destroy(session);
        webr_engine_destroy(engine);
        return 0;
    }

    const char *raw = data ? (const char *)data : "";

    /* 1. Feed raw input directly into session state import & identity grant parsers */
    (void)webr_session_import_state(session, raw, size);
    (void)webr_session_add_identity_grant(session, raw, size);

    /* 2. If HTTP-framed ("\r\n\r\n"), also feed extracted body payload */
    size_t         body_len = 0;
    const uint8_t *body     = find_http_body(data, size, &body_len);
    if (body && body_len > 0) {
        (void)webr_session_import_state(session, (const char *)body, body_len);
        (void)webr_session_add_identity_grant(session, (const char *)body, body_len);
    }

    /* 3. Exercise URL canonicalization & tool call argument handling from daemon-like inputs */
    char url_buf[257];
    size_t ulen = (size < 256u) ? size : 256u;
    if (ulen > 0 && data) {
        memcpy(url_buf, data, ulen);
    }
    url_buf[ulen] = '\0';
    (void)webr_page_load_html(page, "<html><body>daemon-fuzz</body></html>", 37u, url_buf);

    webr_buf_t tool_res = { NULL, 0 };
    (void)webr_page_call_tool(page, url_buf, raw, size, false, &tool_res);
    webr_buf_free(&tool_res);

    /* 4. Verify state & handoff serialization remain clean after malformed imports/grants */
    webr_buf_t exported = { NULL, 0 };
    if (webr_session_export_state(session, false, &exported) == WEBR_OK) {
        webr_buf_free(&exported);
    }
    if (webr_session_export_state(session, true, &exported) == WEBR_OK) {
        webr_buf_free(&exported);
    }
    if (webr_page_export_handoff(page, false, &exported) == WEBR_OK) {
        webr_buf_free(&exported);
    }
    if (webr_page_export_handoff(page, true, &exported) == WEBR_OK) {
        webr_buf_free(&exported);
    }

    (void)webr_session_last_error(session);

    webr_page_destroy(page);
    webr_session_destroy(session);
    webr_engine_destroy(engine);
    return 0;
}

#ifdef WEBR_FUZZ_STANDALONE

static uint32_t fuzz_xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static void run_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return;
    }
    long sz = ftell(fp);
    if (sz < 0 || sz > 131072L) {
        fclose(fp);
        return;
    }
    rewind(fp);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1u);
    if (buf) {
        size_t n = fread(buf, 1u, (size_t)sz, fp);
        LLVMFuzzerTestOneInput(buf, n);
        free(buf);
    }
    fclose(fp);
}

int main(int argc, char **argv) {
    static const char *const k_seeds[] = {
        "",
        "{}",
        "{\"version\":1,\"cookies\":[],\"localStorage\":{}}",
        "{\"version\":2,\"cookies\":[]}",
        "{\"version\":\"1\",\"cookies\":\"not-an-array\"}",
        "{\"version\":1,\"cookies\":[{\"name\":\"sid\",\"value\":\"v1\",\"domain\":\"example.com\",\"path\":\"/\",\"secure\":true,\"http_only\":true}],\"localStorage\":{\"https://example.com\":{\"k\":\"v\"}}}",
        "{\"version\":1,\"localStorage\":{\"https://a.test\":{\"x\":123,\"y\":null},\"bad\":[]}}",
        "{\"allowed_origins\":[\"https://api.example.com:443/path\"],\"headers\":{\"Authorization\":\"Bearer tok\",\"X-Custom\":\"1\"},\"cookies\":[{\"name\":\"auth\",\"value\":\"secret\",\"domain\":\"api.example.com\",\"path\":\"/\",\"secure\":true,\"httpOnly\":false,\"sameSite\":\"Lax\",\"maxAge\":3600}],\"redact_from_js\":true,\"redact_from_apir\":true}",
        "{\"allowed_origins\":\"bad\",\"headers\":[],\"cookies\":{}}",
        "{\"allowed_origins\":[123,null,\"\"],\"headers\":{\"A\":1,\"\":\"empty\",\"X-Inj\":\"v\\r\\nInjected: 1\"},\"cookies\":[{\"name\":\"a\",\"value\":\"b\",\"domain\":\".co.uk\",\"maxAge\":-999999999999}]}",
        "POST /v1/sessions/1/state HTTP/1.1\r\nHost: 127.0.0.1:9233\r\nAuthorization: Bearer tok\r\nContent-Length: 45\r\n\r\n{\"version\":1,\"cookies\":[],\"localStorage\":{}}",
        "POST /v1/sessions/1/grants HTTP/1.1\r\nHost: localhost\r\nContent-Type: application/json\r\n\r\n{\"allowed_origins\":[\"http://127.0.0.1:8080\"],\"headers\":{\"Authorization\":\"Bearer x\"}}",
        "GET /v1/ws HTTP/1.1\r\nHost: 127.0.0.1:9233\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"session.import_state\",\"params\":{}}",
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n\x81\x85\x37\xfa\x21\x3d\x7f\x9f\x4d\x51\x58",
        "GET / HTTP/1.1\r\nTransfer-Encoding: chunked\r\nContent-Length: -1\r\n\r\n0\r\n\r\n",
        "{\"allowed_origins\":[\"http://[::1]:8080\"],\"cookies\":[{\"name\":\"__Host-s\",\"value\":\"v\",\"domain\":\"\",\"path\":\"/\",\"secure\":true}]}",
    };

    size_t ran = 0;
    for (size_t i = 0; i < sizeof(k_seeds) / sizeof(k_seeds[0]); i++) {
        LLVMFuzzerTestOneInput((const uint8_t *)k_seeds[i], strlen(k_seeds[i]));
        ran++;
    }

    /* Binary WebSocket-like frame + embedded NULs */
    {
        static const uint8_t k_ws_bin[] = {
            0x82, 0xFE, 0x00, 0x10, 0x00, 0x01, 0x02, 0x03,
            '{', '"', 'v', 'e', 'r', 's', 'i', 'o', 'n', '"', ':', '1', '\0', '}', 0xFF, 0xFE
        };
        LLVMFuzzerTestOneInput(k_ws_bin, sizeof(k_ws_bin));
        ran++;
    }

    /* Deterministic mutations */
    uint32_t rng = 0x8BADF00Du;
    uint8_t  mut[512];
    for (size_t iter = 0; iter < 150u; iter++) {
        size_t idx = (size_t)(fuzz_xorshift32(&rng) % (sizeof(k_seeds) / sizeof(k_seeds[0])));
        size_t len = strlen(k_seeds[idx]);
        if (len > sizeof(mut)) {
            len = sizeof(mut);
        }
        if (len > 0) {
            memcpy(mut, k_seeds[idx], len);
            size_t flips = 1u + (size_t)(fuzz_xorshift32(&rng) % 6u);
            for (size_t f = 0; f < flips; f++) {
                size_t p = (size_t)(fuzz_xorshift32(&rng) % len);
                mut[p] ^= (uint8_t)(fuzz_xorshift32(&rng) & 0xFFu);
            }
            if ((fuzz_xorshift32(&rng) & 3u) == 0u && len > 1u) {
                len = (size_t)(fuzz_xorshift32(&rng) % len);
            }
        }
        LLVMFuzzerTestOneInput(mut, len);
        ran++;
    }

    for (int i = 1; i < argc; i++) {
        run_file(argv[i]);
        ran++;
    }

    printf("[PASS] fuzz_http_ws_daemon standalone: %zu inputs executed cleanly\n", ran);
    return 0;
}

#endif /* WEBR_FUZZ_STANDALONE */
