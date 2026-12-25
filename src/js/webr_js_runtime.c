#include "js/webr_js_internal.h"
#include "base/webr_platform.h"

#include <ctype.h>
#include <errno.h>
#include <stdalign.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * Constants
 * ========================================================================== */

#define WEBR_JS_DEFAULT_MEM_LIMIT   ((size_t)32u * 1024u * 1024u)
#define WEBR_JS_DEFAULT_STACK_LIMIT ((size_t)512u * 1024u)
#define WEBR_JS_DEFAULT_TIMEOUT_MS  5000u
#define WEBR_JS_DEFAULT_VIEWPORT_W  1280u
#define WEBR_JS_DEFAULT_VIEWPORT_H  800u
#define WEBR_JS_DEFAULT_UA          "WebR/0.1 (AI Agent Web Runtime)"
#define WEBR_JS_MAX_MICROTASK_STEPS 10000
#define WEBR_JS_MAX_ERRORS          64u
#define WEBR_JS_MAX_MO_RECORDS      4096u
#define WEBR_JS_RAF_DELAY_MS        16u
#define WEBR_JS_ACTIVATION_MS       5000u

/* ==========================================================================
 * Small C11 String & Allocation Helpers
 * ========================================================================== */

static char *rt_strndup(const char *s, size_t len) {
    if (!s && len > 0) {
        return NULL;
    }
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

static char *rt_strdup(const char *s) {
    return s ? rt_strndup(s, strlen(s)) : NULL;
}

/* ==========================================================================
 * Budget-Tracked QuickJS-NG v0.19.0 Allocator & Interrupt Handler
 * ========================================================================== */

typedef union rt_js_alloc_hdr {
    size_t           size;
    webr_max_align_t _align;
} rt_js_alloc_hdr_t;

static void *rt_js_malloc(void *opaque, size_t size) {
    webr_budget_t *b = (webr_budget_t *)opaque;
    if (size > SIZE_MAX - sizeof(rt_js_alloc_hdr_t)) {
        if (b) {
            b->oom_count++;
        }
        return NULL;
    }
    size_t             total = sizeof(rt_js_alloc_hdr_t) + size;
    rt_js_alloc_hdr_t *hdr   = (rt_js_alloc_hdr_t *)webr_budget_malloc(b, total);
    if (!hdr) {
        return NULL;
    }
    hdr->size = size;
    return (void *)(hdr + 1);
}

static void *rt_js_calloc(void *opaque, size_t count, size_t size) {
    webr_budget_t *b = (webr_budget_t *)opaque;
    if (count > 0 && size > (SIZE_MAX - sizeof(rt_js_alloc_hdr_t)) / count) {
        if (b) {
            b->oom_count++;
        }
        return NULL;
    }
    size_t             payload = count * size;
    size_t             total   = sizeof(rt_js_alloc_hdr_t) + payload;
    rt_js_alloc_hdr_t *hdr     = (rt_js_alloc_hdr_t *)webr_budget_calloc(b, 1u, total);
    if (!hdr) {
        return NULL;
    }
    hdr->size = payload;
    return (void *)(hdr + 1);
}

static void rt_js_free(void *opaque, void *ptr) {
    if (!ptr) {
        return;
    }
    webr_budget_t     *b   = (webr_budget_t *)opaque;
    rt_js_alloc_hdr_t *hdr = ((rt_js_alloc_hdr_t *)ptr) - 1;
    size_t             tot = sizeof(rt_js_alloc_hdr_t) + hdr->size;
    webr_budget_free(b, hdr, tot);
}

static void *rt_js_realloc(void *opaque, void *ptr, size_t size) {
    if (!ptr) {
        return rt_js_malloc(opaque, size);
    }
    if (size == 0) {
        rt_js_free(opaque, ptr);
        return NULL;
    }
    webr_budget_t *b = (webr_budget_t *)opaque;
    if (size > SIZE_MAX - sizeof(rt_js_alloc_hdr_t)) {
        if (b) {
            b->oom_count++;
        }
        return NULL;
    }
    rt_js_alloc_hdr_t *hdr      = ((rt_js_alloc_hdr_t *)ptr) - 1;
    size_t             old_tot  = sizeof(rt_js_alloc_hdr_t) + hdr->size;
    size_t             new_tot  = sizeof(rt_js_alloc_hdr_t) + size;
    rt_js_alloc_hdr_t *next_hdr = (rt_js_alloc_hdr_t *)webr_budget_realloc(b, hdr, old_tot, new_tot);
    if (!next_hdr) {
        return NULL;
    }
    next_hdr->size = size;
    return (void *)(next_hdr + 1);
}

static size_t rt_js_malloc_usable_size(const void *ptr) {
    if (!ptr) {
        return 0;
    }
    const rt_js_alloc_hdr_t *hdr = ((const rt_js_alloc_hdr_t *)ptr) - 1;
    return hdr->size;
}

static const JSMallocFunctions rt_js_malloc_funcs = {
    rt_js_calloc,
    rt_js_malloc,
    rt_js_free,
    rt_js_realloc,
    rt_js_malloc_usable_size
};

static int rt_interrupt_handler(JSContext *ctx, void *opaque) {
    (void)ctx;
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)opaque;
    if (!jctx) {
        return 0;
    }
    if (jctx->env.loop && webr_loop_is_cancelled(jctx->env.loop)) {
        return 1;
    }
    if (jctx->deadline_ms > 0 && webr_now_ms() >= jctx->deadline_ms) {
        jctx->timed_out = true;
        return 1;
    }
    return 0;
}

/* ==========================================================================
 * Atom Table
 * ========================================================================== */

typedef struct rt_atom_entry {
    size_t      offset;
    const char *name;
} rt_atom_entry_t;

static const rt_atom_entry_t rt_atom_table[] = {
    { offsetof(webr_js_atoms_t, target),               "target" },
    { offsetof(webr_js_atoms_t, currentTarget),        "currentTarget" },
    { offsetof(webr_js_atoms_t, type),                 "type" },
    { offsetof(webr_js_atoms_t, bubbles),              "bubbles" },
    { offsetof(webr_js_atoms_t, cancelable),           "cancelable" },
    { offsetof(webr_js_atoms_t, composed),             "composed" },
    { offsetof(webr_js_atoms_t, defaultPrevented),     "defaultPrevented" },
    { offsetof(webr_js_atoms_t, isTrusted),            "isTrusted" },
    { offsetof(webr_js_atoms_t, eventPhase),           "eventPhase" },
    { offsetof(webr_js_atoms_t, detail),               "detail" },
    { offsetof(webr_js_atoms_t, data),                 "data" },
    { offsetof(webr_js_atoms_t, key),                  "key" },
    { offsetof(webr_js_atoms_t, code),                 "code" },
    { offsetof(webr_js_atoms_t, value),                "value" },
    { offsetof(webr_js_atoms_t, checked),              "checked" },
    { offsetof(webr_js_atoms_t, name),                 "name" },
    { offsetof(webr_js_atoms_t, description),          "description" },
    { offsetof(webr_js_atoms_t, inputSchema),          "inputSchema" },
    { offsetof(webr_js_atoms_t, outputSchema),         "outputSchema" },
    { offsetof(webr_js_atoms_t, annotations),          "annotations" },
    { offsetof(webr_js_atoms_t, readOnlyHint),         "readOnlyHint" },
    { offsetof(webr_js_atoms_t, untrustedContentHint), "untrustedContentHint" },
    { offsetof(webr_js_atoms_t, consequentialHint),    "consequentialHint" },
    { offsetof(webr_js_atoms_t, execute),              "execute" },
    { offsetof(webr_js_atoms_t, status),               "status" },
    { offsetof(webr_js_atoms_t, headers),              "headers" },
    { offsetof(webr_js_atoms_t, method),               "method" },
    { offsetof(webr_js_atoms_t, body),                 "body" },
    { offsetof(webr_js_atoms_t, signal),               "signal" },
    { offsetof(webr_js_atoms_t, message),              "message" },
    { offsetof(webr_js_atoms_t, stack),                "stack" },
    { offsetof(webr_js_atoms_t, then),                 "then" }
};

static void rt_init_atoms(webr_js_ctx_t *jctx) {
    uint8_t *base = (uint8_t *)&jctx->atoms;
    for (size_t i = 0; i < sizeof(rt_atom_table) / sizeof(rt_atom_table[0]); i++) {
        JSAtom *slot = (JSAtom *)(void *)(base + rt_atom_table[i].offset);
        *slot = JS_NewAtom(jctx->ctx, rt_atom_table[i].name);
    }
}

static void rt_free_atoms(webr_js_ctx_t *jctx) {
    uint8_t *base = (uint8_t *)&jctx->atoms;
    for (size_t i = 0; i < sizeof(rt_atom_table) / sizeof(rt_atom_table[0]); i++) {
        JSAtom *slot = (JSAtom *)(void *)(base + rt_atom_table[i].offset);
        if (*slot != JS_ATOM_NULL) {
            JS_FreeAtom(jctx->ctx, *slot);
            *slot = JS_ATOM_NULL;
        }
    }
}

/* ==========================================================================
 * Shared Diagnostics, Escalation, Deadline & Pinning Helpers
 * ========================================================================== */

webr_js_ctx_t *webr_js_from_ctx(JSContext *ctx) {
    return ctx ? (webr_js_ctx_t *)JS_GetContextOpaque(ctx) : NULL;
}

static void rt_append_js_error(webr_js_ctx_t *jctx, const char *msg) {
    if (!jctx || !msg || jctx->js_error_count >= WEBR_JS_MAX_ERRORS) {
        return;
    }
    char **next_arr = (char **)realloc(jctx->js_errors, (jctx->js_error_count + 1u) * sizeof(char *));
    if (!next_arr) {
        return;
    }
    jctx->js_errors = next_arr;
    char *copy = rt_strdup(msg);
    if (!copy) {
        return;
    }
    jctx->js_errors[jctx->js_error_count++] = copy;
}

static void rt_format_js_error(webr_js_ctx_t *jctx, JSValueConst exc, const char *where,
                               char *buf, size_t buf_cap) {
    JSContext  *ctx = jctx->ctx;
    const char *s   = JS_ToCString(ctx, exc);
    const char *st  = NULL;
    JSValue     stk = JS_UNDEFINED;

    if (JS_IsObject(exc)) {
        stk = JS_GetProperty(ctx, exc, jctx->atoms.stack);
        if (JS_IsString(stk)) {
            st = JS_ToCString(ctx, stk);
        }
    }

    if (st && st[0] != '\0') {
        const char *nl = strchr(st, '\n');
        size_t      sl = nl ? (size_t)(nl - st) : strlen(st);
        if (sl > 160u) {
            sl = 160u;
        }
        snprintf(buf, buf_cap, "%s: %s [%.*s]",
                 where ? where : "js", s ? s : "(exception)", (int)sl, st);
    } else {
        snprintf(buf, buf_cap, "%s: %s", where ? where : "js", s ? s : "(exception)");
    }

    if (st) {
        JS_FreeCString(ctx, st);
    }
    JS_FreeValue(ctx, stk);
    if (s) {
        JS_FreeCString(ctx, s);
    }
}

void webr_js_record_exception(webr_js_ctx_t *jctx, const char *where) {
    if (!jctx || !jctx->ctx) {
        return;
    }
    if (jctx->js_budget.oom_count > 0) {
        jctx->oom_hit = true;
    }
    JSValue exc = JS_GetException(jctx->ctx);
    if (JS_IsNull(exc) || JS_IsUndefined(exc)) {
        return;
    }
    char buf[512];
    rt_format_js_error(jctx, exc, where, buf, sizeof(buf));
    rt_append_js_error(jctx, buf);
    JS_FreeValue(jctx->ctx, exc);
}

static void rt_promise_rejection_tracker(JSContext *ctx, JSValueConst promise,
                                         JSValueConst reason, bool is_handled, void *opaque) {
    (void)ctx;
    (void)promise;
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)opaque;
    if (!jctx || is_handled) {
        return;
    }
    char buf[512];
    rt_format_js_error(jctx, reason, "unhandledrejection", buf, sizeof(buf));
    rt_append_js_error(jctx, buf);
}

void webr_js_record_missing_api(webr_js_ctx_t *jctx, const char *api_name) {
    if (!jctx || !api_name || api_name[0] == '\0') {
        return;
    }
    void     *cur   = NULL;
    uintptr_t count = 0;
    if (webr_map_get_cstr(&jctx->missing_api_hits, api_name, &cur)) {
        count = (uintptr_t)cur;
    }
    (void)webr_map_set_cstr(&jctx->missing_api_hits, api_name, (void *)(count + 1u), NULL);
}

void webr_js_set_escalation(webr_js_ctx_t *jctx, webr_escalation_reason_t reason, const char *detail) {
    if (!jctx || reason == WEBR_ESC_NONE) {
        return;
    }
    if (jctx->esc_reason == WEBR_ESC_NONE) {
        jctx->esc_reason = reason;
        free(jctx->esc_detail);
        jctx->esc_detail = detail ? rt_strdup(detail) : NULL;
    }
}

void webr_js_set_deadline(webr_js_ctx_t *jctx, uint32_t timeout_ms) {
    if (!jctx) {
        return;
    }
    jctx->timed_out = false;
    if (timeout_ms == 0) {
        jctx->deadline_ms = 0;
    } else {
        jctx->deadline_ms = webr_now_ms() + (uint64_t)timeout_ms;
    }
}

void webr_js_pin_node(webr_js_ctx_t *jctx, webr_node_id_t node_id) {
    if (!jctx || node_id == WEBR_NODE_ID_NULL) {
        return;
    }
    for (size_t i = jctx->pinned_count; i > 0; i--) {
        if (jctx->pinned_nodes[i - 1u] == node_id) {
            return;
        }
    }
    if (jctx->pinned_count >= WEBR_DOM_MAX_NODES) {
        return;
    }
    if (jctx->pinned_count == jctx->pinned_cap) {
        size_t next_cap = jctx->pinned_cap ? jctx->pinned_cap * 2u : 64u;
        if (next_cap > WEBR_DOM_MAX_NODES) {
            next_cap = WEBR_DOM_MAX_NODES;
        }
        webr_node_id_t *arr = (webr_node_id_t *)realloc(jctx->pinned_nodes, next_cap * sizeof(webr_node_id_t));
        if (!arr) {
            return;
        }
        jctx->pinned_nodes = arr;
        jctx->pinned_cap   = next_cap;
    }
    jctx->pinned_nodes[jctx->pinned_count++] = node_id;
    if (jctx->ctx && jctx->env.doc) {
        webr_node_slot_t *slot = webr_doc_resolve_id(jctx->env.doc, node_id);
        if (slot && slot->js_wrapper) {
            (void)JS_DupValue(jctx->ctx, JS_MKPTR(JS_TAG_OBJECT, slot->js_wrapper));
        }
    }
}

void webr_js_notify_url_change(webr_js_ctx_t *jctx, const char *new_url) {
    if (!jctx || !new_url) {
        return;
    }
    char *copy = rt_strdup(new_url);
    if (!copy) {
        return;
    }
    free(jctx->current_url);
    jctx->current_url  = copy;
    jctx->env.page_url = copy;
    if (jctx->env.on_url_changed) {
        jctx->env.on_url_changed(jctx->env.page_ud, copy);
    }
}

bool webr_js_take_nav_intent(webr_js_ctx_t *jctx, webr_js_nav_intent_t *out_intent) {
    if (!jctx || !out_intent || !jctx->nav_intent.pending) {
        return false;
    }
    *out_intent = jctx->nav_intent;
    memset(&jctx->nav_intent, 0, sizeof(jctx->nav_intent));
    return true;
}

void webr_js_nav_intent_free(webr_js_nav_intent_t *intent) {
    if (!intent) {
        return;
    }
    free(intent->url);
    free(intent->method);
    free(intent->content_type);
    free(intent->body);
    memset(intent, 0, sizeof(*intent));
}

webr_escalation_reason_t webr_js_escalation_reason(const webr_js_ctx_t *jctx, const char **out_detail) {
    if (!jctx) {
        if (out_detail) {
            *out_detail = NULL;
        }
        return WEBR_ESC_NONE;
    }
    if (out_detail) {
        *out_detail = jctx->esc_detail;
    }
    return jctx->esc_reason;
}

size_t webr_js_inflight_fetches(const webr_js_ctx_t *jctx) {
    return jctx ? jctx->inflight_fetches : 0u;
}

bool webr_js_has_transient_activation(const webr_js_ctx_t *jctx) {
    if (!jctx || jctx->user_activation_until_ms == 0) {
        return false;
    }
    return webr_now_ms() <= jctx->user_activation_until_ms;
}

void webr_js_activate_user(webr_js_ctx_t *jctx) {
    if (jctx) {
        jctx->user_activation_until_ms = webr_now_ms() + WEBR_JS_ACTIVATION_MS;
    }
}

static void rt_sbuf_append_json_str(webr_sbuf_t *sb, const char *s, size_t len) {
    (void)webr_sbuf_append_char(sb, '"');
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':  (void)webr_sbuf_append(sb, "\\\"", 2u); break;
        case '\\': (void)webr_sbuf_append(sb, "\\\\", 2u); break;
        case '\b': (void)webr_sbuf_append(sb, "\\b", 2u);  break;
        case '\f': (void)webr_sbuf_append(sb, "\\f", 2u);  break;
        case '\n': (void)webr_sbuf_append(sb, "\\n", 2u);  break;
        case '\r': (void)webr_sbuf_append(sb, "\\r", 2u);  break;
        case '\t': (void)webr_sbuf_append(sb, "\\t", 2u);  break;
        default:
            if (c < 0x20u) {
                (void)webr_sbuf_appendf(sb, "\\u%04x", (unsigned int)c);
            } else {
                (void)webr_sbuf_append_char(sb, (char)c);
            }
            break;
        }
    }
    (void)webr_sbuf_append_char(sb, '"');
}

/* Note: webr_js_diagnostics_json is defined in webr_js_webapi.c */

/* ==========================================================================
 * Structured Clone Helper (used by structuredClone & MessagePort.postMessage)
 * ========================================================================== */

static JSValue rt_structured_clone_val(JSContext *ctx, JSValueConst val) {
    if (JS_IsNull(val) || JS_IsUndefined(val) || JS_IsBool(val) ||
        JS_IsNumber(val) || JS_IsString(val) || JS_IsBigInt(val)) {
        return JS_DupValue(ctx, val);
    }
    if (JS_IsFunction(ctx, val) || JS_IsSymbol(val)) {
        return JS_ThrowDOMException(ctx, "DataCloneError", "Value cannot be cloned");
    }

    size_t   len = 0;
    uint8_t *buf = JS_WriteObject(ctx, &len, val, JS_WRITE_OBJ_REFERENCE);
    if (!buf) {
        JSValue exc = JS_GetException(ctx);
        JS_FreeValue(ctx, exc);
        return JS_ThrowDOMException(ctx, "DataCloneError", "Value cannot be cloned");
    }
    JSValue cloned = JS_ReadObject(ctx, buf, len, JS_READ_OBJ_REFERENCE);
    js_free(ctx, buf);
    return cloned;
}

static JSValue js_structured_clone(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 1) {
        return JS_ThrowTypeError(ctx, "structuredClone requires 1 argument");
    }
    return rt_structured_clone_val(ctx, argv[0]);
}

/* ==========================================================================
 * Timers, rAF, queueMicrotask & P0 MessageChannel / MessagePort
 * ========================================================================== */

typedef enum rt_timer_kind {
    RT_TIMER_TIMEOUT  = 0,
    RT_TIMER_INTERVAL = 1,
    RT_TIMER_RAF      = 2,
    RT_TIMER_PORT_MSG = 3
} rt_timer_kind_t;

struct webr_js_timer {
    webr_js_ctx_t        *jctx;
    rt_timer_kind_t       kind;
    uint32_t              js_id;
    uintptr_t             msg_token;
    webr_timer_id_t       loop_timer_id;
    JSValue               fn;      /* callback or target MessagePort */
    JSValue              *args;    /* extra args or cloned message data */
    int                   argc;
    char                 *code;    /* string-form setTimeout/setInterval */
    bool                  in_callback;
    bool                  cancelled;
    struct webr_js_timer *next;
};

/* Global mutex-protected token table for UAF-free & leak-free P1 MessagePort delivery */
typedef struct rt_msg_token_entry {
    uintptr_t                  token;
    webr_js_timer_t           *timer;
    struct rt_msg_token_entry *next;
} rt_msg_token_entry_t;

static webr_mutex_t          g_msg_tok_mu   = WEBR_MUTEX_INITIALIZER;
static uintptr_t             g_msg_tok_seq  = 1u;
static rt_msg_token_entry_t *g_msg_tok_head = NULL;

static uintptr_t rt_msg_token_register(webr_js_timer_t *t) {
    rt_msg_token_entry_t *e = (rt_msg_token_entry_t *)malloc(sizeof(*e));
    if (!e) {
        return 0;
    }
    webr_mutex_lock(&g_msg_tok_mu);
    uintptr_t tok = g_msg_tok_seq++;
    if (tok == 0) {
        tok = g_msg_tok_seq++;
    }
    e->token       = tok;
    e->timer       = t;
    e->next        = g_msg_tok_head;
    g_msg_tok_head = e;
    webr_mutex_unlock(&g_msg_tok_mu);
    return tok;
}

static webr_js_timer_t *rt_msg_token_take(uintptr_t tok) {
    webr_js_timer_t *found = NULL;
    webr_mutex_lock(&g_msg_tok_mu);
    rt_msg_token_entry_t **pp = &g_msg_tok_head;
    while (*pp) {
        if ((*pp)->token == tok) {
            rt_msg_token_entry_t *e = *pp;
            *pp   = e->next;
            found = e->timer;
            free(e);
            break;
        }
        pp = &(*pp)->next;
    }
    webr_mutex_unlock(&g_msg_tok_mu);
    return found;
}

static void rt_timer_unlink(webr_js_ctx_t *jctx, webr_js_timer_t *t) {
    webr_js_timer_t **pp = &jctx->timers;
    while (*pp) {
        if (*pp == t) {
            *pp = t->next;
            t->next = NULL;
            return;
        }
        pp = &(*pp)->next;
    }
}

static void rt_timer_free(webr_js_ctx_t *jctx, webr_js_timer_t *t) {
    if (!t) {
        return;
    }
    if (t->msg_token != 0) {
        (void)rt_msg_token_take(t->msg_token);
        t->msg_token = 0;
    }
    if (t->loop_timer_id != 0 && jctx && jctx->env.loop) {
        (void)webr_loop_timer_cancel(jctx->env.loop, t->loop_timer_id);
        t->loop_timer_id = 0;
    }
    if (jctx && jctx->ctx) {
        JS_FreeValue(jctx->ctx, t->fn);
        for (int i = 0; i < t->argc; i++) {
            JS_FreeValue(jctx->ctx, t->args[i]);
        }
    }
    free(t->args);
    free(t->code);
    free(t);
}

void webr_js_cleanup_runtime_timers(webr_js_ctx_t *jctx) {
    if (!jctx) {
        return;
    }
    while (jctx->timers) {
        webr_js_timer_t *t = jctx->timers;
        jctx->timers       = t->next;
        t->next            = NULL;
        rt_timer_free(jctx, t);
    }
}

static void rt_timer_cb(webr_timer_id_t loop_id, void *ud) {
    (void)loop_id;
    webr_js_timer_t *t = (webr_js_timer_t *)ud;
    if (!t || !t->jctx || !t->jctx->ctx) {
        return;
    }
    webr_js_ctx_t *jctx = t->jctx;
    JSContext     *ctx  = jctx->ctx;

    uint64_t prev_deadline = jctx->deadline_ms;
    bool     prev_timed_out = jctx->timed_out;
    if (jctx->deadline_ms == 0) {
        webr_js_set_deadline(jctx, jctx->env.exec_timeout_ms ? jctx->env.exec_timeout_ms : WEBR_JS_DEFAULT_TIMEOUT_MS);
    }

    bool is_repeat = (t->kind == RT_TIMER_INTERVAL);
    if (!is_repeat) {
        t->loop_timer_id = 0;
        rt_timer_unlink(jctx, t);
    }

    t->in_callback = true;
    JSValue ret    = JS_UNDEFINED;
    if (t->kind == RT_TIMER_RAF) {
        JSValue ts = JS_NewFloat64(ctx, webr_now_coarsened_ms(jctx->origin_us));
        ret        = JS_Call(ctx, t->fn, jctx->window_obj, 1, &ts);
        JS_FreeValue(ctx, ts);
    } else if (t->code) {
        ret = JS_Eval(ctx, t->code, strlen(t->code), "<timer>", JS_EVAL_TYPE_GLOBAL);
    } else if (JS_IsFunction(ctx, t->fn)) {
        ret = JS_Call(ctx, t->fn, jctx->window_obj, t->argc, (JSValueConst *)t->args);
    }
    if (JS_IsException(ret)) {
        webr_js_record_exception(jctx, t->kind == RT_TIMER_RAF ? "rAF" : "timer");
    } else {
        JS_FreeValue(ctx, ret);
    }
    t->in_callback = false;

    if (prev_deadline == 0) {
        jctx->deadline_ms = 0;
        jctx->timed_out   = prev_timed_out;
    }

    if (!is_repeat || t->cancelled) {
        if (is_repeat) {
            rt_timer_unlink(jctx, t);
        }
        rt_timer_free(jctx, t);
    }
}

static JSValue rt_schedule_timer(JSContext *ctx, int argc, JSValueConst *argv, rt_timer_kind_t kind) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.loop || argc < 1) {
        return JS_NewUint32(ctx, 0);
    }

    webr_js_timer_t *t = (webr_js_timer_t *)calloc(1u, sizeof(*t));
    if (!t) {
        return JS_ThrowOutOfMemory(ctx);
    }
    t->jctx = jctx;
    t->kind = kind;
    t->fn   = JS_UNDEFINED;

    if (kind == RT_TIMER_RAF) {
        if (!JS_IsFunction(ctx, argv[0])) {
            free(t);
            return JS_ThrowTypeError(ctx, "requestAnimationFrame callback must be a function");
        }
        t->fn = JS_DupValue(ctx, argv[0]);
    } else if (JS_IsFunction(ctx, argv[0])) {
        t->fn = JS_DupValue(ctx, argv[0]);
        if (argc > 2) {
            t->argc = argc - 2;
            t->args = (JSValue *)malloc((size_t)t->argc * sizeof(JSValue));
            if (!t->args) {
                rt_timer_free(jctx, t);
                return JS_ThrowOutOfMemory(ctx);
            }
            for (int i = 0; i < t->argc; i++) {
                t->args[i] = JS_DupValue(ctx, argv[i + 2]);
            }
        }
    } else {
        const char *code = JS_ToCString(ctx, argv[0]);
        if (!code) {
            rt_timer_free(jctx, t);
            return JS_EXCEPTION;
        }
        t->code = rt_strdup(code);
        JS_FreeCString(ctx, code);
        if (!t->code) {
            rt_timer_free(jctx, t);
            return JS_ThrowOutOfMemory(ctx);
        }
    }

    uint64_t delay_ms  = (kind == RT_TIMER_RAF) ? WEBR_JS_RAF_DELAY_MS : 0u;
    uint64_t repeat_ms = 0u;
    if (kind != RT_TIMER_RAF && argc >= 2 && !JS_IsUndefined(argv[1])) {
        double d = 0.0;
        if (JS_ToFloat64(ctx, &d, argv[1]) == 0 && !isnan(d) && d > 0.0) {
            if (d > 2147483647.0) {
                d = 2147483647.0;
            }
            delay_ms = (uint64_t)d;
        }
    }
    if (kind == RT_TIMER_INTERVAL) {
        repeat_ms = delay_ms > 0 ? delay_ms : 1u;
    }

    if (++jctx->next_js_timer_id == 0) {
        jctx->next_js_timer_id = 1u;
    }
    t->js_id         = jctx->next_js_timer_id;
    t->loop_timer_id = webr_loop_timer_add(jctx->env.loop, delay_ms, repeat_ms, rt_timer_cb, t);
    if (t->loop_timer_id == 0) {
        rt_timer_free(jctx, t);
        return JS_NewUint32(ctx, 0);
    }

    t->next      = jctx->timers;
    jctx->timers = t;
    return JS_NewUint32(ctx, t->js_id);
}

static JSValue js_set_timeout(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    return rt_schedule_timer(ctx, argc, argv, RT_TIMER_TIMEOUT);
}

static JSValue js_set_interval(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    return rt_schedule_timer(ctx, argc, argv, RT_TIMER_INTERVAL);
}

static JSValue js_raf(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    return rt_schedule_timer(ctx, argc, argv, RT_TIMER_RAF);
}

static JSValue js_clear_timer(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || argc < 1) {
        return JS_UNDEFINED;
    }
    uint32_t id = 0;
    if (JS_ToUint32(ctx, &id, argv[0]) != 0 || id == 0) {
        return JS_UNDEFINED;
    }
    for (webr_js_timer_t *t = jctx->timers; t; t = t->next) {
        if (t->kind != RT_TIMER_PORT_MSG && t->js_id == id) {
            if (t->in_callback) {
                t->cancelled = true;
            } else {
                rt_timer_unlink(jctx, t);
                rt_timer_free(jctx, t);
            }
            break;
        }
    }
    return JS_UNDEFINED;
}

static JSValue rt_microtask_job(JSContext *ctx, int argc, JSValueConst *argv) {
    if (argc >= 1 && JS_IsFunction(ctx, argv[0])) {
        JSValue r = JS_Call(ctx, argv[0], JS_UNDEFINED, 0, NULL);
        if (JS_IsException(r)) {
            return JS_EXCEPTION;
        }
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}

static JSValue js_queue_microtask(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "queueMicrotask requires a function");
    }
    if (JS_EnqueueJob(ctx, rt_microtask_job, 1, &argv[0]) < 0) {
        return JS_EXCEPTION;
    }
    return JS_UNDEFINED;
}

/* --- P0 MessageChannel & MessagePort (React 18+ scheduler) --- */

typedef struct rt_msg_port {
    JSValue peer;
    JSValue onmessage;
    bool    started;
    bool    closed;
} rt_msg_port_t;

typedef struct rt_msg_channel {
    JSValue port1;
    JSValue port2;
} rt_msg_channel_t;

static void rt_port_finalizer(JSRuntime *rt, JSValueConst val) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetRuntimeOpaque(rt);
    if (!jctx) {
        return;
    }
    rt_msg_port_t *p = (rt_msg_port_t *)JS_GetOpaque(val, jctx->classes[WEBR_CLS_MESSAGE_PORT]);
    if (!p) {
        return;
    }
    JS_FreeValueRT(rt, p->peer);
    JS_FreeValueRT(rt, p->onmessage);
    free(p);
}

static void rt_port_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetRuntimeOpaque(rt);
    if (!jctx) {
        return;
    }
    rt_msg_port_t *p = (rt_msg_port_t *)JS_GetOpaque(val, jctx->classes[WEBR_CLS_MESSAGE_PORT]);
    if (!p) {
        return;
    }
    JS_MarkValue(rt, p->peer, mark_func);
    JS_MarkValue(rt, p->onmessage, mark_func);
}

static void rt_channel_finalizer(JSRuntime *rt, JSValueConst val) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetRuntimeOpaque(rt);
    if (!jctx) {
        return;
    }
    rt_msg_channel_t *ch = (rt_msg_channel_t *)JS_GetOpaque(val, jctx->classes[WEBR_CLS_MESSAGE_CHANNEL]);
    if (!ch) {
        return;
    }
    JS_FreeValueRT(rt, ch->port1);
    JS_FreeValueRT(rt, ch->port2);
    free(ch);
}

static void rt_channel_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetRuntimeOpaque(rt);
    if (!jctx) {
        return;
    }
    rt_msg_channel_t *ch = (rt_msg_channel_t *)JS_GetOpaque(val, jctx->classes[WEBR_CLS_MESSAGE_CHANNEL]);
    if (!ch) {
        return;
    }
    JS_MarkValue(rt, ch->port1, mark_func);
    JS_MarkValue(rt, ch->port2, mark_func);
}

static void rt_port_deliver_task(void *ud) {
    uintptr_t        tok = (uintptr_t)ud;
    webr_js_timer_t *t   = rt_msg_token_take(tok);
    if (!t || !t->jctx || !t->jctx->ctx) {
        return;
    }
    webr_js_ctx_t *jctx = t->jctx;
    JSContext     *ctx  = jctx->ctx;
    t->msg_token        = 0;
    rt_timer_unlink(jctx, t);

    rt_msg_port_t *peer = (rt_msg_port_t *)JS_GetOpaque(t->fn, jctx->classes[WEBR_CLS_MESSAGE_PORT]);
    if (peer && !peer->closed) {
        uint64_t prev_deadline  = jctx->deadline_ms;
        bool     prev_timed_out = jctx->timed_out;
        if (jctx->deadline_ms == 0) {
            webr_js_set_deadline(jctx, jctx->env.exec_timeout_ms ? jctx->env.exec_timeout_ms : WEBR_JS_DEFAULT_TIMEOUT_MS);
        }

        JSValue me_ctor = JS_GetPropertyStr(ctx, jctx->window_obj, "MessageEvent");
        JSValue init    = JS_NewObject(ctx);
        JSValue data_v  = (t->argc >= 1) ? JS_DupValue(ctx, t->args[0]) : JS_NULL;
        (void)JS_SetProperty(ctx, init, jctx->atoms.data, data_v);
        JSValue type_v  = JS_NewString(ctx, "message");
        JSValue cargs[2];
        cargs[0] = type_v;
        cargs[1] = init;

        JSValue ev = JS_IsConstructor(ctx, me_ctor)
                         ? JS_CallConstructor(ctx, me_ctor, 2, cargs)
                         : webr_js_new_event(jctx, "message", false, false, false, true);
        JS_FreeValue(ctx, type_v);
        JS_FreeValue(ctx, init);
        JS_FreeValue(ctx, me_ctor);

        if (JS_IsException(ev)) {
            webr_js_record_exception(jctx, "MessagePort");
        } else {
            JSValueConst darg = ev;
            JSValue      dr   = webr_js_et_dispatch_event(ctx, t->fn, 1, &darg);
            if (JS_IsException(dr)) {
                webr_js_record_exception(jctx, "MessagePort.onmessage");
            } else {
                JS_FreeValue(ctx, dr);
            }
            JS_FreeValue(ctx, ev);
        }

        if (prev_deadline == 0) {
            jctx->deadline_ms = 0;
            jctx->timed_out   = prev_timed_out;
        }
    }

    rt_timer_free(jctx, t);
}

static JSValue js_port_post_message(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.loop) {
        return JS_UNDEFINED;
    }
    rt_msg_port_t *p = (rt_msg_port_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_MESSAGE_PORT]);
    if (!p) {
        return JS_EXCEPTION;
    }
    if (p->closed || !JS_IsObject(p->peer)) {
        return JS_UNDEFINED;
    }

    JSValue cloned = (argc >= 1) ? rt_structured_clone_val(ctx, argv[0]) : JS_UNDEFINED;
    if (JS_IsException(cloned)) {
        return JS_EXCEPTION;
    }

    webr_js_timer_t *t = (webr_js_timer_t *)calloc(1u, sizeof(*t));
    if (!t) {
        JS_FreeValue(ctx, cloned);
        return JS_ThrowOutOfMemory(ctx);
    }
    t->jctx = jctx;
    t->kind = RT_TIMER_PORT_MSG;
    t->fn   = JS_DupValue(ctx, p->peer);
    t->argc = 1;
    t->args = (JSValue *)malloc(sizeof(JSValue));
    if (!t->args) {
        JS_FreeValue(ctx, cloned);
        rt_timer_free(jctx, t);
        return JS_ThrowOutOfMemory(ctx);
    }
    t->args[0] = cloned;

    t->msg_token = rt_msg_token_register(t);
    if (t->msg_token == 0 ||
        !webr_loop_post_task(jctx->env.loop, WEBR_TASK_P1_CHANNEL, rt_port_deliver_task, (void *)t->msg_token)) {
        rt_timer_free(jctx, t);
        return JS_ThrowOutOfMemory(ctx);
    }

    t->next      = jctx->timers;
    jctx->timers = t;
    return JS_UNDEFINED;
}

static JSValue js_port_start(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc;
    (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) {
        return JS_UNDEFINED;
    }
    rt_msg_port_t *p = (rt_msg_port_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_MESSAGE_PORT]);
    if (!p) {
        return JS_EXCEPTION;
    }
    p->started = true;
    return JS_UNDEFINED;
}

static JSValue js_port_close(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc;
    (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) {
        return JS_UNDEFINED;
    }
    rt_msg_port_t *p = (rt_msg_port_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_MESSAGE_PORT]);
    if (!p) {
        return JS_EXCEPTION;
    }
    p->closed = true;
    JS_FreeValue(ctx, p->peer);
    p->peer = JS_NULL;
    return JS_UNDEFINED;
}

static JSValue js_port_get_onmessage(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) {
        return JS_NULL;
    }
    rt_msg_port_t *p = (rt_msg_port_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_MESSAGE_PORT]);
    if (!p) {
        return JS_EXCEPTION;
    }
    return JS_DupValue(ctx, p->onmessage);
}

static JSValue js_port_set_onmessage(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) {
        return JS_UNDEFINED;
    }
    rt_msg_port_t *p = (rt_msg_port_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_MESSAGE_PORT]);
    if (!p) {
        return JS_EXCEPTION;
    }
    JS_FreeValue(ctx, p->onmessage);
    p->onmessage = JS_IsFunction(ctx, val) ? JS_DupValue(ctx, val) : JS_NULL;
    p->started   = true;
    return JS_UNDEFINED;
}

static JSValue js_channel_get_port(JSContext *ctx, JSValueConst this_val, int magic) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) {
        return JS_UNDEFINED;
    }
    rt_msg_channel_t *ch = (rt_msg_channel_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_MESSAGE_CHANNEL]);
    if (!ch) {
        return JS_EXCEPTION;
    }
    return JS_DupValue(ctx, magic == 0 ? ch->port1 : ch->port2);
}

static JSValue rt_new_port(webr_js_ctx_t *jctx) {
    JSValue obj = JS_NewObjectProtoClass(jctx->ctx, jctx->protos[WEBR_CLS_MESSAGE_PORT],
                                         jctx->classes[WEBR_CLS_MESSAGE_PORT]);
    if (JS_IsException(obj)) {
        return JS_EXCEPTION;
    }
    rt_msg_port_t *p = (rt_msg_port_t *)calloc(1u, sizeof(*p));
    if (!p) {
        JS_FreeValue(jctx->ctx, obj);
        return JS_ThrowOutOfMemory(jctx->ctx);
    }
    p->peer      = JS_NULL;
    p->onmessage = JS_NULL;
    JS_SetOpaque(obj, p);
    return obj;
}

static JSValue js_message_channel_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    (void)argc;
    (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) {
        return JS_EXCEPTION;
    }
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    if (!JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = JS_DupValue(ctx, jctx->protos[WEBR_CLS_MESSAGE_CHANNEL]);
    }
    JSValue obj = JS_NewObjectProtoClass(ctx, proto, jctx->classes[WEBR_CLS_MESSAGE_CHANNEL]);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) {
        return JS_EXCEPTION;
    }

    JSValue p1 = rt_new_port(jctx);
    JSValue p2 = rt_new_port(jctx);
    if (JS_IsException(p1) || JS_IsException(p2)) {
        JS_FreeValue(ctx, p1);
        JS_FreeValue(ctx, p2);
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }

    rt_msg_port_t *d1 = (rt_msg_port_t *)JS_GetOpaque(p1, jctx->classes[WEBR_CLS_MESSAGE_PORT]);
    rt_msg_port_t *d2 = (rt_msg_port_t *)JS_GetOpaque(p2, jctx->classes[WEBR_CLS_MESSAGE_PORT]);
    d1->peer = JS_DupValue(ctx, p2);
    d2->peer = JS_DupValue(ctx, p1);

    rt_msg_channel_t *ch = (rt_msg_channel_t *)calloc(1u, sizeof(*ch));
    if (!ch) {
        JS_FreeValue(ctx, p1);
        JS_FreeValue(ctx, p2);
        JS_FreeValue(ctx, obj);
        return JS_ThrowOutOfMemory(ctx);
    }
    ch->port1 = p1;
    ch->port2 = p2;
    JS_SetOpaque(obj, ch);
    return obj;
}

static const JSCFunctionListEntry rt_port_proto_funcs[] = {
    JS_CFUNC_DEF("postMessage", 1, js_port_post_message),
    JS_CFUNC_DEF("start", 0, js_port_start),
    JS_CFUNC_DEF("close", 0, js_port_close),
    JS_CGETSET_DEF("onmessage", js_port_get_onmessage, js_port_set_onmessage)
};

static const JSCFunctionListEntry rt_channel_proto_funcs[] = {
    JS_CGETSET_MAGIC_DEF("port1", js_channel_get_port, NULL, 0),
    JS_CGETSET_MAGIC_DEF("port2", js_channel_get_port, NULL, 1)
};

/* ==========================================================================
 * MutationObserver
 * ========================================================================== */

typedef struct rt_mo_target {
    webr_node_id_t       target_id;
    bool                 child_list;
    bool                 attributes;
    bool                 character_data;
    bool                 subtree;
    bool                 attr_old_value;
    bool                 char_old_value;
    char               **attr_filter;
    size_t               attr_filter_count;
    struct rt_mo_target *next;
} rt_mo_target_t;

typedef struct rt_mo_record {
    webr_mut_kind_t      kind;
    webr_node_id_t       target_id;
    webr_node_id_t       related_id;
    char                *attr_name;
    char                *old_val;
    struct rt_mo_record *next;
} rt_mo_record_t;

struct webr_js_mut_obs {
    webr_js_ctx_t          *jctx;
    JSValue                 callback;
    JSValue                 pinned_self;
    rt_mo_target_t         *targets;
    rt_mo_record_t         *rec_head;
    rt_mo_record_t         *rec_tail;
    size_t                  rec_count;
    bool                    registered;
    struct webr_js_mut_obs *next;
};

static void rt_mo_free_target(rt_mo_target_t *t) {
    if (!t) {
        return;
    }
    for (size_t i = 0; i < t->attr_filter_count; i++) {
        free(t->attr_filter[i]);
    }
    free(t->attr_filter);
    free(t);
}

static void rt_mo_clear_targets(webr_js_mut_obs_t *obs) {
    while (obs->targets) {
        rt_mo_target_t *t = obs->targets;
        obs->targets      = t->next;
        rt_mo_free_target(t);
    }
}

static void rt_mo_clear_records(webr_js_mut_obs_t *obs) {
    while (obs->rec_head) {
        rt_mo_record_t *r = obs->rec_head;
        obs->rec_head     = r->next;
        free(r->attr_name);
        free(r->old_val);
        free(r);
    }
    obs->rec_tail  = NULL;
    obs->rec_count = 0;
}

static void rt_mo_unlink(webr_js_ctx_t *jctx, webr_js_mut_obs_t *obs) {
    if (!jctx || !obs->registered) {
        return;
    }
    webr_js_mut_obs_t **pp = &jctx->mut_observers;
    while (*pp) {
        if (*pp == obs) {
            *pp             = obs->next;
            obs->next       = NULL;
            obs->registered = false;
            return;
        }
        pp = &(*pp)->next;
    }
    obs->registered = false;
}

static void rt_mo_finalizer(JSRuntime *rt, JSValueConst val) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetRuntimeOpaque(rt);
    if (!jctx) {
        return;
    }
    webr_js_mut_obs_t *obs = (webr_js_mut_obs_t *)JS_GetOpaque(val, jctx->classes[WEBR_CLS_MUTATION_OBSERVER]);
    if (!obs) {
        return;
    }
    if (obs->jctx) {
        rt_mo_unlink(obs->jctx, obs);
    }
    rt_mo_clear_targets(obs);
    rt_mo_clear_records(obs);
    JS_FreeValueRT(rt, obs->callback);
    JS_FreeValueRT(rt, obs->pinned_self);
    free(obs);
}

static void rt_mo_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetRuntimeOpaque(rt);
    if (!jctx) {
        return;
    }
    webr_js_mut_obs_t *obs = (webr_js_mut_obs_t *)JS_GetOpaque(val, jctx->classes[WEBR_CLS_MUTATION_OBSERVER]);
    if (!obs) {
        return;
    }
    JS_MarkValue(rt, obs->callback, mark_func);
    JS_MarkValue(rt, obs->pinned_self, mark_func);
}

static JSValue rt_mo_records_to_js(webr_js_ctx_t *jctx, webr_js_mut_obs_t *obs) {
    JSContext *ctx = jctx->ctx;
    JSValue    arr = JS_NewArray(ctx);
    uint32_t   idx = 0;

    while (obs->rec_head) {
        rt_mo_record_t *r = obs->rec_head;
        obs->rec_head     = r->next;

        JSValue rec = JS_NewObject(ctx);
        const char *type_str = "childList";
        if (r->kind == WEBR_MUT_ATTR) {
            type_str = "attributes";
        } else if (r->kind == WEBR_MUT_TEXT) {
            type_str = "characterData";
        }
        (void)JS_SetProperty(ctx, rec, jctx->atoms.type, JS_NewString(ctx, type_str));

        webr_node_slot_t *tslot = jctx->env.doc ? webr_doc_resolve_id(jctx->env.doc, r->target_id) : NULL;
        JSValue           tval  = (tslot && tslot->lxb_node) ? webr_js_wrap_node(jctx, tslot->lxb_node) : JS_NULL;
        (void)JS_SetProperty(ctx, rec, jctx->atoms.target, tval);

        JSValue added   = JS_NewArray(ctx);
        JSValue removed = JS_NewArray(ctx);
        if (r->kind == WEBR_MUT_CHILD_ADD || r->kind == WEBR_MUT_CHILD_REM) {
            webr_node_slot_t *rslot = jctx->env.doc ? webr_doc_resolve_id(jctx->env.doc, r->related_id) : NULL;
            if (rslot && rslot->lxb_node) {
                JSValue rv = webr_js_wrap_node(jctx, rslot->lxb_node);
                (void)JS_SetPropertyUint32(ctx, r->kind == WEBR_MUT_CHILD_ADD ? added : removed, 0, rv);
            }
        }
        (void)JS_SetPropertyStr(ctx, rec, "addedNodes", added);
        (void)JS_SetPropertyStr(ctx, rec, "removedNodes", removed);
        (void)JS_SetPropertyStr(ctx, rec, "previousSibling", JS_NULL);
        (void)JS_SetPropertyStr(ctx, rec, "nextSibling", JS_NULL);
        (void)JS_SetPropertyStr(ctx, rec, "attributeName",
                                r->attr_name ? JS_NewString(ctx, r->attr_name) : JS_NULL);
        (void)JS_SetPropertyStr(ctx, rec, "attributeNamespace", JS_NULL);
        (void)JS_SetPropertyStr(ctx, rec, "oldValue",
                                r->old_val ? JS_NewString(ctx, r->old_val) : JS_NULL);

        (void)JS_SetPropertyUint32(ctx, arr, idx++, rec);
        free(r->attr_name);
        free(r->old_val);
        free(r);
    }
    obs->rec_tail  = NULL;
    obs->rec_count = 0;
    return arr;
}

static JSValue js_mo_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) {
        return JS_EXCEPTION;
    }
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "MutationObserver callback must be a function");
    }
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    if (!JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = JS_DupValue(ctx, jctx->protos[WEBR_CLS_MUTATION_OBSERVER]);
    }
    JSValue obj = JS_NewObjectProtoClass(ctx, proto, jctx->classes[WEBR_CLS_MUTATION_OBSERVER]);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) {
        return JS_EXCEPTION;
    }

    webr_js_mut_obs_t *obs = (webr_js_mut_obs_t *)calloc(1u, sizeof(*obs));
    if (!obs) {
        JS_FreeValue(ctx, obj);
        return JS_ThrowOutOfMemory(ctx);
    }
    obs->jctx        = jctx;
    obs->callback    = JS_DupValue(ctx, argv[0]);
    obs->pinned_self = JS_UNDEFINED;
    JS_SetOpaque(obj, obs);
    return obj;
}

static bool rt_opt_bool(JSContext *ctx, JSValueConst obj, const char *prop, bool *out_present) {
    JSValue v = JS_GetPropertyStr(ctx, obj, prop);
    if (JS_IsUndefined(v)) {
        if (out_present) {
            *out_present = false;
        }
        return false;
    }
    if (out_present) {
        *out_present = true;
    }
    int b = JS_ToBool(ctx, v);
    JS_FreeValue(ctx, v);
    return b > 0;
}

static JSValue js_mo_observe(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.doc) {
        return JS_UNDEFINED;
    }
    webr_js_mut_obs_t *obs = (webr_js_mut_obs_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_MUTATION_OBSERVER]);
    if (!obs) {
        return JS_EXCEPTION;
    }
    if (argc < 2 || !JS_IsObject(argv[1])) {
        return JS_ThrowTypeError(ctx, "MutationObserver.observe requires (target, options)");
    }
    lxb_dom_node_t *node = webr_js_unwrap_node(ctx, argv[0]);
    if (!node) {
        return JS_ThrowTypeError(ctx, "MutationObserver.observe target must be a Node");
    }
    webr_node_id_t tid = webr_doc_id_for_lxb(jctx->env.doc, node);
    if (tid == WEBR_NODE_ID_NULL) {
        return JS_ThrowTypeError(ctx, "MutationObserver target is invalid");
    }

    bool attr_pres = false;
    bool char_pres = false;
    bool child_l   = rt_opt_bool(ctx, argv[1], "childList", NULL);
    bool attrs     = rt_opt_bool(ctx, argv[1], "attributes", &attr_pres);
    bool chardata  = rt_opt_bool(ctx, argv[1], "characterData", &char_pres);
    bool subtree   = rt_opt_bool(ctx, argv[1], "subtree", NULL);
    bool attr_old  = rt_opt_bool(ctx, argv[1], "attributeOldValue", NULL);
    bool char_old  = rt_opt_bool(ctx, argv[1], "characterDataOldValue", NULL);

    JSValue filter_val = JS_GetPropertyStr(ctx, argv[1], "attributeFilter");
    bool    has_filter = JS_IsObject(filter_val);
    if ((attr_old || has_filter) && !attr_pres) {
        attrs = true;
    }
    if (char_old && !char_pres) {
        chardata = true;
    }
    if (!child_l && !attrs && !chardata) {
        JS_FreeValue(ctx, filter_val);
        return JS_ThrowTypeError(ctx, "MutationObserver options must observe childList, attributes, or characterData");
    }

    rt_mo_target_t *t = (rt_mo_target_t *)calloc(1u, sizeof(*t));
    if (!t) {
        JS_FreeValue(ctx, filter_val);
        return JS_ThrowOutOfMemory(ctx);
    }
    t->target_id      = tid;
    t->child_list     = child_l;
    t->attributes     = attrs;
    t->character_data = chardata;
    t->subtree        = subtree;
    t->attr_old_value = attr_old;
    t->char_old_value = char_old;

    if (has_filter) {
        int64_t flen = 0;
        if (JS_GetLength(ctx, filter_val, &flen) == 0 && flen > 0) {
            if (flen > 256) {
                flen = 256;
            }
            t->attr_filter = (char **)calloc((size_t)flen, sizeof(char *));
            if (t->attr_filter) {
                for (int64_t i = 0; i < flen; i++) {
                    JSValue     item = JS_GetPropertyInt64(ctx, filter_val, i);
                    const char *s    = JS_ToCString(ctx, item);
                    if (s) {
                        t->attr_filter[t->attr_filter_count++] = rt_strdup(s);
                        JS_FreeCString(ctx, s);
                    }
                    JS_FreeValue(ctx, item);
                }
            }
        }
    }
    JS_FreeValue(ctx, filter_val);

    /* Replace existing registration for same target_id if present */
    rt_mo_target_t **pp = &obs->targets;
    while (*pp) {
        if ((*pp)->target_id == tid) {
            rt_mo_target_t *old = *pp;
            t->next             = old->next;
            *pp                 = t;
            rt_mo_free_target(old);
            goto registered;
        }
        pp = &(*pp)->next;
    }
    t->next      = obs->targets;
    obs->targets = t;

registered:
    if (!obs->registered) {
        obs->next           = jctx->mut_observers;
        jctx->mut_observers = obs;
        obs->registered     = true;
    }
    if (JS_IsUndefined(obs->pinned_self)) {
        obs->pinned_self = JS_DupValue(ctx, this_val);
    }
    return JS_UNDEFINED;
}

static JSValue js_mo_disconnect(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc;
    (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) {
        return JS_UNDEFINED;
    }
    webr_js_mut_obs_t *obs = (webr_js_mut_obs_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_MUTATION_OBSERVER]);
    if (!obs) {
        return JS_EXCEPTION;
    }
    rt_mo_unlink(jctx, obs);
    rt_mo_clear_targets(obs);
    rt_mo_clear_records(obs);
    JSValue pinned   = obs->pinned_self;
    obs->pinned_self = JS_UNDEFINED;
    JS_FreeValue(ctx, pinned);
    return JS_UNDEFINED;
}

static JSValue js_mo_take_records(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc;
    (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) {
        return JS_NewArray(ctx);
    }
    webr_js_mut_obs_t *obs = (webr_js_mut_obs_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_MUTATION_OBSERVER]);
    if (!obs) {
        return JS_EXCEPTION;
    }
    return rt_mo_records_to_js(jctx, obs);
}

static const JSCFunctionListEntry rt_mo_proto_funcs[] = {
    JS_CFUNC_DEF("observe", 2, js_mo_observe),
    JS_CFUNC_DEF("disconnect", 0, js_mo_disconnect),
    JS_CFUNC_DEF("takeRecords", 0, js_mo_take_records)
};

static bool rt_mo_target_matches(webr_document_t *doc, const rt_mo_target_t *t,
                                 webr_mut_kind_t kind, webr_node_id_t target_id,
                                 lxb_dom_node_t *target_node, const char *attr_name) {
    if (kind == WEBR_MUT_CHILD_ADD || kind == WEBR_MUT_CHILD_REM) {
        if (!t->child_list) {
            return false;
        }
    } else if (kind == WEBR_MUT_ATTR) {
        if (!t->attributes) {
            return false;
        }
        if (t->attr_filter_count > 0) {
            bool ok = false;
            for (size_t i = 0; i < t->attr_filter_count; i++) {
                if (attr_name && t->attr_filter[i] && strcmp(attr_name, t->attr_filter[i]) == 0) {
                    ok = true;
                    break;
                }
            }
            if (!ok) {
                return false;
            }
        }
    } else if (kind == WEBR_MUT_TEXT) {
        if (!t->character_data) {
            return false;
        }
    } else {
        return false;
    }

    if (t->target_id == target_id) {
        return true;
    }
    if (!t->subtree || !target_node || !doc) {
        return false;
    }
    for (lxb_dom_node_t *cur = target_node->parent; cur; cur = cur->parent) {
        if (webr_doc_id_for_lxb(doc, cur) == t->target_id) {
            return true;
        }
    }
    return false;
}

void webr_js_on_dom_mutation(webr_document_t *doc, webr_mut_kind_t kind,
                             webr_node_id_t target_id, webr_node_id_t related_id,
                             const char *attr_name, const char *old_val, void *ud) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)ud;
    if (!jctx) {
        return;
    }
    jctx->last_dom_change_ms = webr_now_ms();
    if (doc) {
        jctx->last_settled_epoch = doc->dom_epoch;
    }
    if (!jctx->mut_observers || kind == WEBR_MUT_FORM_STATE) {
        return;
    }

    webr_node_slot_t *tslot = doc ? webr_doc_resolve_id(doc, target_id) : NULL;
    lxb_dom_node_t   *tnode = tslot ? tslot->lxb_node : NULL;

    for (webr_js_mut_obs_t *obs = jctx->mut_observers; obs; obs = obs->next) {
        if (obs->rec_count >= WEBR_JS_MAX_MO_RECORDS) {
            continue;
        }
        bool want_old = false;
        bool matched  = false;
        for (const rt_mo_target_t *t = obs->targets; t; t = t->next) {
            if (rt_mo_target_matches(doc, t, kind, target_id, tnode, attr_name)) {
                matched = true;
                if ((kind == WEBR_MUT_ATTR && t->attr_old_value) ||
                    (kind == WEBR_MUT_TEXT && t->char_old_value)) {
                    want_old = true;
                }
                break;
            }
        }
        if (!matched) {
            continue;
        }

        rt_mo_record_t *rec = (rt_mo_record_t *)calloc(1u, sizeof(*rec));
        if (!rec) {
            continue;
        }
        rec->kind       = kind;
        rec->target_id  = target_id;
        rec->related_id = related_id;
        if (kind == WEBR_MUT_ATTR && attr_name) {
            rec->attr_name = rt_strdup(attr_name);
        }
        if (want_old && old_val) {
            rec->old_val = rt_strdup(old_val);
        }

        if (obs->rec_tail) {
            obs->rec_tail->next = rec;
        } else {
            obs->rec_head = rec;
        }
        obs->rec_tail = rec;
        obs->rec_count++;
        jctx->mut_records_pending = true;
    }
}

bool webr_js_flush_mutation_observers(webr_js_ctx_t *jctx) {
    if (!jctx || !jctx->ctx || !jctx->mut_observers) {
        if (jctx) {
            jctx->mut_records_pending = false;
        }
        return false;
    }

    jctx->mut_records_pending = false;
    bool invoked = false;

    /* Snapshot observers with pending records to stay safe if callbacks disconnect/observe */
    size_t count = 0;
    for (webr_js_mut_obs_t *o = jctx->mut_observers; o; o = o->next) {
        if (o->rec_head) {
            count++;
        }
    }
    if (count == 0) {
        return false;
    }

    typedef struct mo_batch {
        JSValue cb;
        JSValue self_v;
        JSValue records;
    } mo_batch_t;

    mo_batch_t *batches = (mo_batch_t *)calloc(count, sizeof(mo_batch_t));
    if (!batches) {
        return false;
    }

    size_t bi = 0;
    for (webr_js_mut_obs_t *o = jctx->mut_observers; o && bi < count; o = o->next) {
        if (!o->rec_head) {
            continue;
        }
        batches[bi].cb      = JS_DupValue(jctx->ctx, o->callback);
        batches[bi].self_v  = JS_IsUndefined(o->pinned_self) ? JS_UNDEFINED : JS_DupValue(jctx->ctx, o->pinned_self);
        batches[bi].records = rt_mo_records_to_js(jctx, o);
        bi++;
    }

    for (size_t i = 0; i < bi; i++) {
        JSValueConst argv[2];
        argv[0] = batches[i].records;
        argv[1] = batches[i].self_v;
        JSValue ret = JS_Call(jctx->ctx, batches[i].cb, batches[i].self_v, 2, argv);
        if (JS_IsException(ret)) {
            webr_js_record_exception(jctx, "MutationObserver");
        } else {
            JS_FreeValue(jctx->ctx, ret);
        }
        JS_FreeValue(jctx->ctx, batches[i].cb);
        JS_FreeValue(jctx->ctx, batches[i].self_v);
        JS_FreeValue(jctx->ctx, batches[i].records);
        invoked = true;
    }

    free(batches);
    return invoked;
}

/* ==========================================================================
 * Global Web Utilities: console, performance, atob/btoa, crypto, navigator,
 * screen, window geometry, window.open, alert/confirm/prompt, matchMedia
 * ========================================================================== */

static JSValue js_noop_undef(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)ctx;
    (void)this_val;
    (void)argc;
    (void)argv;
    return JS_UNDEFINED;
}

static JSValue js_noop_false(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)ctx;
    (void)this_val;
    (void)argc;
    (void)argv;
    return JS_FALSE;
}

static JSValue js_noop_null(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)ctx;
    (void)this_val;
    (void)argc;
    (void)argv;
    return JS_NULL;
}

static JSValue js_console_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.host_hooks || !jctx->env.host_hooks->on_telemetry) {
        return JS_UNDEFINED;
    }
    static const char *const levels[] = { "console.log", "console.warn", "console.error", "console.info", "console.debug" };
    const char              *ev_name  = (magic >= 0 && magic < 5) ? levels[magic] : "console.log";

    webr_sbuf_t sb;
    webr_sbuf_init(&sb, NULL);
    (void)webr_sbuf_append_str(&sb, "{\"args\":[");
    for (int i = 0; i < argc; i++) {
        if (i > 0) {
            (void)webr_sbuf_append_char(&sb, ',');
        }
        size_t      slen = 0;
        const char *s    = JS_ToCStringLen(ctx, &slen, argv[i]);
        if (s) {
            rt_sbuf_append_json_str(&sb, s, slen);
            JS_FreeCString(ctx, s);
        } else {
            (void)webr_sbuf_append_str(&sb, "\"\"");
        }
    }
    (void)webr_sbuf_append_str(&sb, "]}");
    jctx->env.host_hooks->on_telemetry(jctx->env.host_hooks->user_data, ev_name, sb.data ? sb.data : "{}", sb.len);
    webr_sbuf_free(&sb);
    return JS_UNDEFINED;
}

static JSValue js_performance_now(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    (void)argc;
    (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) {
        return JS_NewFloat64(ctx, 0.0);
    }
    return JS_NewFloat64(ctx, webr_now_coarsened_ms(jctx->origin_us));
}

/* --- atob / btoa (WHATWG Latin1 Base64) --- */

static const char rt_b64_enc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int rt_b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') {
        return (int)(c - 'A');
    }
    if (c >= 'a' && c <= 'z') {
        return (int)(c - 'a') + 26;
    }
    if (c >= '0' && c <= '9') {
        return (int)(c - '0') + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

static JSValue js_btoa(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 1) {
        return JS_ThrowTypeError(ctx, "btoa requires 1 argument");
    }
    size_t          len = 0;
    const uint16_t *u16 = JS_ToCStringLenUTF16(ctx, &len, argv[0]);
    if (!u16) {
        return JS_EXCEPTION;
    }
    for (size_t i = 0; i < len; i++) {
        if (u16[i] > 0xFFu) {
            JS_FreeCStringUTF16(ctx, u16);
            return JS_ThrowDOMException(ctx, "InvalidCharacterError",
                                        "String contains characters outside Latin1 range");
        }
    }

    size_t out_len = ((len + 2u) / 3u) * 4u;
    char  *out     = (char *)malloc(out_len + 1u);
    if (!out) {
        JS_FreeCStringUTF16(ctx, u16);
        return JS_ThrowOutOfMemory(ctx);
    }

    size_t j = 0;
    for (size_t i = 0; i < len; i += 3u) {
        uint32_t a = (uint32_t)(u16[i] & 0xFFu);
        uint32_t b = (i + 1u < len) ? (uint32_t)(u16[i + 1u] & 0xFFu) : 0u;
        uint32_t c = (i + 2u < len) ? (uint32_t)(u16[i + 2u] & 0xFFu) : 0u;
        uint32_t t = (a << 16) | (b << 8) | c;
        out[j++]   = rt_b64_enc[(t >> 18) & 0x3Fu];
        out[j++]   = rt_b64_enc[(t >> 12) & 0x3Fu];
        out[j++]   = (i + 1u < len) ? rt_b64_enc[(t >> 6) & 0x3Fu] : '=';
        out[j++]   = (i + 2u < len) ? rt_b64_enc[t & 0x3Fu] : '=';
    }
    out[j] = '\0';
    JS_FreeCStringUTF16(ctx, u16);

    JSValue res = JS_NewStringLen(ctx, out, j);
    free(out);
    return res;
}

static JSValue js_atob(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 1) {
        return JS_ThrowTypeError(ctx, "atob requires 1 argument");
    }
    size_t      raw_len = 0;
    const char *raw     = JS_ToCStringLen(ctx, &raw_len, argv[0]);
    if (!raw) {
        return JS_EXCEPTION;
    }

    char *clean = (char *)malloc(raw_len + 1u);
    if (!clean) {
        JS_FreeCString(ctx, raw);
        return JS_ThrowOutOfMemory(ctx);
    }
    size_t clen = 0;
    for (size_t i = 0; i < raw_len; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f') {
            continue;
        }
        clean[clen++] = (char)c;
    }
    JS_FreeCString(ctx, raw);

    size_t pad = 0;
    while (clen > 0 && clean[clen - 1u] == '=') {
        clen--;
        pad++;
    }
    if (pad > 2u || (pad > 0 && (clen + pad) % 4u != 0) || (clen % 4u == 1u)) {
        free(clean);
        return JS_ThrowDOMException(ctx, "InvalidCharacterError", "Invalid base64 length or padding");
    }

    uint16_t *out = (uint16_t *)malloc(((clen * 3u) / 4u + 2u) * sizeof(uint16_t));
    if (!out) {
        free(clean);
        return JS_ThrowOutOfMemory(ctx);
    }

    size_t   out_len = 0;
    uint32_t acc     = 0;
    int      bits    = 0;
    for (size_t i = 0; i < clen; i++) {
        int v = rt_b64_val((unsigned char)clean[i]);
        if (v < 0) {
            free(clean);
            free(out);
            return JS_ThrowDOMException(ctx, "InvalidCharacterError", "Invalid base64 character");
        }
        acc   = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[out_len++] = (uint16_t)((acc >> bits) & 0xFFu);
        }
    }
    free(clean);

    JSValue res = JS_NewStringUTF16(ctx, out, out_len);
    free(out);
    return res;
}

/* --- crypto.getRandomValues & crypto.randomUUID --- */

static bool rt_fill_random(uint8_t *buf, size_t len) {
    return webr_random_bytes(buf, len);
}

static JSValue js_crypto_get_random_values(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 1) {
        return JS_ThrowTypeError(ctx, "crypto.getRandomValues requires a TypedArray");
    }
    int ta_type = JS_GetTypedArrayType(argv[0]);
    if (ta_type < 0 || ta_type == JS_TYPED_ARRAY_FLOAT16 ||
        ta_type == JS_TYPED_ARRAY_FLOAT32 || ta_type == JS_TYPED_ARRAY_FLOAT64) {
        return JS_ThrowDOMException(ctx, "TypeMismatchError",
                                    "Expected an integer TypedArray");
    }
    size_t  byte_off = 0;
    size_t  byte_len = 0;
    size_t  bpe      = 0;
    JSValue ab       = JS_GetTypedArrayBuffer(ctx, argv[0], &byte_off, &byte_len, &bpe);
    if (JS_IsException(ab)) {
        return JS_EXCEPTION;
    }
    if (byte_len > 65536u) {
        JS_FreeValue(ctx, ab);
        return JS_ThrowDOMException(ctx, "QuotaExceededError",
                                    "getRandomValues quota exceeded (max 65536 bytes)");
    }
    size_t   ab_size = 0;
    uint8_t *ab_ptr  = JS_GetArrayBuffer(ctx, &ab_size, ab);
    if (!ab_ptr || byte_off + byte_len > ab_size) {
        JS_FreeValue(ctx, ab);
        return JS_ThrowTypeError(ctx, "Detached or invalid ArrayBuffer");
    }
    if (byte_len > 0 && !rt_fill_random(ab_ptr + byte_off, byte_len)) {
        JS_FreeValue(ctx, ab);
        return JS_ThrowInternalError(ctx, "OS entropy source unavailable");
    }
    JS_FreeValue(ctx, ab);
    return JS_DupValue(ctx, argv[0]);
}

static JSValue js_crypto_random_uuid(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    (void)argc;
    (void)argv;
    uint8_t b[16];
    if (!rt_fill_random(b, sizeof(b))) {
        return JS_ThrowInternalError(ctx, "OS entropy source unavailable");
    }
    b[6] = (uint8_t)((b[6] & 0x0Fu) | 0x40u);
    b[8] = (uint8_t)((b[8] & 0x3Fu) | 0x80u);

    char out[40];
    snprintf(out, sizeof(out),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
             b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return JS_NewStringLen(ctx, out, 36u);
}

static JSValue js_window_open(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (jctx) {
        const char *url = NULL;
        if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
            url = JS_ToCString(ctx, argv[0]);
        }
        webr_js_record_missing_api(jctx, "window.open");
        webr_js_set_escalation(jctx, WEBR_ESC_AUTH_POPUP, url ? url : "window.open");
        if (url) {
            JS_FreeCString(ctx, url);
        }
    }
    return JS_NULL;
}

static JSValue js_match_media(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    JSValue mql = JS_NewObject(ctx);
    JSValue q   = (argc >= 1) ? JS_ToString(ctx, argv[0]) : JS_NewString(ctx, "");
    (void)JS_SetPropertyStr(ctx, mql, "matches", JS_FALSE);
    (void)JS_SetPropertyStr(ctx, mql, "media", q);
    (void)JS_SetPropertyStr(ctx, mql, "onchange", JS_NULL);
    (void)JS_SetPropertyStr(ctx, mql, "addListener", JS_NewCFunction(ctx, js_noop_undef, "addListener", 1));
    (void)JS_SetPropertyStr(ctx, mql, "removeListener", JS_NewCFunction(ctx, js_noop_undef, "removeListener", 1));
    (void)JS_SetPropertyStr(ctx, mql, "addEventListener", JS_NewCFunction(ctx, js_noop_undef, "addEventListener", 2));
    (void)JS_SetPropertyStr(ctx, mql, "removeEventListener", JS_NewCFunction(ctx, js_noop_undef, "removeEventListener", 2));
    (void)JS_SetPropertyStr(ctx, mql, "dispatchEvent", JS_NewCFunction(ctx, js_noop_false, "dispatchEvent", 1));
    return mql;
}

static JSValue js_stub_get_computed_style(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    (void)argc;
    (void)argv;
    JSValue o = JS_NewObject(ctx);
    (void)JS_SetPropertyStr(ctx, o, "display", JS_NewString(ctx, "block"));
    (void)JS_SetPropertyStr(ctx, o, "visibility", JS_NewString(ctx, "visible"));
    (void)JS_SetPropertyStr(ctx, o, "opacity", JS_NewString(ctx, "1"));
    (void)JS_SetPropertyStr(ctx, o, "getPropertyValue", JS_NewCFunction(ctx, js_noop_undef, "getPropertyValue", 1));
    return o;
}

static const JSCFunctionListEntry rt_console_funcs[] = {
    JS_CFUNC_MAGIC_DEF("log", 0, js_console_fn, 0),
    JS_CFUNC_MAGIC_DEF("warn", 0, js_console_fn, 1),
    JS_CFUNC_MAGIC_DEF("error", 0, js_console_fn, 2),
    JS_CFUNC_MAGIC_DEF("info", 0, js_console_fn, 3),
    JS_CFUNC_MAGIC_DEF("debug", 0, js_console_fn, 4),
    JS_CFUNC_DEF("trace", 0, js_noop_undef),
    JS_CFUNC_DEF("dir", 0, js_noop_undef),
    JS_CFUNC_DEF("group", 0, js_noop_undef),
    JS_CFUNC_DEF("groupCollapsed", 0, js_noop_undef),
    JS_CFUNC_DEF("groupEnd", 0, js_noop_undef),
    JS_CFUNC_DEF("time", 0, js_noop_undef),
    JS_CFUNC_DEF("timeEnd", 0, js_noop_undef),
    JS_CFUNC_DEF("assert", 0, js_noop_undef),
    JS_CFUNC_DEF("clear", 0, js_noop_undef)
};

static const JSCFunctionListEntry rt_perf_funcs[] = {
    JS_CFUNC_DEF("now", 0, js_performance_now),
    JS_CFUNC_DEF("mark", 1, js_noop_undef),
    JS_CFUNC_DEF("measure", 1, js_noop_undef),
    JS_CFUNC_DEF("clearMarks", 0, js_noop_undef),
    JS_CFUNC_DEF("clearMeasures", 0, js_noop_undef)
};

static const JSCFunctionListEntry rt_crypto_funcs[] = {
    JS_CFUNC_DEF("getRandomValues", 1, js_crypto_get_random_values),
    JS_CFUNC_DEF("randomUUID", 0, js_crypto_random_uuid)
};

typedef struct rt_global_fn_entry {
    const char  *name;
    int          length;
    JSCFunction *func;
} rt_global_fn_entry_t;

static const rt_global_fn_entry_t rt_global_funcs[] = {
    { "setTimeout",            1, js_set_timeout       },
    { "clearTimeout",          1, js_clear_timer       },
    { "setInterval",           1, js_set_interval      },
    { "clearInterval",         1, js_clear_timer       },
    { "requestAnimationFrame", 1, js_raf               },
    { "cancelAnimationFrame",  1, js_clear_timer       },
    { "queueMicrotask",        1, js_queue_microtask   },
    { "atob",                  1, js_atob              },
    { "btoa",                  1, js_btoa              },
    { "structuredClone",       1, js_structured_clone  },
    { "open",                  1, js_window_open       },
    { "alert",                 0, js_noop_undef        },
    { "confirm",               0, js_noop_false        },
    { "prompt",                0, js_noop_null         },
    { "matchMedia",            1, js_match_media       },
    { "scrollTo",              0, js_noop_undef        },
    { "scrollBy",              0, js_noop_undef        },
    { "scroll",                0, js_noop_undef        },
    { "focus",                 0, js_noop_undef        },
    { "blur",                  0, js_noop_undef        },
    { "print",                 0, js_noop_undef        }
};

static bool rt_install_classes_and_globals(webr_js_ctx_t *jctx) {
    JSContext *ctx    = jctx->ctx;
    JSRuntime *rt     = jctx->rt;
    JSValue    global = jctx->window_obj;

    /* 1. Register MessagePort, MessageChannel, MutationObserver classes */
    static const JSClassDef port_def = {
        "MessagePort", rt_port_finalizer, rt_port_gc_mark, NULL, NULL
    };
    static const JSClassDef chan_def = {
        "MessageChannel", rt_channel_finalizer, rt_channel_gc_mark, NULL, NULL
    };
    static const JSClassDef mo_def = {
        "MutationObserver", rt_mo_finalizer, rt_mo_gc_mark, NULL, NULL
    };

    if (JS_NewClass(rt, jctx->classes[WEBR_CLS_MESSAGE_PORT], &port_def) < 0 ||
        JS_NewClass(rt, jctx->classes[WEBR_CLS_MESSAGE_CHANNEL], &chan_def) < 0 ||
        JS_NewClass(rt, jctx->classes[WEBR_CLS_MUTATION_OBSERVER], &mo_def) < 0) {
        return false;
    }

    JSValue port_proto = JS_IsObject(jctx->protos[WEBR_CLS_EVENT_TARGET])
                             ? JS_NewObjectProto(ctx, jctx->protos[WEBR_CLS_EVENT_TARGET])
                             : JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, port_proto, rt_port_proto_funcs,
                               (int)(sizeof(rt_port_proto_funcs) / sizeof(rt_port_proto_funcs[0])));
    JS_SetClassProto(ctx, jctx->classes[WEBR_CLS_MESSAGE_PORT], JS_DupValue(ctx, port_proto));
    jctx->protos[WEBR_CLS_MESSAGE_PORT] = port_proto;

    JSValue chan_proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, chan_proto, rt_channel_proto_funcs,
                               (int)(sizeof(rt_channel_proto_funcs) / sizeof(rt_channel_proto_funcs[0])));
    JS_SetClassProto(ctx, jctx->classes[WEBR_CLS_MESSAGE_CHANNEL], JS_DupValue(ctx, chan_proto));
    jctx->protos[WEBR_CLS_MESSAGE_CHANNEL] = chan_proto;
    JSValue chan_ctor = JS_NewCFunction2(ctx, js_message_channel_ctor, "MessageChannel", 0, JS_CFUNC_constructor, 0);
    JS_SetConstructor(ctx, chan_ctor, chan_proto);
    (void)JS_SetPropertyStr(ctx, global, "MessageChannel", chan_ctor);

    JSValue mo_proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, mo_proto, rt_mo_proto_funcs,
                               (int)(sizeof(rt_mo_proto_funcs) / sizeof(rt_mo_proto_funcs[0])));
    JS_SetClassProto(ctx, jctx->classes[WEBR_CLS_MUTATION_OBSERVER], JS_DupValue(ctx, mo_proto));
    jctx->protos[WEBR_CLS_MUTATION_OBSERVER] = mo_proto;
    JSValue mo_ctor = JS_NewCFunction2(ctx, js_mo_ctor, "MutationObserver", 1, JS_CFUNC_constructor, 0);
    JS_SetConstructor(ctx, mo_ctor, mo_proto);
    (void)JS_SetPropertyStr(ctx, global, "MutationObserver", mo_ctor);

    /* 2. Global aliases */
    (void)JS_SetPropertyStr(ctx, global, "window", JS_DupValue(ctx, global));
    (void)JS_SetPropertyStr(ctx, global, "self", JS_DupValue(ctx, global));
    (void)JS_SetPropertyStr(ctx, global, "top", JS_DupValue(ctx, global));
    (void)JS_SetPropertyStr(ctx, global, "parent", JS_DupValue(ctx, global));
    (void)JS_SetPropertyStr(ctx, global, "frames", JS_DupValue(ctx, global));

    /* 3. Global methods & geometry (use JS_SetPropertyStr so existing QuickJS-NG intrinsics like atob/btoa override safely) */
    for (size_t i = 0; i < sizeof(rt_global_funcs) / sizeof(rt_global_funcs[0]); i++) {
        JSValue fn = JS_NewCFunction(ctx, rt_global_funcs[i].func,
                                     rt_global_funcs[i].name, rt_global_funcs[i].length);
        (void)JS_SetPropertyStr(ctx, global, rt_global_funcs[i].name, fn);
    }

    uint32_t vw = jctx->env.viewport_width ? jctx->env.viewport_width : WEBR_JS_DEFAULT_VIEWPORT_W;
    uint32_t vh = jctx->env.viewport_height ? jctx->env.viewport_height : WEBR_JS_DEFAULT_VIEWPORT_H;
    (void)JS_SetPropertyStr(ctx, global, "innerWidth", JS_NewUint32(ctx, vw));
    (void)JS_SetPropertyStr(ctx, global, "innerHeight", JS_NewUint32(ctx, vh));
    (void)JS_SetPropertyStr(ctx, global, "outerWidth", JS_NewUint32(ctx, vw));
    (void)JS_SetPropertyStr(ctx, global, "outerHeight", JS_NewUint32(ctx, vh));
    (void)JS_SetPropertyStr(ctx, global, "devicePixelRatio", JS_NewInt32(ctx, 1));
    (void)JS_SetPropertyStr(ctx, global, "scrollX", JS_NewInt32(ctx, 0));
    (void)JS_SetPropertyStr(ctx, global, "scrollY", JS_NewInt32(ctx, 0));
    (void)JS_SetPropertyStr(ctx, global, "pageXOffset", JS_NewInt32(ctx, 0));
    (void)JS_SetPropertyStr(ctx, global, "pageYOffset", JS_NewInt32(ctx, 0));

    /* 4. console */
    JSValue cons = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, cons, rt_console_funcs,
                               (int)(sizeof(rt_console_funcs) / sizeof(rt_console_funcs[0])));
    (void)JS_SetPropertyStr(ctx, global, "console", cons);

    /* 5. performance */
    JSValue perf = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, perf, rt_perf_funcs,
                               (int)(sizeof(rt_perf_funcs) / sizeof(rt_perf_funcs[0])));
    (void)JS_SetPropertyStr(ctx, perf, "timeOrigin", JS_NewFloat64(ctx, (double)webr_wall_sec() * 1000.0));
    (void)JS_SetPropertyStr(ctx, global, "performance", perf);

    /* 6. crypto */
    JSValue crypto_obj = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, crypto_obj, rt_crypto_funcs,
                               (int)(sizeof(rt_crypto_funcs) / sizeof(rt_crypto_funcs[0])));
    (void)JS_SetPropertyStr(ctx, global, "crypto", crypto_obj);

    /* 7. navigator */
    const char *ua  = (jctx->env.user_agent && jctx->env.user_agent[0]) ? jctx->env.user_agent : WEBR_JS_DEFAULT_UA;
    JSValue     nav = JS_NewObject(ctx);
    (void)JS_SetPropertyStr(ctx, nav, "userAgent", JS_NewString(ctx, ua));
    (void)JS_SetPropertyStr(ctx, nav, "language", JS_NewString(ctx, "en-US"));
    JSValue langs = JS_NewArray(ctx);
    (void)JS_SetPropertyUint32(ctx, langs, 0, JS_NewString(ctx, "en-US"));
    (void)JS_SetPropertyUint32(ctx, langs, 1, JS_NewString(ctx, "en"));
    (void)JS_SetPropertyStr(ctx, nav, "languages", langs);
    (void)JS_SetPropertyStr(ctx, nav, "cookieEnabled", JS_TRUE);
    (void)JS_SetPropertyStr(ctx, nav, "platform", JS_NewString(ctx, "Linux x86_64"));
    (void)JS_SetPropertyStr(ctx, nav, "onLine", JS_TRUE);
    (void)JS_SetPropertyStr(ctx, nav, "vendor", JS_NewString(ctx, ""));
    (void)JS_SetPropertyStr(ctx, nav, "hardwareConcurrency", JS_NewInt32(ctx, 4));
    (void)JS_SetPropertyStr(ctx, nav, "maxTouchPoints", JS_NewInt32(ctx, 0));
    (void)JS_SetPropertyStr(ctx, global, "navigator", nav);

    /* 8. screen */
    JSValue scr = JS_NewObject(ctx);
    (void)JS_SetPropertyStr(ctx, scr, "width", JS_NewUint32(ctx, vw));
    (void)JS_SetPropertyStr(ctx, scr, "height", JS_NewUint32(ctx, vh));
    (void)JS_SetPropertyStr(ctx, scr, "availWidth", JS_NewUint32(ctx, vw));
    (void)JS_SetPropertyStr(ctx, scr, "availHeight", JS_NewUint32(ctx, vh));
    (void)JS_SetPropertyStr(ctx, scr, "colorDepth", JS_NewInt32(ctx, 24));
    (void)JS_SetPropertyStr(ctx, scr, "pixelDepth", JS_NewInt32(ctx, 24));
    (void)JS_SetPropertyStr(ctx, global, "screen", scr);

    return true;
}

/* ==========================================================================
 * Microtask Drain, Loop Callback, Settle & Eval
 * ========================================================================== */

void webr_js_drain_microtasks(webr_js_ctx_t *jctx) {
    if (!jctx || !jctx->rt || !jctx->ctx) {
        return;
    }
    for (int step = 0; step < WEBR_JS_MAX_MICROTASK_STEPS; step++) {
        JSContext *job_ctx = NULL;
        int        rc      = JS_ExecutePendingJob(jctx->rt, &job_ctx);
        if (rc < 0) {
            webr_js_record_exception(jctx, "microtask");
            if (jctx->timed_out || (jctx->env.loop && webr_loop_is_cancelled(jctx->env.loop))) {
                break;
            }
            continue;
        }
        if (rc > 0) {
            if (jctx->timed_out || (jctx->env.loop && webr_loop_is_cancelled(jctx->env.loop))) {
                break;
            }
            continue;
        }
        if (jctx->mut_records_pending && webr_js_flush_mutation_observers(jctx)) {
            if (jctx->timed_out || (jctx->env.loop && webr_loop_is_cancelled(jctx->env.loop))) {
                break;
            }
            continue;
        }
        break;
    }
}

static void rt_loop_microtask_cb(void *ud) {
    webr_js_drain_microtasks((webr_js_ctx_t *)ud);
}

typedef struct rt_settle_state {
    webr_js_ctx_t *jctx;
    uint32_t       quiet_ms;
} rt_settle_state_t;

static void rt_sync_dom_epoch(webr_js_ctx_t *jctx) {
    if (jctx->env.doc && jctx->env.doc->dom_epoch != jctx->last_settled_epoch) {
        jctx->last_settled_epoch = jctx->env.doc->dom_epoch;
        jctx->last_dom_change_ms = webr_now_ms();
    }
}

static bool rt_settle_pred(void *ud) {
    rt_settle_state_t *st   = (rt_settle_state_t *)ud;
    webr_js_ctx_t     *jctx = st->jctx;

    if (JS_IsJobPending(jctx->rt) || jctx->mut_records_pending) {
        webr_js_drain_microtasks(jctx);
    }
    rt_sync_dom_epoch(jctx);

    if (jctx->nav_intent.pending) {
        return true;
    }
    if (jctx->inflight_fetches > 0) {
        return false;
    }
    if (jctx->env.loop && webr_loop_has_pending_tasks(jctx->env.loop)) {
        return false;
    }
    uint64_t now = webr_now_ms();
    if (st->quiet_ms > 0 && now < jctx->last_dom_change_ms + (uint64_t)st->quiet_ms) {
        return false;
    }
    return true;
}

webr_status_t webr_js_settle(webr_js_ctx_t *jctx, uint32_t quiet_ms, uint32_t timeout_ms) {
    if (!jctx || !jctx->rt || !jctx->ctx) {
        return WEBR_ERR_INVALID_ARG;
    }
    uint32_t eff_timeout = timeout_ms ? timeout_ms
                                      : (jctx->env.exec_timeout_ms ? jctx->env.exec_timeout_ms : WEBR_JS_DEFAULT_TIMEOUT_MS);
    uint64_t prev_deadline = jctx->deadline_ms;
    webr_js_set_deadline(jctx, eff_timeout);
    uint64_t deadline = jctx->deadline_ms;

    rt_sync_dom_epoch(jctx);
    webr_js_drain_microtasks(jctx);
    rt_sync_dom_epoch(jctx);

    rt_settle_state_t st;
    st.jctx     = jctx;
    st.quiet_ms = quiet_ms;

    webr_status_t res = WEBR_OK;
    if (!jctx->env.loop) {
        res = jctx->timed_out ? WEBR_ERR_TIMEOUT : WEBR_OK;
        jctx->deadline_ms = prev_deadline;
        return res;
    }

    while (!rt_settle_pred(&st)) {
        if (webr_loop_is_cancelled(jctx->env.loop)) {
            res = WEBR_ERR_CANCELLED;
            break;
        }
        uint64_t now = webr_now_ms();
        if (now >= deadline || jctx->timed_out) {
            res = WEBR_ERR_TIMEOUT;
            break;
        }

        uint64_t rem_ms = deadline - now;
        if (quiet_ms > 0 && jctx->inflight_fetches == 0 && !webr_loop_has_pending_tasks(jctx->env.loop)) {
            uint64_t quiet_target = jctx->last_dom_change_ms + (uint64_t)quiet_ms;
            if (quiet_target <= now) {
                continue;
            }
            uint64_t qrem = quiet_target - now;
            if (qrem < rem_ms) {
                rem_ms = qrem;
            }
        }

        int step_to = (rem_ms > (uint64_t)INT_MAX) ? INT_MAX : (int)rem_ms;
        webr_status_t lrc = webr_loop_step(jctx->env.loop, step_to);
        if (lrc == WEBR_ERR_CANCELLED) {
            res = WEBR_ERR_CANCELLED;
            break;
        }
        if (lrc != WEBR_OK) {
            res = lrc;
            break;
        }
        if (webr_now_ms() >= deadline || jctx->timed_out) {
            res = rt_settle_pred(&st) ? WEBR_OK : WEBR_ERR_TIMEOUT;
            break;
        }
    }

    if (res == WEBR_OK) {
        webr_js_drain_microtasks(jctx);
        if (jctx->timed_out) {
            res = WEBR_ERR_TIMEOUT;
        }
    }
    jctx->deadline_ms = prev_deadline;
    return res;
}

typedef struct rt_promise_wait {
    webr_js_ctx_t *jctx;
    JSValue        promise;
} rt_promise_wait_t;

static bool rt_promise_settled_pred(void *ud) {
    rt_promise_wait_t *pw = (rt_promise_wait_t *)ud;
    if (JS_IsJobPending(pw->jctx->rt) || pw->jctx->mut_records_pending) {
        webr_js_drain_microtasks(pw->jctx);
    }
    return JS_PromiseState(pw->jctx->ctx, pw->promise) != JS_PROMISE_PENDING;
}

static webr_status_t rt_set_buf_copy(webr_buf_t *out, const char *s, size_t len) {
    char *copy = (char *)malloc(len + 1u);
    if (!copy) {
        return WEBR_ERR_OOM;
    }
    if (len > 0) {
        memcpy(copy, s, len);
    }
    copy[len] = '\0';
    out->data = copy;
    out->len  = len;
    return WEBR_OK;
}

webr_status_t webr_js_eval_json(webr_js_ctx_t *jctx, const char *script, size_t len,
                                uint32_t timeout_ms, webr_buf_t *out_json) {
    if (!jctx || !jctx->ctx || !script || !out_json) {
        return WEBR_ERR_INVALID_ARG;
    }
    out_json->data = NULL;
    out_json->len  = 0;

    char *src = rt_strndup(script, len);
    if (!src) {
        return WEBR_ERR_OOM;
    }

    uint32_t eff_timeout   = timeout_ms ? timeout_ms
                                        : (jctx->env.exec_timeout_ms ? jctx->env.exec_timeout_ms : WEBR_JS_DEFAULT_TIMEOUT_MS);
    uint64_t prev_deadline = jctx->deadline_ms;
    webr_js_set_deadline(jctx, eff_timeout);
    uint64_t deadline = jctx->deadline_ms;

    JSValue val = JS_Eval(jctx->ctx, src, len, "<eval>", JS_EVAL_TYPE_GLOBAL);
    free(src);

    if (JS_IsException(val)) {
        if (jctx->env.loop && webr_loop_is_cancelled(jctx->env.loop)) {
            JS_FreeValue(jctx->ctx, JS_GetException(jctx->ctx));
            jctx->deadline_ms = prev_deadline;
            return WEBR_ERR_CANCELLED;
        }
        if (jctx->timed_out) {
            JS_FreeValue(jctx->ctx, JS_GetException(jctx->ctx));
            webr_err_set(jctx->err, WEBR_ERR_TIMEOUT, "JS evaluation timed out");
            jctx->deadline_ms = prev_deadline;
            return WEBR_ERR_TIMEOUT;
        }
        JSValue exc = JS_GetException(jctx->ctx);
        char    msg[512];
        rt_format_js_error(jctx, exc, "eval", msg, sizeof(msg));
        rt_append_js_error(jctx, msg);
        JS_FreeValue(jctx->ctx, exc);
        jctx->deadline_ms = prev_deadline;
        if (jctx->js_budget.oom_count > 0) {
            jctx->oom_hit = true;
            webr_err_set(jctx->err, WEBR_ERR_OOM, msg);
            return WEBR_ERR_OOM;
        }
        webr_err_set(jctx->err, WEBR_ERR_JS_EXCEPTION, msg);
        return WEBR_ERR_JS_EXCEPTION;
    }

    webr_js_drain_microtasks(jctx);

    if (JS_IsPromise(val)) {
        if (JS_PromiseState(jctx->ctx, val) == JS_PROMISE_PENDING && jctx->env.loop) {
            rt_promise_wait_t pw;
            pw.jctx    = jctx;
            pw.promise = val;
            webr_status_t lrc = webr_loop_run_until(jctx->env.loop, rt_promise_settled_pred, &pw, deadline);
            if (lrc == WEBR_ERR_CANCELLED) {
                JS_FreeValue(jctx->ctx, val);
                jctx->deadline_ms = prev_deadline;
                return WEBR_ERR_CANCELLED;
            }
        }
        JSPromiseStateEnum pst = JS_PromiseState(jctx->ctx, val);
        if (pst == JS_PROMISE_PENDING) {
            JS_FreeValue(jctx->ctx, val);
            webr_err_set(jctx->err, WEBR_ERR_TIMEOUT, "eval Promise did not settle before timeout");
            jctx->deadline_ms = prev_deadline;
            return WEBR_ERR_TIMEOUT;
        }
        if (pst == JS_PROMISE_REJECTED) {
            JSValue reason = JS_PromiseResult(jctx->ctx, val);
            char    msg[512];
            rt_format_js_error(jctx, reason, "eval rejected", msg, sizeof(msg));
            rt_append_js_error(jctx, msg);
            JS_FreeValue(jctx->ctx, reason);
            JS_FreeValue(jctx->ctx, val);
            webr_err_set(jctx->err, WEBR_ERR_JS_EXCEPTION, msg);
            jctx->deadline_ms = prev_deadline;
            return WEBR_ERR_JS_EXCEPTION;
        }
        JSValue resolved = JS_PromiseResult(jctx->ctx, val);
        JS_FreeValue(jctx->ctx, val);
        val = resolved;
    }

    webr_status_t rc = WEBR_OK;
    if (JS_IsUndefined(val) || JS_IsFunction(jctx->ctx, val) || JS_IsSymbol(val)) {
        rc = rt_set_buf_copy(out_json, "null", 4u);
    } else {
        JSValue jstr = JS_JSONStringify(jctx->ctx, val, JS_UNDEFINED, JS_UNDEFINED);
        if (JS_IsException(jstr)) {
            JSValue exc = JS_GetException(jctx->ctx);
            char    msg[512];
            rt_format_js_error(jctx, exc, "eval JSON.stringify", msg, sizeof(msg));
            rt_append_js_error(jctx, msg);
            JS_FreeValue(jctx->ctx, exc);
            webr_err_set(jctx->err, WEBR_ERR_JS_EXCEPTION, msg);
            rc = WEBR_ERR_JS_EXCEPTION;
        } else if (JS_IsUndefined(jstr)) {
            rc = rt_set_buf_copy(out_json, "null", 4u);
        } else {
            size_t      slen = 0;
            const char *s    = JS_ToCStringLen(jctx->ctx, &slen, jstr);
            if (!s) {
                rc = WEBR_ERR_OOM;
            } else {
                rc = rt_set_buf_copy(out_json, s, slen);
                JS_FreeCString(jctx->ctx, s);
            }
            JS_FreeValue(jctx->ctx, jstr);
        }
    }

    JS_FreeValue(jctx->ctx, val);
    jctx->deadline_ms = prev_deadline;
    return rc;
}

/* ==========================================================================
 * Lifecycle: webr_js_create / webr_js_destroy
 * ========================================================================== */

webr_js_ctx_t *webr_js_create(const webr_js_host_env_t *env, webr_err_state_t *err) {
    if (!env) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "webr_js_create: NULL env");
        return NULL;
    }

    webr_js_ctx_t *jctx = (webr_js_ctx_t *)calloc(1u, sizeof(*jctx));
    if (!jctx) {
        webr_err_set(err, WEBR_ERR_OOM, "failed to allocate webr_js_ctx");
        return NULL;
    }

    jctx->env               = *env;
    jctx->err               = err;
    jctx->origin_us         = webr_now_us();
    jctx->last_dom_change_ms = webr_now_ms();
    jctx->last_settled_epoch = env->doc ? env->doc->dom_epoch : 0u;
    jctx->next_js_timer_id  = 1u;
    jctx->history_len       = 1;

    jctx->window_obj        = JS_UNDEFINED;
    jctx->document_obj      = JS_UNDEFINED;
    jctx->location_obj      = JS_UNDEFINED;
    jctx->history_obj       = JS_UNDEFINED;
    jctx->model_context_obj = JS_UNDEFINED;
    jctx->history_state     = JS_NULL;
    for (size_t i = 0; i < WEBR_CLS_COUNT; i++) {
        jctx->protos[i] = JS_UNDEFINED;
    }

    webr_map_init(&jctx->missing_api_hits, NULL);
    webr_map_init(&jctx->module_cache, NULL);

    jctx->current_url  = rt_strdup((env->page_url && env->page_url[0]) ? env->page_url : "about:blank");
    jctx->env.page_url = jctx->current_url;

    size_t mem_limit   = env->mem_limit_bytes ? env->mem_limit_bytes : WEBR_JS_DEFAULT_MEM_LIMIT;
    size_t stack_limit = env->stack_limit_bytes ? env->stack_limit_bytes : WEBR_JS_DEFAULT_STACK_LIMIT;
    webr_budget_init(&jctx->js_budget, mem_limit);

    jctx->rt = JS_NewRuntime2(&rt_js_malloc_funcs, &jctx->js_budget);
    if (!jctx->rt) {
        webr_err_set(err, WEBR_ERR_OOM, "JS_NewRuntime2 failed");
        webr_js_destroy(jctx);
        return NULL;
    }
    JS_SetMemoryLimit(jctx->rt, mem_limit);
    JS_SetMaxStackSize(jctx->rt, stack_limit);
    JS_SetRuntimeOpaque(jctx->rt, jctx);
    JS_SetInterruptHandler(jctx->rt, rt_interrupt_handler, jctx);
    JS_SetHostPromiseRejectionTracker(jctx->rt, rt_promise_rejection_tracker, jctx);

    jctx->ctx = JS_NewContext(jctx->rt);
    if (!jctx->ctx) {
        webr_err_set(err, WEBR_ERR_OOM, "JS_NewContext failed");
        webr_js_destroy(jctx);
        return NULL;
    }
    JS_SetContextOpaque(jctx->ctx, jctx);

    for (size_t i = 0; i < WEBR_CLS_COUNT; i++) {
        jctx->classes[i] = 0;
        (void)JS_NewClassID(jctx->rt, &jctx->classes[i]);
    }
    rt_init_atoms(jctx);

    jctx->window_obj = JS_GetGlobalObject(jctx->ctx);

    if (!webr_js_init_events(jctx) ||
        !rt_install_classes_and_globals(jctx) ||
        !webr_js_init_dom(jctx) ||
        !webr_js_init_webapi(jctx) ||
        !webr_js_init_loader(jctx)) {
        webr_err_set(err, WEBR_ERR_INTERNAL, "failed to initialize WebR JS host bindings");
        webr_js_destroy(jctx);
        return NULL;
    }

    /* Install getComputedStyle fallback only if webr_js_init_dom did not define it */
    JSAtom gcs_atom = JS_NewAtom(jctx->ctx, "getComputedStyle");
    if (JS_HasProperty(jctx->ctx, jctx->window_obj, gcs_atom) <= 0) {
        (void)JS_SetProperty(jctx->ctx, jctx->window_obj, gcs_atom,
                             JS_NewCFunction(jctx->ctx, js_stub_get_computed_style, "getComputedStyle", 1));
    }
    JS_FreeAtom(jctx->ctx, gcs_atom);

    if (jctx->env.doc) {
        webr_dom_set_observer_cb(jctx->env.doc, webr_js_on_dom_mutation, jctx);
    }
    if (jctx->env.loop) {
        webr_loop_set_microtask_cb(jctx->env.loop, rt_loop_microtask_cb, jctx);
    }

    return jctx;
}

void webr_js_destroy(webr_js_ctx_t *jctx) {
    if (!jctx) {
        return;
    }

    /* 1. Detach external callbacks first */
    if (jctx->env.doc) {
        webr_dom_set_observer_cb(jctx->env.doc, NULL, NULL);
    }
    if (jctx->env.loop) {
        webr_loop_set_microtask_cb(jctx->env.loop, NULL, NULL);
    }

    /* 2. Clean up timers, MutationObservers, webapi, loader, events while ctx is alive */
    webr_js_cleanup_runtime_timers(jctx);

    while (jctx->mut_observers) {
        webr_js_mut_obs_t *obs = jctx->mut_observers;
        jctx->mut_observers    = obs->next;
        obs->next              = NULL;
        obs->registered        = false;
        obs->jctx              = NULL;
        rt_mo_clear_targets(obs);
        rt_mo_clear_records(obs);
        JSValue pinned   = obs->pinned_self;
        obs->pinned_self = JS_UNDEFINED;
        if (jctx->ctx) {
            JS_FreeValue(jctx->ctx, pinned);
        }
    }

    if (jctx->ctx) {
        webr_js_cleanup_webapi(jctx);
        webr_js_cleanup_loader(jctx);
        webr_js_cleanup_events(jctx);

        /* Release strong refs held by pinned in-tree DOM wrappers in two passes:
         * Pass 1 collects raw wrapper pointers before any finalizer can free a
         * detached parent subtree (which would invalidate child slab slots).
         * Pass 2 nulls jctx->env.doc (page destroys the DOM immediately after)
         * so node_finalizer cannot touch already-freed slab slots. */
        void **pinned_ptrs = NULL;
        size_t pinned_ptrs_cnt = 0;
        if (jctx->env.doc && jctx->pinned_count > 0) {
            pinned_ptrs = (void **)malloc(jctx->pinned_count * sizeof(void *));
            if (pinned_ptrs) {
                for (size_t i = 0; i < jctx->pinned_count; i++) {
                    webr_node_slot_t *slot = webr_doc_resolve_id(jctx->env.doc, jctx->pinned_nodes[i]);
                    if (slot && slot->js_wrapper) {
                        pinned_ptrs[pinned_ptrs_cnt++] = slot->js_wrapper;
                        slot->js_wrapper = NULL;
                    }
                }
            }
        }
        jctx->pinned_count = 0;
        jctx->env.doc = NULL;
        if (pinned_ptrs) {
            for (size_t i = 0; i < pinned_ptrs_cnt; i++) {
                JS_FreeValue(jctx->ctx, JS_MKPTR(JS_TAG_OBJECT, pinned_ptrs[i]));
            }
            free(pinned_ptrs);
        }

        /* 3. Free cached JSValues & atoms */
        JS_FreeValue(jctx->ctx, jctx->window_obj);
        JS_FreeValue(jctx->ctx, jctx->document_obj);
        JS_FreeValue(jctx->ctx, jctx->location_obj);
        JS_FreeValue(jctx->ctx, jctx->history_obj);
        JS_FreeValue(jctx->ctx, jctx->model_context_obj);
        JS_FreeValue(jctx->ctx, jctx->history_state);
        jctx->window_obj        = JS_UNDEFINED;
        jctx->document_obj      = JS_UNDEFINED;
        jctx->location_obj      = JS_UNDEFINED;
        jctx->history_obj       = JS_UNDEFINED;
        jctx->model_context_obj = JS_UNDEFINED;
        jctx->history_state     = JS_UNDEFINED;

        for (size_t i = 0; i < WEBR_CLS_COUNT; i++) {
            JS_FreeValue(jctx->ctx, jctx->protos[i]);
            jctx->protos[i] = JS_UNDEFINED;
        }

        rt_free_atoms(jctx);

        /* 4. Free QuickJS context */
        JS_FreeContext(jctx->ctx);
        jctx->ctx = NULL;
    }

    /* 5. Free QuickJS runtime (runs all class finalizers) */
    if (jctx->rt) {
        JS_FreeRuntime(jctx->rt);
        jctx->rt = NULL;
    }

    /* 6. Free owned C buffers */
    free(jctx->pinned_nodes);
    free(jctx->current_url);
    webr_js_nav_intent_free(&jctx->nav_intent);
    free(jctx->esc_detail);

    for (size_t i = 0; i < jctx->js_error_count; i++) {
        free(jctx->js_errors[i]);
    }
    free(jctx->js_errors);

    webr_map_destroy(&jctx->missing_api_hits);
    webr_map_destroy(&jctx->module_cache);
    free(jctx);
}
