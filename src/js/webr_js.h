#ifndef WEBR_JS_H
#define WEBR_JS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/webr_base.h"
#include "dom/webr_dom.h"
#include "loop/webr_loop.h"
#include "net/webr_net.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * WebR Tier-1 QuickJS-NG Host Runtime Public Internal Interface (RFC-0002)
 * ========================================================================== */

typedef struct webr_js_ctx webr_js_ctx_t;

/* Navigation request initiated by JS (location.href / location.assign / form.submit) */
typedef struct webr_js_nav_intent {
    bool   pending;
    bool   replace;
    char  *url;
    char  *method;       /* NULL or "GET" / "POST" */
    char  *content_type;
    char  *body;
    size_t body_len;
} webr_js_nav_intent_t;

/* Callbacks from JS runtime back to owning page/session */
typedef struct webr_js_host_env {
    webr_document_t         *doc;
    webr_loop_t             *loop;
    webr_net_client_t       *net;
    webr_cookie_jar_t       *cookies;
    webr_storage_t          *local_storage;
    webr_storage_t          *session_storage;
    const webr_host_hooks_t *host_hooks;
    const char              *user_agent;
    const char              *page_url;         /* mutable pointer managed via set_url */
    size_t                   mem_limit_bytes;  /* default 32 MiB */
    size_t                   stack_limit_bytes;/* default 512 KiB */
    uint32_t                 exec_timeout_ms;  /* default 5000 ms */
    uint32_t                 viewport_width;   /* default 1280 */
    uint32_t                 viewport_height;  /* default 800 */
    void                    *page_ud;
    void                   (*on_url_changed)(void *page_ud, const char *new_url);
} webr_js_host_env_t;

/* Lifecycle (lazy boot — only created for Tier 1) */
webr_js_ctx_t *webr_js_create(const webr_js_host_env_t *env, webr_err_state_t *err);
void           webr_js_destroy(webr_js_ctx_t *jctx);

/* Execute document scripts (<script> inline/src/defer/async & <script type="module"> + importmap)
 * and dispatch DOMContentLoaded & load events. */
webr_status_t  webr_js_run_document_scripts(webr_js_ctx_t *jctx, uint32_t timeout_ms);

/* Evaluate arbitrary script and serialize return value as JSON */
webr_status_t  webr_js_eval_json(webr_js_ctx_t *jctx, const char *script, size_t len,
                                 uint32_t timeout_ms, webr_buf_t *out_json);

/* Drain Promise microtasks + MutationObserver callbacks until quiescent */
void           webr_js_drain_microtasks(webr_js_ctx_t *jctx);

/* Settle SPA state: drain microtasks, wait for in-flight fetches & quiet DOM window */
webr_status_t  webr_js_settle(webr_js_ctx_t *jctx, uint32_t quiet_ms, uint32_t timeout_ms);

/* Pending JS navigation intent (location.href / location.replace / window.open escalation) */
bool           webr_js_take_nav_intent(webr_js_ctx_t *jctx, webr_js_nav_intent_t *out_intent);
void           webr_js_nav_intent_free(webr_js_nav_intent_t *intent);

/* Escalation & diagnostics */
webr_escalation_reason_t webr_js_escalation_reason(const webr_js_ctx_t *jctx, const char **out_detail);
const char              *webr_js_diagnostics_json(webr_js_ctx_t *jctx, webr_arena_t *arena);
size_t                   webr_js_inflight_fetches(const webr_js_ctx_t *jctx);
bool                     webr_js_has_transient_activation(const webr_js_ctx_t *jctx);
void                     webr_js_activate_user(webr_js_ctx_t *jctx);

/* Mode B Browser-like Input dispatchers (RFC-0003 §4.2) */
webr_status_t webr_js_dispatch_click(webr_js_ctx_t *jctx, webr_node_id_t node_id, bool *out_default_prevented);
webr_status_t webr_js_dispatch_focus(webr_js_ctx_t *jctx, webr_node_id_t node_id);
webr_status_t webr_js_dispatch_fill(webr_js_ctx_t *jctx, webr_node_id_t node_id,
                                    const char *text, size_t len, bool key_by_key);
webr_status_t webr_js_dispatch_select(webr_js_ctx_t *jctx, webr_node_id_t node_id);
webr_status_t webr_js_dispatch_press(webr_js_ctx_t *jctx, webr_node_id_t node_id,
                                     const char *key, bool *out_default_prevented);
webr_status_t webr_js_dispatch_submit(webr_js_ctx_t *jctx, webr_node_id_t form_id, bool *out_default_prevented);

/* W3C WebMCP Tool Registry (RFC-0003 §3.4) */
const char   *webr_js_webmcp_tools_json(webr_js_ctx_t *jctx, webr_arena_t *arena);
webr_status_t webr_js_webmcp_call_tool(webr_js_ctx_t *jctx, const char *tool_name,
                                       const char *args_json, size_t args_len,
                                       bool allow_consequential, uint32_t timeout_ms,
                                       webr_buf_t *out_result_json);

/* Tier 0 -> Tier 1 heuristic detector (RFC-0001 §5.1) */
bool webr_tier_should_boot_js(webr_document_t *doc, webr_tier_policy_t policy);
bool webr_tier_node_needs_js(webr_document_t *doc, webr_node_slot_t *slot);

#ifdef __cplusplus
}
#endif

#endif /* WEBR_JS_H */
