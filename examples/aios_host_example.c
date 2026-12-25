/*
 * AIOS Host Integration Reference Example for libwebr (C11)
 *
 * Demonstrates embedding WebR with webr_host_hooks_t:
 *   1. URL allowlist enforcement (policy_check_url)
 *   2. Consequential WebMCP tool approval (confirm_action)
 *   3. Structured audit telemetry (on_telemetry)
 *   4. Session state persistence on destroy (persist_state)
 */

#include "webr/webr.h"

#include <stdio.h>
#include <string.h>

typedef struct aios_host {
    const char *allowed_prefix;
    bool        auto_approve_consequential;
} aios_host_t;

static bool aios_policy_check_url(void *ud, const char *url,
                                  const char *resolved_ip, const char *method) {
    const aios_host_t *host = (const aios_host_t *)ud;
    (void)resolved_ip;
    (void)method;
    if (!url || !host->allowed_prefix) {
        return false;
    }
    bool allowed = strncmp(url, host->allowed_prefix, strlen(host->allowed_prefix)) == 0;
    if (!allowed) {
        fprintf(stderr, "[AIOS][policy] blocked %s\n", url);
    }
    return allowed;
}

static bool aios_confirm_action(void *ud, const char *page_url,
                                const char *summary_json, size_t len) {
    const aios_host_t *host = (const aios_host_t *)ud;
    fprintf(stderr, "[AIOS][confirm] url=%s action=%.*s approved=%s\n",
            page_url ? page_url : "", (int)len, summary_json ? summary_json : "{}",
            host->auto_approve_consequential ? "yes" : "no");
    return host->auto_approve_consequential;
}

static void aios_on_telemetry(void *ud, const char *event_name,
                              const char *payload_json, size_t len) {
    (void)ud;
    fprintf(stderr, "[AIOS][telemetry] %s %.*s\n",
            event_name ? event_name : "unknown", (int)len, payload_json ? payload_json : "{}");
}

static webr_status_t aios_persist_state(void *ud, const char *session_key,
                                        const char *state_json, size_t len) {
    (void)ud;
    (void)state_json;
    fprintf(stderr, "[AIOS][persist] session=%s bytes=%zu\n",
            session_key ? session_key : "default", len);
    return WEBR_OK;
}

int main(void) {
    aios_host_t host = {
        .allowed_prefix             = "https://example.com",
        .auto_approve_consequential = false
    };

    webr_host_hooks_t hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.struct_size      = (uint32_t)sizeof(hooks);
    hooks.user_data        = &host;
    hooks.policy_check_url = aios_policy_check_url;
    hooks.confirm_action   = aios_confirm_action;
    hooks.on_telemetry     = aios_on_telemetry;
    hooks.persist_state    = aios_persist_state;

    webr_engine_config_t cfg;
    webr_engine_config_init(&cfg);
    cfg.host_hooks = &hooks;

    webr_engine_t  *engine  = NULL;
    webr_session_t *session = NULL;
    webr_page_t    *page    = NULL;

    if (webr_engine_create(&cfg, &engine) != WEBR_OK) {
        return 1;
    }
    if (webr_session_create(engine, &session) != WEBR_OK) {
        webr_engine_destroy(engine);
        return 1;
    }
    if (webr_page_create(session, &page) != WEBR_OK) {
        webr_session_destroy(session);
        webr_engine_destroy(engine);
        return 1;
    }

    const char *html = "<!doctype html><html><body><h1>AIOS Embedded WebR</h1></body></html>";
    if (webr_page_load_html(page, html, strlen(html), "https://example.com/") == WEBR_OK) {
        webr_buf_t snap = { NULL, 0 };
        if (webr_page_snapshot_json(page, NULL, &snap) == WEBR_OK) {
            printf("APIR snapshot (%zu bytes):\n%.*s\n", snap.len, (int)snap.len, snap.data);
            webr_buf_free(&snap);
        }
    }

    /* Triggers persist_state hook automatically before releasing session memory */
    webr_page_destroy(page);
    webr_session_destroy(session);
    webr_engine_destroy(engine);
    return 0;
}
