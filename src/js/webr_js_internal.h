#ifndef WEBR_JS_INTERNAL_H
#define WEBR_JS_INTERNAL_H

#include <quickjs.h>

#include "js/webr_js.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * Internal shared state between webr_js_{runtime,dom,events,webapi,loader}.c
 * ========================================================================== */

/* Class IDs registered once per JSRuntime */
enum {
    WEBR_CLS_EVENT_TARGET = 0,
    WEBR_CLS_NODE,
    WEBR_CLS_DOCUMENT,
    WEBR_CLS_DOC_FRAGMENT,
    WEBR_CLS_TEXT,
    WEBR_CLS_COMMENT,
    WEBR_CLS_ELEMENT,
    WEBR_CLS_HTML_ELEMENT,
    WEBR_CLS_HTML_INPUT,
    WEBR_CLS_HTML_TEXTAREA,
    WEBR_CLS_HTML_SELECT,
    WEBR_CLS_HTML_OPTION,
    WEBR_CLS_HTML_FORM,
    WEBR_CLS_HTML_BUTTON,
    WEBR_CLS_HTML_ANCHOR,
    WEBR_CLS_HTML_TEMPLATE,
    WEBR_CLS_EVENT,
    WEBR_CLS_MESSAGE_CHANNEL,
    WEBR_CLS_MESSAGE_PORT,
    WEBR_CLS_MUTATION_OBSERVER,
    WEBR_CLS_INTERSECTION_OBSERVER,
    WEBR_CLS_RESIZE_OBSERVER,
    WEBR_CLS_ABORT_CONTROLLER,
    WEBR_CLS_ABORT_SIGNAL,
    WEBR_CLS_HEADERS,
    WEBR_CLS_REQUEST,
    WEBR_CLS_RESPONSE,
    WEBR_CLS_URL,
    WEBR_CLS_URL_SEARCH_PARAMS,
    WEBR_CLS_FORM_DATA,
    WEBR_CLS_STORAGE,
    WEBR_CLS_LOCATION,
    WEBR_CLS_HISTORY,
    WEBR_CLS_MODEL_CONTEXT,
    WEBR_CLS_XML_HTTP_REQUEST,
    WEBR_CLS_STYLE_DECL,
    WEBR_CLS_CLASS_LIST,
    WEBR_CLS_DOM_PARSER,
    WEBR_CLS_COUNT
};

/* Pre-interned high-frequency atoms (RFC-0002 §4.2) */
typedef struct webr_js_atoms {
    JSAtom target;
    JSAtom currentTarget;
    JSAtom type;
    JSAtom bubbles;
    JSAtom cancelable;
    JSAtom composed;
    JSAtom defaultPrevented;
    JSAtom isTrusted;
    JSAtom eventPhase;
    JSAtom detail;
    JSAtom data;
    JSAtom key;
    JSAtom code;
    JSAtom value;
    JSAtom checked;
    JSAtom name;
    JSAtom description;
    JSAtom inputSchema;
    JSAtom outputSchema;
    JSAtom annotations;
    JSAtom readOnlyHint;
    JSAtom untrustedContentHint;
    JSAtom consequentialHint;
    JSAtom execute;
    JSAtom status;
    JSAtom headers;
    JSAtom method;
    JSAtom body;
    JSAtom signal;
    JSAtom message;
    JSAtom stack;
    JSAtom then;
} webr_js_atoms_t;

/* DOM event listener entry attached to webr_node_slot_t.listeners (or window) */
struct webr_event_listener {
    char                       *type;
    JSValue                     callback;   /* JS_DupValue owned while registered */
    bool                        capture;
    bool                        once;
    bool                        passive;
    bool                        is_inline;  /* compiled from onclick="..." */
    struct webr_event_listener *next;
};

/* Forward declarations for internal sub-registries */
typedef struct webr_js_timer         webr_js_timer_t;
typedef struct webr_js_mut_obs       webr_js_mut_obs_t;
typedef struct webr_js_webmcp_tool   webr_js_webmcp_tool_t;
typedef struct webr_js_fetch_task    webr_js_fetch_task_t;
typedef struct webr_js_import_map    webr_js_import_map_t;

/* Shared JS runtime context */
struct webr_js_ctx {
    JSRuntime              *rt;
    JSContext              *ctx;
    webr_budget_t           js_budget;
    webr_js_host_env_t      env;
    webr_err_state_t       *err;

    JSClassID               classes[WEBR_CLS_COUNT];
    JSValue                 protos[WEBR_CLS_COUNT];
    webr_js_atoms_t         atoms;

    JSValue                 window_obj;
    JSValue                 document_obj;
    JSValue                 location_obj;
    JSValue                 history_obj;
    JSValue                 model_context_obj;

    /* Window-level event listeners */
    webr_event_listener_t  *window_listeners;

    /* Pinned in-tree DOM wrappers (nodes with listeners or expandos like React __reactFiber$)
     * marked during Document gc_mark so GC never collects live framework state (RFC-0002 §4.1). */
    webr_node_id_t         *pinned_nodes;
    size_t                  pinned_count;
    size_t                  pinned_cap;

    /* Execution timing & interrupt fuse */
    uint64_t                origin_us;
    uint64_t                deadline_ms;
    bool                    timed_out;
    bool                    oom_hit;
    uint64_t                user_activation_until_ms;

    /* Timers & virtual rAF */
    webr_js_timer_t        *timers;
    uint32_t                next_js_timer_id;

    /* MutationObservers */
    webr_js_mut_obs_t      *mut_observers;
    bool                    mut_records_pending;

    /* Async fetch tasks */
    webr_js_fetch_task_t   *fetch_tasks;
    size_t                  inflight_fetches;

    /* History stack */
    char                   *current_url;
    JSValue                 history_state;
    int32_t                 history_len;

    /* Pending JS navigation intent */
    webr_js_nav_intent_t    nav_intent;

    /* Escalation & diagnostics */
    webr_escalation_reason_t esc_reason;
    char                    *esc_detail;
    char                   **js_errors;
    size_t                   js_error_count;
    webr_map_t               missing_api_hits;

    /* WebMCP tools */
    webr_js_webmcp_tool_t  *webmcp_tools;

    /* Module cache & import map for ESM loader */
    webr_map_t              module_cache; /* abs_url -> char* source */
    webr_js_import_map_t   *import_map;

    /* Last DOM epoch seen during settlement */
    uint64_t                last_settled_epoch;
    uint64_t                last_dom_change_ms;
};

/* Core helpers exposed across src/js modules */
webr_js_ctx_t *webr_js_from_ctx(JSContext *ctx);
void           webr_js_record_exception(webr_js_ctx_t *jctx, const char *where);
void           webr_js_record_missing_api(webr_js_ctx_t *jctx, const char *api_name);
void           webr_js_set_escalation(webr_js_ctx_t *jctx, webr_escalation_reason_t reason, const char *detail);
void           webr_js_set_deadline(webr_js_ctx_t *jctx, uint32_t timeout_ms);
void           webr_js_pin_node(webr_js_ctx_t *jctx, webr_node_id_t node_id);
void           webr_js_notify_url_change(webr_js_ctx_t *jctx, const char *new_url);

/* Sub-module initializers called by webr_js_create() */
bool webr_js_init_events(webr_js_ctx_t *jctx);
bool webr_js_init_dom(webr_js_ctx_t *jctx);
bool webr_js_init_webapi(webr_js_ctx_t *jctx);
bool webr_js_init_loader(webr_js_ctx_t *jctx);

/* Sub-module cleanup helpers called by webr_js_destroy() before JS_FreeRuntime */
void webr_js_cleanup_events(webr_js_ctx_t *jctx);
void webr_js_cleanup_webapi(webr_js_ctx_t *jctx);
void webr_js_cleanup_loader(webr_js_ctx_t *jctx);
void webr_js_cleanup_runtime_timers(webr_js_ctx_t *jctx);

/* DOM wrapper helpers (implemented in webr_js_dom.c) */
JSValue         webr_js_wrap_node(webr_js_ctx_t *jctx, lxb_dom_node_t *node);
lxb_dom_node_t *webr_js_unwrap_node(JSContext *ctx, JSValueConst val);
webr_node_slot_t *webr_js_unwrap_slot(JSContext *ctx, JSValueConst val);
void            webr_js_mark_pinned_nodes(JSRuntime *rt, webr_js_ctx_t *jctx, JS_MarkFunc *mark_func);

/* Event helpers (implemented in webr_js_events.c) */
JSValue webr_js_new_event(webr_js_ctx_t *jctx, const char *type, bool bubbles,
                          bool cancelable, bool composed, bool is_trusted);
bool    webr_js_dispatch_event_on_node(webr_js_ctx_t *jctx, lxb_dom_node_t *target,
                                       JSValue event_obj, bool *out_default_prevented);
bool    webr_js_dispatch_event_on_window(webr_js_ctx_t *jctx, JSValue event_obj,
                                         bool *out_default_prevented);
void    webr_js_free_listeners(JSContext *ctx, webr_event_listener_t **head);
void    webr_js_mark_listeners(JSRuntime *rt, webr_event_listener_t *head, JS_MarkFunc *mark_func);

/* MutationObserver delivery hook (implemented in webr_js_runtime.c) */
bool webr_js_flush_mutation_observers(webr_js_ctx_t *jctx);
void webr_js_on_dom_mutation(webr_document_t *doc, webr_mut_kind_t kind,
                             webr_node_id_t target_id, webr_node_id_t related_id,
                             const char *attr_name, const char *old_val, void *ud);

/* EventTarget prototype helpers reusable by Window/Node/XHR/AbortSignal/MessagePort */
JSValue webr_js_et_add_listener(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv);
JSValue webr_js_et_remove_listener(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv);
JSValue webr_js_et_dispatch_event(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv);

#ifdef __cplusplus
}
#endif

#endif /* WEBR_JS_INTERNAL_H */
