/* ==========================================================================
 * Minimal C11 Shared-Library Embedding Example for WebR (libwebr)
 *
 * Links ONLY against the self-contained shared library (no webrd needed):
 *   Linux:
 *     cc -std=c11 -O2 -Iinclude examples/c_embed.c -L/path/to/lib -lwebr \
 *        -Wl,-rpath,/path/to/lib -o c_embed && ./c_embed
 *   macOS:
 *     clang -std=c11 -O2 -Iinclude examples/c_embed.c -L/path/to/lib -lwebr \
 *           -Wl,-rpath,/path/to/lib -o c_embed && ./c_embed
 *   Windows (MSVC x64 Developer Prompt):
 *     cl /std:c11 /utf-8 /O2 /DWEBR_USING_SHARED /Iinclude examples\c_embed.c ^
 *        /link /LIBPATH:path\to\lib webr.lib /OUT:c_embed.exe
 *     (Ensure webr.dll is in the same directory or on PATH)
 * ========================================================================== */

#include "webr/webr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void die_on_error(webr_status_t st, const webr_session_t *sess, const char *step) {
    if (st == WEBR_OK) {
        return;
    }
    const webr_error_info_t *err = sess ? webr_session_last_error(sess) : NULL;
    fprintf(stderr, "[ERROR] %s failed (status=%d): %s\n",
            step, (int)st, (err && err->message) ? err->message : "unknown");
    exit(1);
}

int main(void) {
    printf("libwebr version: %s\n", webr_version_string());

    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);
    cfg.block_private_ips = true;

    webr_engine_t  *engine  = NULL;
    webr_session_t *session = NULL;
    webr_page_t    *page    = NULL;

    die_on_error(webr_engine_create(&cfg, &engine), NULL, "webr_engine_create");
    die_on_error(webr_session_create(engine, &session), NULL, "webr_session_create");
    die_on_error(webr_page_create(session, &page), session, "webr_page_create");

    const char *html =
        "<!doctype html><html><head><title>WebR C11 Demo</title></head>"
        "<body><main>"
        "<h1>Hello from C11</h1>"
        "<label for='user'>Username</label>"
        "<input id='user' type='text' value=''>"
        "<button type='button' onclick=\"document.getElementById('msg').textContent='Hi, '+document.getElementById('user').value\">Greet</button>"
        "<p id='msg'>idle</p>"
        "</main></body></html>";

    /* 1. Load HTML (or call webr_page_navigate(page, "https://example.com", NULL)) */
    die_on_error(webr_page_load_html(page, html, strlen(html), "https://example.test/"),
                 session, "webr_page_load_html");

    /* 2. Renderless semantic actions: fill + click */
    webr_buf_t act_res = { NULL, 0 };
    const char *fill_cmd =
        "{\"op\":\"fill\",\"locator\":{\"role\":\"textbox\",\"name\":\"Username\"},\"value\":\"Alice\"}";
    die_on_error(webr_page_act_json(page, fill_cmd, strlen(fill_cmd), &act_res),
                 session, "fill");
    webr_buf_free(&act_res);

    const char *click_cmd =
        "{\"op\":\"click\",\"locator\":{\"role\":\"button\",\"name\":\"Greet\"}}";
    die_on_error(webr_page_act_json(page, click_cmd, strlen(click_cmd), &act_res),
                 session, "click");
    webr_buf_free(&act_res);

    /* 3. Track A zero-copy C snapshot traversal */
    webr_snapshot_t *snap = NULL;
    die_on_error(webr_page_snapshot(page, NULL, &snap), session, "webr_page_snapshot");
    printf("DOM epoch=%llu, nodes=%zu\n",
           (unsigned long long)webr_snapshot_dom_epoch(snap),
           webr_snapshot_node_count(snap));
    webr_snapshot_destroy(snap);

    /* 4. Evaluate JS & inspect result */
    webr_buf_t js_res = { NULL, 0 };
    const char *script = "document.getElementById('msg').textContent";
    die_on_error(webr_page_eval_js(page, script, strlen(script), &js_res),
                 session, "webr_page_eval_js");
    printf("JS result: %.*s\n", (int)js_res.len, js_res.data);
    webr_buf_free(&js_res);

    /* 5. Deterministic reverse-order teardown */
    webr_page_destroy(page);
    webr_session_destroy(session);
    webr_engine_destroy(engine);
    return 0;
}
