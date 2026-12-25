#include "webr/webr.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Deny all network egress during fuzzing so inputs remain deterministic & fast. */
static bool fuzz_deny_all_urls(void *ud, const char *url, const char *resolved_ip, const char *method) {
    (void)ud;
    (void)url;
    (void)resolved_ip;
    (void)method;
    return false;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!data && size > 0) {
        return 0;
    }
    if (size > 262144u) {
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
    cfg.default_timeout_ms    = 1000u;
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

    const char *html_ptr = data ? (const char *)data : "";
    if (webr_page_load_html(page, html_ptr, size, "https://fuzz.invalid/index.html") == WEBR_OK) {
        static const char *const k_modes[] = { "full", "interactive_only", "reader" };
        for (size_t i = 0; i < sizeof(k_modes) / sizeof(k_modes[0]); i++) {
            webr_snapshot_opts_t opts;
            webr_snapshot_opts_init(&opts);
            opts.mode = k_modes[i];

            webr_buf_t out = { NULL, 0 };
            (void)webr_page_snapshot_json(page, &opts, &out);
            webr_buf_free(&out);
        }

        /* Also exercise Track A zero-copy snapshot accessor */
        webr_snapshot_t *snap = NULL;
        if (webr_page_snapshot(page, NULL, &snap) == WEBR_OK && snap) {
            (void)webr_snapshot_dom_epoch(snap);
            size_t count = webr_snapshot_node_count(snap);
            size_t limit = (count < 64u) ? count : 64u;
            for (size_t i = 0; i < limit; i++) {
                webr_agent_node_view_t view;
                memset(&view, 0, sizeof(view));
                (void)webr_snapshot_get_node(snap, i, &view);
            }
            webr_buf_t sjson = { NULL, 0 };
            (void)webr_snapshot_to_json(snap, &sjson);
            webr_buf_free(&sjson);
            webr_snapshot_destroy(snap);
        }
    }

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
    if (sz < 0 || sz > 262144L) {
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

#define SEED_LIT(s) { (const uint8_t *)(s), sizeof(s) - 1u }

int main(int argc, char **argv) {
    static const struct {
        const uint8_t *data;
        size_t         len;
    } k_seeds[] = {
        SEED_LIT(""),
        SEED_LIT("\0\0\0\0"),
        SEED_LIT("<!DOCTYPE html><html><head><title>Hi</title></head><body><h1>Title</h1><p>Text</p></body></html>"),
        SEED_LIT("<meta charset=\"gb18030\"><p>\xD6\xD0\xCE\xC4\xB2\xE2\xCA\xD4</p>"),
        SEED_LIT("<meta charset=\"shift_jis\"><span>\x83\x65\x83\x58\x83\x67</span>"),
        SEED_LIT("\xFF\xFE<\0p\0>\0O\0K\0<\0/\0p\0>\0"),
        SEED_LIT("\xEF\xBB\xBF<html><style>.h{display:none}.v{visibility:hidden}.s{visibility:visible}</style>"
                 "<body><div class='h'>drop</div><div class='v'>mid<button class='s'>ok</button></div></body></html>"),
        SEED_LIT("<form action='/x' method='POST'><input type='hidden' name='_csrf' value='secret'>"
                 "<input type='password' aria-label='PW' value='1234'><select><option selected>A</option></select>"
                 "<button type='submit'>Go</button></form>"),
        SEED_LIT("<script type='application/ld+json'>{\"@type\":\"Article\",\"headline\":\"X\"}</script>"
                 "<meta property='og:title' content='OG'><a rel='next' href='/p2'>Next</a>"),
        SEED_LIT("<div aria-labelledby='a b' aria-describedby='c'><span id='a'>L1</span><span id='b'>L2</span>"
                 "<input id='c' disabled readonly required checked aria-invalid='true'></div>"),
        SEED_LIT("<table><thead><tr><th>C1</th><th>C2</th></tr></thead><tbody><tr><td>V1</td><td>V2</td></tr></tbody></table>"),
        SEED_LIT("<div><div><div><div><div><div><div><div><p>unclosed<span attr=\"unterminated"),
        SEED_LIT("<!-- unclosed comment <script>alert(1)</script><template><button>tpl</button></template>"),
        SEED_LIT("<svg><title>icon</title><path d='M0 0'/></svg><iframe src='javascript:1'></iframe>"),
        SEED_LIT("\x80\xFF\xFE\xC0\xAF<a href='http://[::1]:9999/\0x'>bad\xED\xA0\x80utf8</a>"),
    };

    size_t ran = 0;
    for (size_t i = 0; i < sizeof(k_seeds) / sizeof(k_seeds[0]); i++) {
        LLVMFuzzerTestOneInput(k_seeds[i].data, k_seeds[i].len);
        ran++;
    }

    /* Deeply nested synthetic HTML stress seed */
    {
        char deep[4096];
        size_t pos = 0;
        for (int i = 0; i < 200 && pos + 8u < sizeof(deep); i++) {
            memcpy(deep + pos, "<div>", 5u);
            pos += 5u;
        }
        memcpy(deep + pos, "<button>deep</button>", 21u);
        pos += 21u;
        for (int i = 0; i < 200 && pos + 8u < sizeof(deep); i++) {
            memcpy(deep + pos, "</div>", 6u);
            pos += 6u;
        }
        LLVMFuzzerTestOneInput((const uint8_t *)deep, pos);
        ran++;
    }

    /* Deterministic byte-level mutations over seed corpus */
    uint32_t rng = 0x13579BDFu;
    uint8_t  mut[512];
    for (size_t iter = 0; iter < 120u; iter++) {
        size_t idx = (size_t)(fuzz_xorshift32(&rng) % (sizeof(k_seeds) / sizeof(k_seeds[0])));
        size_t len = k_seeds[idx].len;
        if (len > sizeof(mut)) {
            len = sizeof(mut);
        }
        if (len > 0) {
            memcpy(mut, k_seeds[idx].data, len);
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

    printf("[PASS] fuzz_html_apir standalone: %zu inputs executed cleanly\n", ran);
    return 0;
}

#endif /* WEBR_FUZZ_STANDALONE */
