#include "webr/webr.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char k_action_fixture_html[] =
    "<!DOCTYPE html><html lang=\"en\"><head><title>Action Fuzz</title>"
    "<style>.hidden-el { display: none; }</style>"
    "</head><body>"
    "<main id=\"main\">"
    "  <h1>Action Surface</h1>"
    "  <form id=\"f\" action=\"https://fuzz.invalid/submit\" method=\"POST\">"
    "    <input type=\"hidden\" name=\"_csrf\" value=\"tok_123\">"
    "    <label for=\"u\">Username</label>"
    "    <input id=\"u\" type=\"text\" name=\"user\" value=\"init\">"
    "    <label for=\"p\">Password</label>"
    "    <input id=\"p\" type=\"password\" name=\"pass\">"
    "    <label for=\"cb\">Remember</label>"
    "    <input id=\"cb\" type=\"checkbox\" name=\"rem\" value=\"1\">"
    "    <label for=\"r1\">Choice A</label>"
    "    <input id=\"r1\" type=\"radio\" name=\"choice\" value=\"a\">"
    "    <label for=\"r2\">Choice B</label>"
    "    <input id=\"r2\" type=\"radio\" name=\"choice\" value=\"b\">"
    "    <label for=\"sel\">Plan</label>"
    "    <select id=\"sel\" name=\"plan\">"
    "      <option value=\"free\" selected>Free</option>"
    "      <option value=\"pro\">Pro</option>"
    "    </select>"
    "    <button id=\"btn-sub\" type=\"submit\">Submit</button>"
    "    <button id=\"btn-dis\" type=\"button\" disabled>Disabled</button>"
    "    <button id=\"btn-hid\" type=\"button\" class=\"hidden-el\">Hidden</button>"
    "    <button id=\"btn-js\" type=\"button\" onclick=\"document.getElementById('out').textContent='clicked';\">JS Click</button>"
    "  </form>"
    "  <a id=\"lnk\" href=\"https://fuzz.invalid/next\">Next</a>"
    "  <div id=\"out\">idle</div>"
    "</main></body></html>";

/* Strictly block all outbound network calls when fuzzing link clicks or form submits. */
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
    cfg.default_js_mem_limit  = 8u * 1024u * 1024u;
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

    if (webr_page_load_html(page, k_action_fixture_html,
                            sizeof(k_action_fixture_html) - 1u,
                            "https://fuzz.invalid/form") == WEBR_OK) {
        /* Prime snapshot so last_snap and ref IDs (n1..nN) are populated */
        webr_buf_t snap = { NULL, 0 };
        (void)webr_page_snapshot_json(page, NULL, &snap);
        webr_buf_free(&snap);

        webr_buf_t res = { NULL, 0 };
        const char *json_ptr = data ? (const char *)data : "";
        (void)webr_page_act_json(page, json_ptr, size, &res);
        webr_buf_free(&res);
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
        "[]",
        "null",
        "{invalid json",
        "{\"op\":\"fill\",\"locator\":{\"role\":\"textbox\",\"name\":\"Username\"},\"value\":\"alice\"}",
        "{\"op\":\"fill\",\"locator\":{\"role\":\"password\",\"name\":\"Password\"},\"value\":\"s3cr3t!\"}",
        "{\"op\":\"check\",\"locator\":{\"role\":\"checkbox\",\"name\":\"Remember\"}}",
        "{\"op\":\"uncheck\",\"locator\":{\"selector\":\"#cb\"}}",
        "{\"op\":\"select\",\"locator\":{\"role\":\"combobox\",\"name\":\"Plan\"},\"value\":\"pro\"}",
        "{\"op\":\"click\",\"locator\":{\"selector\":\"#btn-js\"}}",
        "{\"op\":\"click\",\"locator\":{\"selector\":\"#btn-sub\"}}",
        "{\"op\":\"click\",\"locator\":{\"selector\":\"#btn-dis\"}}",
        "{\"op\":\"click\",\"locator\":{\"selector\":\"#btn-hid\"}}",
        "{\"op\":\"click\",\"locator\":{\"selector\":\"#lnk\"}}",
        "{\"op\":\"focus\",\"locator\":{\"ref\":\"n1\"}}",
        "{\"op\":\"submit\",\"locator\":{\"selector\":\"#f\"}}",
        "{\"op\":\"click\",\"locator\":{\"ref\":\"n999999999\"}}",
        "{\"op\":\"click\",\"locator\":{\"ref\":\"n0\"}}",
        "{\"op\":\"click\",\"locator\":{\"ref\":\"not-a-ref\"}}",
        "{\"op\":\"click\",\"locator\":{\"selector\":\"div[[[invalid\"}}",
        "{\"op\":\"click\",\"locator\":{\"role\":\"button\",\"name\":\"\",\"exact\":true,\"nth\":-1}}",
        "{\"op\":\"click\",\"locator\":{\"role\":\"button\",\"nth\":2147483647,\"within_ref\":\"n1\"}}",
        "{\"op\":\"fill\",\"mode\":\"browser_input\",\"locator\":{\"selector\":\"#u\"},\"value\":\"hello\"}",
        "{\"op\":\"fill\",\"mode\":\"semantic\",\"locator\":{\"selector\":\"#u\"},\"value\":\"world\"}",
        "{\"op\":123,\"locator\":[\"bad\"],\"value\":{\"nested\":true},\"mode\":null}",
        "{\"op\":\"unknown_op\",\"locator\":{\"role\":\"unknown_role\",\"name\":42}}",
    };

    size_t ran = 0;
    for (size_t i = 0; i < sizeof(k_seeds) / sizeof(k_seeds[0]); i++) {
        LLVMFuzzerTestOneInput((const uint8_t *)k_seeds[i], strlen(k_seeds[i]));
        ran++;
    }

    /* Deeply nested JSON stress seed */
    {
        char nested[512];
        size_t pos = 0;
        for (int i = 0; i < 120 && pos + 2u < sizeof(nested); i++) {
            nested[pos++] = '[';
        }
        nested[pos++] = '0';
        for (int i = 0; i < 120 && pos + 2u < sizeof(nested); i++) {
            nested[pos++] = ']';
        }
        LLVMFuzzerTestOneInput((const uint8_t *)nested, pos);
        ran++;
    }

    /* Deterministic byte mutations */
    uint32_t rng = 0xDEADBEEFu;
    uint8_t  mut[512];
    for (size_t iter = 0; iter < 120u; iter++) {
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

    printf("[PASS] fuzz_action_json standalone: %zu inputs executed cleanly\n", ran);
    return 0;
}

#endif /* WEBR_FUZZ_STANDALONE */
