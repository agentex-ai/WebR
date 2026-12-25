#ifndef WEBR_ACTION_H
#define WEBR_ACTION_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/webr_base.h"
#include "dom/webr_dom.h"
#include "semantic/webr_semantic.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * WebR Renderless Action Resolver — Locator & Mode A Semantic Action (RFC-0003 §4)
 * ========================================================================== */

typedef enum webr_locator_kind {
    WEBR_LOC_REF      = 1, /* "ref": "n42" */
    WEBR_LOC_SEMANTIC = 2, /* "role" + optional "name", "exact", "nth", "within_ref" */
    WEBR_LOC_SELECTOR = 3  /* "selector": "form button[type=submit]" */
} webr_locator_kind_t;

typedef struct webr_locator {
    webr_locator_kind_t kind;
    uint32_t            ref_id;
    webr_role_t         role;
    bool                has_role;
    const char         *name;
    size_t              name_len;
    bool                exact;
    int32_t             nth;        /* < 0 means unspecified (error if >1 match) */
    uint32_t            within_ref; /* 0 = whole page */
    const char         *selector;
    size_t              selector_len;
} webr_locator_t;

/* Pending HTTP navigation / form submission produced by Mode A Semantic Action */
typedef struct webr_action_nav_req {
    bool   should_navigate;
    char  *method;       /* "GET" or "POST" */
    char  *url;          /* resolved absolute URL */
    char  *content_type; /* NULL for GET; urlencoded or multipart for POST */
    char  *body;
    size_t body_len;
} webr_action_nav_req_t;

void webr_action_nav_req_free(webr_action_nav_req_t *req);

/* Resolve locator to generational webr_node_id_t */
webr_status_t webr_locator_resolve(webr_document_t *doc, const webr_snapshot_t *last_snap,
                                   const webr_locator_t *loc, webr_node_id_t *out_id,
                                   webr_err_state_t *err);

/* Actionability pre-check (in-tree, visible, pointer-events != none, !disabled, !inert) */
webr_status_t webr_action_check_actionable(webr_document_t *doc, webr_node_id_t node_id,
                                           webr_err_state_t *err);

/* Execute Mode A Semantic Action described in action_json:
 * Supported ops: "click", "fill", "select", "check", "uncheck", "submit", "focus"
 * - Mutates Canonical Live DOM (dirty_value / checked / selected / active_node_id)
 * - If action triggers link navigation or HTML form submit, populates out_nav_req
 *   so caller (webr_api) executes HTTP navigation via webr_net_fetch_sync.
 */
webr_status_t webr_action_execute_mode_a(webr_document_t *doc, const webr_snapshot_t *last_snap,
                                         const char *page_url,
                                         const char *action_json, size_t action_len,
                                         webr_action_nav_req_t *out_nav_req,
                                         webr_buf_t *out_summary_json,
                                         webr_err_state_t *err);

/* Forward declaration for Mode B JS runtime */
typedef struct webr_js_ctx webr_js_ctx_t;

/* Execute Mode B Browser-like Input sequence on Tier-1 JS-enabled page (RFC-0003 §4.2):
 * Dispatches full pointer/mouse/focus/input/keyboard/submit event sequences with
 * transient user activation, runs Action Settlement (microtasks + fetch + quiet window),
 * and produces navigation request if default action (e.g. unprevented link/form) or JS
 * location.href triggered navigation. */
webr_status_t webr_action_execute_mode_b(webr_document_t *doc, webr_js_ctx_t *jctx,
                                         const webr_snapshot_t *last_snap,
                                         const char *page_url,
                                         const char *action_json, size_t action_len,
                                         webr_action_nav_req_t *out_nav_req,
                                         webr_buf_t *out_summary_json,
                                         webr_err_state_t *err);

#ifdef __cplusplus
}
#endif

#endif /* WEBR_ACTION_H */
