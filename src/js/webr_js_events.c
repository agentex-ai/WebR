#include "js/webr_js_internal.h"

#include "base/webr_platform.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * Small C11 Helpers
 * ========================================================================== */

static char *ev_strdup(const char *s) {
    if (!s) {
        return NULL;
    }
    size_t len  = strlen(s);
    char  *copy = (char *)malloc(len + 1u);
    if (!copy) {
        return NULL;
    }
    memcpy(copy, s, len + 1u);
    return copy;
}

static bool ev_ascii_ieq(const char *a, size_t a_len, const char *b) {
    size_t b_len = strlen(b);
    if (a_len != b_len) {
        return false;
    }
    for (size_t i = 0; i < a_len; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

/* ==========================================================================
 * Per-Context Event State (Private Symbol for non-DOM EventTargets + Event Protos)
 * ========================================================================== */

enum {
    EV_SUB_EVENT = 0,
    EV_SUB_CUSTOM,
    EV_SUB_UI,
    EV_SUB_MOUSE,
    EV_SUB_POINTER,
    EV_SUB_KEYBOARD,
    EV_SUB_INPUT,
    EV_SUB_FOCUS,
    EV_SUB_MESSAGE,
    EV_SUB_HASHCHANGE,
    EV_SUB_POPSTATE,
    EV_SUB_COUNT
};

typedef struct ev_ctx_state {
    webr_js_ctx_t       *jctx;
    JSAtom               sym_listeners;
    JSValue              sub_protos[EV_SUB_COUNT];
    struct ev_ctx_state *next;
} ev_ctx_state_t;

static webr_mutex_t    g_ev_state_mu   = WEBR_MUTEX_INITIALIZER;
static ev_ctx_state_t *g_ev_state_head = NULL;

static ev_ctx_state_t *ev_state_get(webr_js_ctx_t *jctx) {
    ev_ctx_state_t *found = NULL;
    webr_mutex_lock(&g_ev_state_mu);
    for (ev_ctx_state_t *cur = g_ev_state_head; cur; cur = cur->next) {
        if (cur->jctx == jctx) {
            found = cur;
            break;
        }
    }
    webr_mutex_unlock(&g_ev_state_mu);
    return found;
}

/* ==========================================================================
 * Listener List Management & EventTarget Box
 * ========================================================================== */

typedef struct ev_et_box {
    webr_event_listener_t *listeners;
} ev_et_box_t;

void webr_js_free_listeners(JSContext *ctx, webr_event_listener_t **head) {
    if (!head) {
        return;
    }
    while (*head) {
        webr_event_listener_t *cur = *head;
        *head                      = cur->next;
        if (ctx) {
            JS_FreeValue(ctx, cur->callback);
        }
        free(cur->type);
        free(cur);
    }
}

static void ev_free_listeners_rt(JSRuntime *rt, webr_event_listener_t **head) {
    if (!head) {
        return;
    }
    while (*head) {
        webr_event_listener_t *cur = *head;
        *head                      = cur->next;
        if (rt) {
            JS_FreeValueRT(rt, cur->callback);
        }
        free(cur->type);
        free(cur);
    }
}

void webr_js_mark_listeners(JSRuntime *rt, webr_event_listener_t *head, JS_MarkFunc *mark_func) {
    for (webr_event_listener_t *cur = head; cur; cur = cur->next) {
        JS_MarkValue(rt, cur->callback, mark_func);
    }
}

static void ev_et_finalizer(JSRuntime *rt, JSValueConst val) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetRuntimeOpaque(rt);
    if (!jctx) {
        return;
    }
    ev_et_box_t *box = (ev_et_box_t *)JS_GetOpaque(val, jctx->classes[WEBR_CLS_EVENT_TARGET]);
    if (!box) {
        return;
    }
    ev_free_listeners_rt(rt, &box->listeners);
    free(box);
}

static void ev_et_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetRuntimeOpaque(rt);
    if (!jctx) {
        return;
    }
    ev_et_box_t *box = (ev_et_box_t *)JS_GetOpaque(val, jctx->classes[WEBR_CLS_EVENT_TARGET]);
    if (!box) {
        return;
    }
    webr_js_mark_listeners(rt, box->listeners, mark_func);
}

/* Locate listener list pointer for any EventTarget (Window, DOM Node, EventTarget, MessagePort/XHR/AbortSignal) */
static webr_event_listener_t **ev_get_listener_head(JSContext *ctx, webr_js_ctx_t *jctx,
                                                    JSValueConst target, bool create_if_missing,
                                                    webr_node_slot_t **out_slot, bool *out_is_window) {
    if (out_slot) {
        *out_slot = NULL;
    }
    if (out_is_window) {
        *out_is_window = false;
    }

    if (JS_IsUndefined(target) || JS_IsNull(target) || JS_IsStrictEqual(ctx, target, jctx->window_obj)) {
        if (out_is_window) {
            *out_is_window = true;
        }
        return &jctx->window_listeners;
    }

    webr_node_slot_t *slot = webr_js_unwrap_slot(ctx, target);
    if (slot) {
        if (out_slot) {
            *out_slot = slot;
        }
        return &slot->listeners;
    }

    ev_et_box_t *direct = (ev_et_box_t *)JS_GetOpaque(target, jctx->classes[WEBR_CLS_EVENT_TARGET]);
    if (direct) {
        return &direct->listeners;
    }

    if (!JS_IsObject(target)) {
        return NULL;
    }

    ev_ctx_state_t *st = ev_state_get(jctx);
    if (!st || st->sym_listeners == JS_ATOM_NULL) {
        return NULL;
    }

    JSValue box_val = JS_GetProperty(ctx, target, st->sym_listeners);
    if (JS_IsObject(box_val)) {
        ev_et_box_t *box = (ev_et_box_t *)JS_GetOpaque(box_val, jctx->classes[WEBR_CLS_EVENT_TARGET]);
        JS_FreeValue(ctx, box_val);
        return box ? &box->listeners : NULL;
    }
    JS_FreeValue(ctx, box_val);

    if (!create_if_missing) {
        return NULL;
    }

    JSValue new_box_val = JS_NewObjectClass(ctx, jctx->classes[WEBR_CLS_EVENT_TARGET]);
    if (JS_IsException(new_box_val)) {
        return NULL;
    }
    ev_et_box_t *new_box = (ev_et_box_t *)calloc(1u, sizeof(*new_box));
    if (!new_box) {
        JS_FreeValue(ctx, new_box_val);
        return NULL;
    }
    JS_SetOpaque(new_box_val, new_box);
    (void)JS_DefinePropertyValue(ctx, target, st->sym_listeners, new_box_val,
                                 JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
    return &new_box->listeners;
}

static bool ev_listener_exists(webr_event_listener_t *head, JSContext *ctx,
                               const char *type, JSValueConst cb, bool capture) {
    for (webr_event_listener_t *cur = head; cur; cur = cur->next) {
        if (!cur->is_inline && cur->capture == capture &&
            strcmp(cur->type, type) == 0 && JS_IsStrictEqual(ctx, cur->callback, cb)) {
            return true;
        }
    }
    return false;
}

static void ev_listener_remove_entry(JSContext *ctx, webr_event_listener_t **head,
                                     const char *type, JSValueConst cb, bool capture) {
    webr_event_listener_t **pp = head;
    while (*pp) {
        webr_event_listener_t *cur = *pp;
        if (!cur->is_inline && cur->capture == capture &&
            strcmp(cur->type, type) == 0 && JS_IsStrictEqual(ctx, cur->callback, cb)) {
            *pp = cur->next;
            JS_FreeValue(ctx, cur->callback);
            free(cur->type);
            free(cur);
            return;
        }
        pp = &cur->next;
    }
}

/* AbortSignal handler that removes a listener when signal aborts */
static JSValue ev_abort_remove_cb(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv,
                                  int magic, JSValueConst *func_data) {
    (void)this_val;
    (void)argc;
    (void)argv;
    JSValueConst rargs[3];
    rargs[0] = func_data[1];
    rargs[1] = func_data[2];
    rargs[2] = JS_NewBool(ctx, magic != 0);
    JSValue r = webr_js_et_remove_listener(ctx, func_data[0], 3, rargs);
    JS_FreeValue(ctx, r);
    return JS_UNDEFINED;
}

JSValue webr_js_et_add_listener(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || argc < 2) {
        return JS_UNDEFINED;
    }
    if (JS_IsNull(argv[1]) || JS_IsUndefined(argv[1]) ||
        (!JS_IsFunction(ctx, argv[1]) && !JS_IsObject(argv[1]))) {
        return JS_UNDEFINED;
    }

    const char *type = JS_ToCString(ctx, argv[0]);
    if (!type) {
        return JS_EXCEPTION;
    }

    bool    capture = false;
    bool    once    = false;
    bool    passive = false;
    JSValue sig_val = JS_UNDEFINED;

    if (argc >= 3 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2])) {
        if (JS_IsBool(argv[2])) {
            capture = JS_ToBool(ctx, argv[2]) > 0;
        } else if (JS_IsObject(argv[2])) {
            JSValue v_cap = JS_GetPropertyStr(ctx, argv[2], "capture");
            JSValue v_onc = JS_GetPropertyStr(ctx, argv[2], "once");
            JSValue v_pas = JS_GetPropertyStr(ctx, argv[2], "passive");
            capture       = JS_ToBool(ctx, v_cap) > 0;
            once          = JS_ToBool(ctx, v_onc) > 0;
            passive       = JS_ToBool(ctx, v_pas) > 0;
            JS_FreeValue(ctx, v_cap);
            JS_FreeValue(ctx, v_onc);
            JS_FreeValue(ctx, v_pas);
            sig_val = JS_GetProperty(ctx, argv[2], jctx->atoms.signal);
        }
    }

    /* Check AbortSignal.aborted before registering */
    if (JS_IsObject(sig_val)) {
        JSValue ab = JS_GetPropertyStr(ctx, sig_val, "aborted");
        bool    is_aborted = JS_ToBool(ctx, ab) > 0;
        JS_FreeValue(ctx, ab);
        if (is_aborted) {
            JS_FreeValue(ctx, sig_val);
            JS_FreeCString(ctx, type);
            return JS_UNDEFINED;
        }
    }

    webr_node_slot_t       *slot = NULL;
    webr_event_listener_t **head = ev_get_listener_head(ctx, jctx, this_val, true, &slot, NULL);
    if (!head) {
        JS_FreeValue(ctx, sig_val);
        JS_FreeCString(ctx, type);
        return JS_UNDEFINED;
    }

    if (!ev_listener_exists(*head, ctx, type, argv[1], capture)) {
        webr_event_listener_t *entry = (webr_event_listener_t *)calloc(1u, sizeof(*entry));
        if (!entry) {
            JS_FreeValue(ctx, sig_val);
            JS_FreeCString(ctx, type);
            return JS_ThrowOutOfMemory(ctx);
        }
        entry->type     = ev_strdup(type);
        entry->callback = JS_DupValue(ctx, argv[1]);
        entry->capture  = capture;
        entry->once     = once;
        entry->passive  = passive;
        if (!entry->type) {
            JS_FreeValue(ctx, entry->callback);
            free(entry);
            JS_FreeValue(ctx, sig_val);
            JS_FreeCString(ctx, type);
            return JS_ThrowOutOfMemory(ctx);
        }

        webr_event_listener_t **tail = head;
        while (*tail) {
            tail = &(*tail)->next;
        }
        *tail = entry;

        /* Pin DOM wrapper & set interactive listener flags */
        if (slot) {
            slot->flags |= WEBR_NF_HAS_JS_STATE;
            if (strcmp(type, "click") == 0 || strcmp(type, "mousedown") == 0 ||
                strcmp(type, "pointerdown") == 0) {
                slot->flags |= WEBR_NF_HAS_CLICK_LISTENER;
            }
            if (jctx->env.doc && slot->lxb_node) {
                webr_js_pin_node(jctx, webr_doc_id_for_lxb(jctx->env.doc, slot->lxb_node));
            }
        }

        /* Wire AbortSignal removal listener if provided */
        if (JS_IsObject(sig_val)) {
            JSValueConst fdata[3];
            fdata[0] = this_val;
            fdata[1] = argv[0];
            fdata[2] = argv[1];
            JSValue rem_fn = JS_NewCFunctionData(ctx, ev_abort_remove_cb, 0, capture ? 1 : 0, 3, fdata);
            JSValue add_fn = JS_GetPropertyStr(ctx, sig_val, "addEventListener");
            if (JS_IsFunction(ctx, add_fn)) {
                JSValue opts = JS_NewObject(ctx);
                (void)JS_SetPropertyStr(ctx, opts, "once", JS_TRUE);
                JSValue ab_type = JS_NewString(ctx, "abort");
                JSValueConst aargs[3];
                aargs[0] = ab_type;
                aargs[1] = rem_fn;
                aargs[2] = opts;
                JSValue ar = JS_Call(ctx, add_fn, sig_val, 3, aargs);
                if (JS_IsException(ar)) {
                    webr_js_record_exception(jctx, "addEventListener.signal");
                } else {
                    JS_FreeValue(ctx, ar);
                }
                JS_FreeValue(ctx, ab_type);
                JS_FreeValue(ctx, opts);
            }
            JS_FreeValue(ctx, add_fn);
            JS_FreeValue(ctx, rem_fn);
        }
    }

    JS_FreeValue(ctx, sig_val);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}

JSValue webr_js_et_remove_listener(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || argc < 2) {
        return JS_UNDEFINED;
    }
    const char *type = JS_ToCString(ctx, argv[0]);
    if (!type) {
        return JS_EXCEPTION;
    }

    bool capture = false;
    if (argc >= 3 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2])) {
        if (JS_IsBool(argv[2])) {
            capture = JS_ToBool(ctx, argv[2]) > 0;
        } else if (JS_IsObject(argv[2])) {
            JSValue v_cap = JS_GetPropertyStr(ctx, argv[2], "capture");
            capture       = JS_ToBool(ctx, v_cap) > 0;
            JS_FreeValue(ctx, v_cap);
        }
    }

    webr_event_listener_t **head = ev_get_listener_head(ctx, jctx, this_val, false, NULL, NULL);
    if (head) {
        ev_listener_remove_entry(ctx, head, type, argv[1], capture);
    }
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}

static JSValue js_et_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    (void)argc;
    (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) {
        return JS_EXCEPTION;
    }
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    if (!JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = JS_DupValue(ctx, jctx->protos[WEBR_CLS_EVENT_TARGET]);
    }
    JSValue obj = JS_NewObjectProtoClass(ctx, proto, jctx->classes[WEBR_CLS_EVENT_TARGET]);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) {
        return JS_EXCEPTION;
    }
    ev_et_box_t *box = (ev_et_box_t *)calloc(1u, sizeof(*box));
    if (!box) {
        JS_FreeValue(ctx, obj);
        return JS_ThrowOutOfMemory(ctx);
    }
    JS_SetOpaque(obj, box);
    return obj;
}

/* ==========================================================================
 * Event & Subclasses
 * ========================================================================== */

typedef struct ev_data {
    char   *type;
    JSValue target;
    JSValue current_target;
    JSValue composed_path;
    double  time_stamp;
    uint8_t phase;
    bool    bubbles;
    bool    cancelable;
    bool    composed;
    bool    is_trusted;
    bool    default_prevented;
    bool    stop_propagation;
    bool    stop_immediate;
    bool    in_passive;
    bool    dispatching;
} ev_data_t;

static void ev_finalizer(JSRuntime *rt, JSValueConst val) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetRuntimeOpaque(rt);
    if (!jctx) {
        return;
    }
    ev_data_t *ev = (ev_data_t *)JS_GetOpaque(val, jctx->classes[WEBR_CLS_EVENT]);
    if (!ev) {
        return;
    }
    free(ev->type);
    JS_FreeValueRT(rt, ev->target);
    JS_FreeValueRT(rt, ev->current_target);
    JS_FreeValueRT(rt, ev->composed_path);
    free(ev);
}

static void ev_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetRuntimeOpaque(rt);
    if (!jctx) {
        return;
    }
    ev_data_t *ev = (ev_data_t *)JS_GetOpaque(val, jctx->classes[WEBR_CLS_EVENT]);
    if (!ev) {
        return;
    }
    JS_MarkValue(rt, ev->target, mark_func);
    JS_MarkValue(rt, ev->current_target, mark_func);
    JS_MarkValue(rt, ev->composed_path, mark_func);
}

static ev_data_t *ev_unwrap(JSContext *ctx, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) {
        return NULL;
    }
    return (ev_data_t *)JS_GetOpaque(val, jctx->classes[WEBR_CLS_EVENT]);
}

static JSValue ev_alloc_with_proto(webr_js_ctx_t *jctx, JSValueConst proto, const char *type,
                                   bool bubbles, bool cancelable, bool composed, bool is_trusted) {
    JSContext *ctx = jctx->ctx;
    JSValue    obj = JS_NewObjectProtoClass(ctx, proto, jctx->classes[WEBR_CLS_EVENT]);
    if (JS_IsException(obj)) {
        return JS_EXCEPTION;
    }
    ev_data_t *ev = (ev_data_t *)calloc(1u, sizeof(*ev));
    if (!ev) {
        JS_FreeValue(ctx, obj);
        return JS_ThrowOutOfMemory(ctx);
    }
    ev->type           = ev_strdup(type ? type : "");
    ev->target         = JS_NULL;
    ev->current_target = JS_NULL;
    ev->composed_path  = JS_UNDEFINED;
    ev->time_stamp     = webr_now_coarsened_ms(jctx->origin_us);
    ev->bubbles        = bubbles;
    ev->cancelable     = cancelable;
    ev->composed       = composed;
    ev->is_trusted     = is_trusted;
    if (!ev->type) {
        free(ev);
        JS_FreeValue(ctx, obj);
        return JS_ThrowOutOfMemory(ctx);
    }
    JS_SetOpaque(obj, ev);
    return obj;
}

JSValue webr_js_new_event(webr_js_ctx_t *jctx, const char *type, bool bubbles,
                          bool cancelable, bool composed, bool is_trusted) {
    if (!jctx || !jctx->ctx) {
        return JS_UNDEFINED;
    }
    return ev_alloc_with_proto(jctx, jctx->protos[WEBR_CLS_EVENT],
                               type, bubbles, cancelable, composed, is_trusted);
}

static JSValue ev_new_sub_event(webr_js_ctx_t *jctx, int sub_id, const char *type,
                                bool bubbles, bool cancelable, bool composed, bool is_trusted) {
    ev_ctx_state_t *st    = ev_state_get(jctx);
    JSValueConst    proto = (st && sub_id >= 0 && sub_id < EV_SUB_COUNT && JS_IsObject(st->sub_protos[sub_id]))
                                ? st->sub_protos[sub_id]
                                : jctx->protos[WEBR_CLS_EVENT];
    return ev_alloc_with_proto(jctx, proto, type, bubbles, cancelable, composed, is_trusted);
}

/* Event.prototype getters & methods */
enum {
    EV_G_TYPE = 0,
    EV_G_TARGET,
    EV_G_CURRENT_TARGET,
    EV_G_PHASE,
    EV_G_BUBBLES,
    EV_G_CANCELABLE,
    EV_G_COMPOSED,
    EV_G_DEFAULT_PREVENTED,
    EV_G_IS_TRUSTED,
    EV_G_TIMESTAMP,
    EV_G_RETURN_VALUE,
    EV_G_CANCEL_BUBBLE
};

static JSValue js_ev_getter(JSContext *ctx, JSValueConst this_val, int magic) {
    ev_data_t *ev = ev_unwrap(ctx, this_val);
    if (!ev) {
        return JS_ThrowTypeError(ctx, "Invalid Event receiver");
    }
    switch (magic) {
    case EV_G_TYPE:              return JS_NewString(ctx, ev->type ? ev->type : "");
    case EV_G_TARGET:            return JS_DupValue(ctx, ev->target);
    case EV_G_CURRENT_TARGET:    return JS_DupValue(ctx, ev->current_target);
    case EV_G_PHASE:             return JS_NewInt32(ctx, (int32_t)ev->phase);
    case EV_G_BUBBLES:           return JS_NewBool(ctx, ev->bubbles);
    case EV_G_CANCELABLE:        return JS_NewBool(ctx, ev->cancelable);
    case EV_G_COMPOSED:          return JS_NewBool(ctx, ev->composed);
    case EV_G_DEFAULT_PREVENTED: return JS_NewBool(ctx, ev->default_prevented);
    case EV_G_IS_TRUSTED:        return JS_NewBool(ctx, ev->is_trusted);
    case EV_G_TIMESTAMP:         return JS_NewFloat64(ctx, ev->time_stamp);
    case EV_G_RETURN_VALUE:      return JS_NewBool(ctx, !ev->default_prevented);
    case EV_G_CANCEL_BUBBLE:     return JS_NewBool(ctx, ev->stop_propagation);
    default:                     return JS_UNDEFINED;
    }
}

static JSValue js_ev_setter(JSContext *ctx, JSValueConst this_val, JSValueConst val, int magic) {
    ev_data_t *ev = ev_unwrap(ctx, this_val);
    if (!ev) {
        return JS_ThrowTypeError(ctx, "Invalid Event receiver");
    }
    if (magic == EV_G_RETURN_VALUE) {
        if (JS_ToBool(ctx, val) == 0 && ev->cancelable && !ev->in_passive) {
            ev->default_prevented = true;
        }
    } else if (magic == EV_G_CANCEL_BUBBLE) {
        if (JS_ToBool(ctx, val) > 0) {
            ev->stop_propagation = true;
        }
    }
    return JS_UNDEFINED;
}

static JSValue js_ev_prevent_default(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc;
    (void)argv;
    ev_data_t *ev = ev_unwrap(ctx, this_val);
    if (!ev) {
        return JS_ThrowTypeError(ctx, "Invalid Event receiver");
    }
    if (ev->cancelable && !ev->in_passive) {
        ev->default_prevented = true;
    }
    return JS_UNDEFINED;
}

static JSValue js_ev_stop_prop(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc;
    (void)argv;
    ev_data_t *ev = ev_unwrap(ctx, this_val);
    if (!ev) {
        return JS_ThrowTypeError(ctx, "Invalid Event receiver");
    }
    ev->stop_propagation = true;
    return JS_UNDEFINED;
}

static JSValue js_ev_stop_imm(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc;
    (void)argv;
    ev_data_t *ev = ev_unwrap(ctx, this_val);
    if (!ev) {
        return JS_ThrowTypeError(ctx, "Invalid Event receiver");
    }
    ev->stop_propagation = true;
    ev->stop_immediate   = true;
    return JS_UNDEFINED;
}

static JSValue js_ev_composed_path(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc;
    (void)argv;
    ev_data_t *ev = ev_unwrap(ctx, this_val);
    if (!ev) {
        return JS_ThrowTypeError(ctx, "Invalid Event receiver");
    }
    JSValue out = JS_NewArray(ctx);
    if (JS_IsArray(ev->composed_path)) {
        int64_t len = 0;
        if (JS_GetLength(ctx, ev->composed_path, &len) == 0 && len > 0) {
            for (int64_t i = 0; i < len; i++) {
                JSValue item = JS_GetPropertyInt64(ctx, ev->composed_path, i);
                (void)JS_SetPropertyInt64(ctx, out, i, item);
            }
        }
    }
    return out;
}

static JSValue js_ev_init_event(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    ev_data_t *ev = ev_unwrap(ctx, this_val);
    if (!ev || ev->dispatching || argc < 1) {
        return JS_UNDEFINED;
    }
    const char *t = JS_ToCString(ctx, argv[0]);
    if (!t) {
        return JS_EXCEPTION;
    }
    free(ev->type);
    ev->type = ev_strdup(t);
    JS_FreeCString(ctx, t);
    ev->bubbles           = (argc >= 2) ? (JS_ToBool(ctx, argv[1]) > 0) : false;
    ev->cancelable        = (argc >= 3) ? (JS_ToBool(ctx, argv[2]) > 0) : false;
    ev->default_prevented = false;
    ev->stop_propagation  = false;
    ev->stop_immediate    = false;
    return JS_UNDEFINED;
}

static JSValue js_ev_init_custom_event(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    JSValue r = js_ev_init_event(ctx, this_val, argc > 3 ? 3 : argc, argv);
    if (JS_IsException(r)) {
        return r;
    }
    JS_FreeValue(ctx, r);
    (void)JS_SetPropertyStr(ctx, this_val, "detail", argc >= 4 ? JS_DupValue(ctx, argv[3]) : JS_NULL);
    return JS_UNDEFINED;
}

static JSValue js_kb_get_modifier_state(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    if (argc < 1) {
        return JS_FALSE;
    }
    const char *key  = JS_ToCString(ctx, argv[0]);
    const char *prop = NULL;
    if (key) {
        if (strcmp(key, "Control") == 0) {
            prop = "ctrlKey";
        } else if (strcmp(key, "Shift") == 0) {
            prop = "shiftKey";
        } else if (strcmp(key, "Alt") == 0) {
            prop = "altKey";
        } else if (strcmp(key, "Meta") == 0) {
            prop = "metaKey";
        }
        JS_FreeCString(ctx, key);
    }
    if (!prop) {
        return JS_FALSE;
    }
    JSValue v = JS_GetPropertyStr(ctx, this_val, prop);
    bool    b = JS_ToBool(ctx, v) > 0;
    JS_FreeValue(ctx, v);
    return JS_NewBool(ctx, b);
}

/* Helper to copy optional property from init dict or set default */
static void ev_init_copy_val(JSContext *ctx, JSValueConst obj, JSValueConst init,
                             const char *prop, JSValue def_val) {
    if (JS_IsObject(init)) {
        JSValue v = JS_GetPropertyStr(ctx, init, prop);
        if (!JS_IsUndefined(v)) {
            JS_FreeValue(ctx, def_val);
            (void)JS_SetPropertyStr(ctx, obj, prop, v);
            return;
        }
    }
    (void)JS_SetPropertyStr(ctx, obj, prop, def_val);
}

static void ev_init_copy_bool(JSContext *ctx, JSValueConst obj, JSValueConst init,
                              const char *prop, bool def_b) {
    bool res = def_b;
    if (JS_IsObject(init)) {
        JSValue v = JS_GetPropertyStr(ctx, init, prop);
        if (!JS_IsUndefined(v)) {
            res = JS_ToBool(ctx, v) > 0;
            JS_FreeValue(ctx, v);
        }
    }
    (void)JS_SetPropertyStr(ctx, obj, prop, JS_NewBool(ctx, res));
}

static void ev_init_copy_num(JSContext *ctx, JSValueConst obj, JSValueConst init,
                             const char *prop, double def_n) {
    double res = def_n;
    if (JS_IsObject(init)) {
        JSValue v = JS_GetPropertyStr(ctx, init, prop);
        if (!JS_IsUndefined(v)) {
            double d = 0.0;
            if (JS_ToFloat64(ctx, &d, v) == 0 && !isnan(d)) {
                res = d;
            }
            JS_FreeValue(ctx, v);
        }
    }
    (void)JS_SetPropertyStr(ctx, obj, prop, JS_NewFloat64(ctx, res));
}

static void ev_init_copy_str(JSContext *ctx, JSValueConst obj, JSValueConst init,
                             const char *prop, const char *def_s) {
    if (JS_IsObject(init)) {
        JSValue v = JS_GetPropertyStr(ctx, init, prop);
        if (!JS_IsUndefined(v)) {
            JSValue sv = JS_ToString(ctx, v);
            JS_FreeValue(ctx, v);
            (void)JS_SetPropertyStr(ctx, obj, prop, sv);
            return;
        }
    }
    (void)JS_SetPropertyStr(ctx, obj, prop, JS_NewString(ctx, def_s));
}

static JSValue js_event_sub_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv, int magic) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) {
        return JS_EXCEPTION;
    }
    if (argc < 1) {
        return JS_ThrowTypeError(ctx, "Event constructor requires type argument");
    }
    const char *type = JS_ToCString(ctx, argv[0]);
    if (!type) {
        return JS_EXCEPTION;
    }

    JSValueConst init       = (argc >= 2 && JS_IsObject(argv[1])) ? argv[1] : JS_UNDEFINED;
    bool         bubbles    = false;
    bool         cancelable = false;
    bool         composed   = false;
    if (JS_IsObject(init)) {
        JSValue vb = JS_GetProperty(ctx, init, jctx->atoms.bubbles);
        JSValue vc = JS_GetProperty(ctx, init, jctx->atoms.cancelable);
        JSValue vm = JS_GetProperty(ctx, init, jctx->atoms.composed);
        bubbles    = JS_ToBool(ctx, vb) > 0;
        cancelable = JS_ToBool(ctx, vc) > 0;
        composed   = JS_ToBool(ctx, vm) > 0;
        JS_FreeValue(ctx, vb);
        JS_FreeValue(ctx, vc);
        JS_FreeValue(ctx, vm);
    }

    ev_ctx_state_t *st    = ev_state_get(jctx);
    JSValue         proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    if (!JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = (st && magic >= 0 && magic < EV_SUB_COUNT)
                    ? JS_DupValue(ctx, st->sub_protos[magic])
                    : JS_DupValue(ctx, jctx->protos[WEBR_CLS_EVENT]);
    }

    JSValue obj = ev_alloc_with_proto(jctx, proto, type, bubbles, cancelable, composed, false);
    JS_FreeValue(ctx, proto);
    JS_FreeCString(ctx, type);
    if (JS_IsException(obj)) {
        return JS_EXCEPTION;
    }

    switch (magic) {
    case EV_SUB_CUSTOM:
        ev_init_copy_val(ctx, obj, init, "detail", JS_NULL);
        break;
    case EV_SUB_UI:
        ev_init_copy_val(ctx, obj, init, "view", JS_NULL);
        ev_init_copy_num(ctx, obj, init, "detail", 0.0);
        break;
    case EV_SUB_MOUSE:
    case EV_SUB_POINTER:
        ev_init_copy_val(ctx, obj, init, "view", JS_NULL);
        ev_init_copy_num(ctx, obj, init, "detail", 0.0);
        ev_init_copy_num(ctx, obj, init, "clientX", 0.0);
        ev_init_copy_num(ctx, obj, init, "clientY", 0.0);
        ev_init_copy_num(ctx, obj, init, "pageX", 0.0);
        ev_init_copy_num(ctx, obj, init, "pageY", 0.0);
        ev_init_copy_num(ctx, obj, init, "screenX", 0.0);
        ev_init_copy_num(ctx, obj, init, "screenY", 0.0);
        ev_init_copy_num(ctx, obj, init, "offsetX", 0.0);
        ev_init_copy_num(ctx, obj, init, "offsetY", 0.0);
        ev_init_copy_num(ctx, obj, init, "button", 0.0);
        ev_init_copy_num(ctx, obj, init, "buttons", 0.0);
        ev_init_copy_bool(ctx, obj, init, "ctrlKey", false);
        ev_init_copy_bool(ctx, obj, init, "shiftKey", false);
        ev_init_copy_bool(ctx, obj, init, "altKey", false);
        ev_init_copy_bool(ctx, obj, init, "metaKey", false);
        ev_init_copy_val(ctx, obj, init, "relatedTarget", JS_NULL);
        if (magic == EV_SUB_POINTER) {
            ev_init_copy_num(ctx, obj, init, "pointerId", 1.0);
            ev_init_copy_num(ctx, obj, init, "width", 1.0);
            ev_init_copy_num(ctx, obj, init, "height", 1.0);
            ev_init_copy_num(ctx, obj, init, "pressure", 0.0);
            ev_init_copy_str(ctx, obj, init, "pointerType", "mouse");
            ev_init_copy_bool(ctx, obj, init, "isPrimary", true);
        }
        break;
    case EV_SUB_KEYBOARD:
        ev_init_copy_val(ctx, obj, init, "view", JS_NULL);
        ev_init_copy_num(ctx, obj, init, "detail", 0.0);
        ev_init_copy_str(ctx, obj, init, "key", "");
        ev_init_copy_str(ctx, obj, init, "code", "");
        ev_init_copy_num(ctx, obj, init, "location", 0.0);
        ev_init_copy_bool(ctx, obj, init, "ctrlKey", false);
        ev_init_copy_bool(ctx, obj, init, "shiftKey", false);
        ev_init_copy_bool(ctx, obj, init, "altKey", false);
        ev_init_copy_bool(ctx, obj, init, "metaKey", false);
        ev_init_copy_bool(ctx, obj, init, "repeat", false);
        ev_init_copy_bool(ctx, obj, init, "isComposing", false);
        ev_init_copy_num(ctx, obj, init, "keyCode", 0.0);
        ev_init_copy_num(ctx, obj, init, "which", 0.0);
        ev_init_copy_num(ctx, obj, init, "charCode", 0.0);
        break;
    case EV_SUB_INPUT:
        ev_init_copy_val(ctx, obj, init, "view", JS_NULL);
        ev_init_copy_num(ctx, obj, init, "detail", 0.0);
        ev_init_copy_val(ctx, obj, init, "data", JS_NULL);
        ev_init_copy_str(ctx, obj, init, "inputType", "");
        ev_init_copy_bool(ctx, obj, init, "isComposing", false);
        break;
    case EV_SUB_FOCUS:
        ev_init_copy_val(ctx, obj, init, "view", JS_NULL);
        ev_init_copy_num(ctx, obj, init, "detail", 0.0);
        ev_init_copy_val(ctx, obj, init, "relatedTarget", JS_NULL);
        break;
    case EV_SUB_MESSAGE:
        ev_init_copy_val(ctx, obj, init, "data", JS_NULL);
        ev_init_copy_str(ctx, obj, init, "origin", "");
        ev_init_copy_str(ctx, obj, init, "lastEventId", "");
        ev_init_copy_val(ctx, obj, init, "source", JS_NULL);
        ev_init_copy_val(ctx, obj, init, "ports", JS_NewArray(ctx));
        break;
    case EV_SUB_HASHCHANGE:
        ev_init_copy_str(ctx, obj, init, "oldURL", "");
        ev_init_copy_str(ctx, obj, init, "newURL", "");
        break;
    case EV_SUB_POPSTATE:
        ev_init_copy_val(ctx, obj, init, "state", JS_NULL);
        break;
    default:
        break;
    }

    return obj;
}

static const JSCFunctionListEntry ev_et_proto_funcs[] = {
    JS_CFUNC_DEF("addEventListener", 2, webr_js_et_add_listener),
    JS_CFUNC_DEF("removeEventListener", 2, webr_js_et_remove_listener),
    JS_CFUNC_DEF("dispatchEvent", 1, webr_js_et_dispatch_event)
};

static const JSCFunctionListEntry ev_proto_funcs[] = {
    JS_PROP_INT32_DEF("NONE", 0, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("CAPTURING_PHASE", 1, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("AT_TARGET", 2, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("BUBBLING_PHASE", 3, JS_PROP_ENUMERABLE),
    JS_CGETSET_MAGIC_DEF("type", js_ev_getter, NULL, EV_G_TYPE),
    JS_CGETSET_MAGIC_DEF("target", js_ev_getter, NULL, EV_G_TARGET),
    JS_CGETSET_MAGIC_DEF("srcElement", js_ev_getter, NULL, EV_G_TARGET),
    JS_CGETSET_MAGIC_DEF("currentTarget", js_ev_getter, NULL, EV_G_CURRENT_TARGET),
    JS_CGETSET_MAGIC_DEF("eventPhase", js_ev_getter, NULL, EV_G_PHASE),
    JS_CGETSET_MAGIC_DEF("bubbles", js_ev_getter, NULL, EV_G_BUBBLES),
    JS_CGETSET_MAGIC_DEF("cancelable", js_ev_getter, NULL, EV_G_CANCELABLE),
    JS_CGETSET_MAGIC_DEF("composed", js_ev_getter, NULL, EV_G_COMPOSED),
    JS_CGETSET_MAGIC_DEF("defaultPrevented", js_ev_getter, NULL, EV_G_DEFAULT_PREVENTED),
    JS_CGETSET_MAGIC_DEF("isTrusted", js_ev_getter, NULL, EV_G_IS_TRUSTED),
    JS_CGETSET_MAGIC_DEF("timeStamp", js_ev_getter, NULL, EV_G_TIMESTAMP),
    JS_CGETSET_MAGIC_DEF("returnValue", js_ev_getter, js_ev_setter, EV_G_RETURN_VALUE),
    JS_CGETSET_MAGIC_DEF("cancelBubble", js_ev_getter, js_ev_setter, EV_G_CANCEL_BUBBLE),
    JS_CFUNC_DEF("preventDefault", 0, js_ev_prevent_default),
    JS_CFUNC_DEF("stopPropagation", 0, js_ev_stop_prop),
    JS_CFUNC_DEF("stopImmediatePropagation", 0, js_ev_stop_imm),
    JS_CFUNC_DEF("composedPath", 0, js_ev_composed_path),
    JS_CFUNC_DEF("initEvent", 3, js_ev_init_event)
};

/* ==========================================================================
 * Event Dispatch Engine (Capture -> Target -> Bubble + Inline Handlers)
 * ========================================================================== */

typedef struct ev_snap_item {
    JSValue cb;
    bool    capture;
    bool    once;
    bool    passive;
} ev_snap_item_t;

static void ev_invoke_listener(webr_js_ctx_t *jctx, JSValueConst current_target,
                               JSValueConst cb, JSValueConst event_obj, ev_data_t *ev, bool passive) {
    JSContext *ctx = jctx->ctx;
    bool       prev_passive = ev->in_passive;
    ev->in_passive          = passive;

    JSValue ret = JS_UNDEFINED;
    if (JS_IsFunction(ctx, cb)) {
        ret = JS_Call(ctx, cb, current_target, 1, &event_obj);
    } else if (JS_IsObject(cb)) {
        JSValue hfn = JS_GetPropertyStr(ctx, cb, "handleEvent");
        if (JS_IsFunction(ctx, hfn)) {
            ret = JS_Call(ctx, hfn, cb, 1, &event_obj);
        }
        JS_FreeValue(ctx, hfn);
    }

    ev->in_passive = prev_passive;
    if (JS_IsException(ret)) {
        webr_js_record_exception(jctx, "event listener");
    } else {
        JS_FreeValue(ctx, ret);
    }
}

static void ev_invoke_inline_handler(webr_js_ctx_t *jctx, JSValueConst current_target,
                                     lxb_dom_node_t *lxb_node, JSValueConst event_obj, ev_data_t *ev) {
    if (ev->stop_immediate || !ev->type || ev->type[0] == '\0') {
        return;
    }
    JSContext *ctx = jctx->ctx;
    char       prop_name[96];
    size_t     tlen = strlen(ev->type);
    if (tlen + 3u > sizeof(prop_name)) {
        return;
    }
    prop_name[0] = 'o';
    prop_name[1] = 'n';
    memcpy(prop_name + 2u, ev->type, tlen + 1u);

    /* 1. JS IDL property el["on" + type] (e.g. btn.onclick = fn, port.onmessage = fn) */
    JSValue prop = JS_GetPropertyStr(ctx, current_target, prop_name);
    if (JS_IsFunction(ctx, prop)) {
        JSValue ret = JS_Call(ctx, prop, current_target, 1, &event_obj);
        JS_FreeValue(ctx, prop);
        if (JS_IsException(ret)) {
            webr_js_record_exception(jctx, prop_name);
        } else {
            if (JS_IsBool(ret) && JS_ToBool(ctx, ret) == 0 && ev->cancelable) {
                ev->default_prevented = true;
            }
            JS_FreeValue(ctx, ret);
        }
        return;
    }
    JS_FreeValue(ctx, prop);

    /* 2. HTML inline attribute on<type>="..." */
    if (!lxb_node || lxb_node->type != LXB_DOM_NODE_TYPE_ELEMENT) {
        return;
    }
    webr_str_view_t attr = webr_dom_get_attr(lxb_dom_interface_element(lxb_node), prop_name);
    if (!attr.ptr || attr.len == 0) {
        return;
    }

    /* Compile as (function(event){ <code> }) and call with this = current_target */
    size_t wrap_cap = attr.len + 32u;
    char  *wrapped  = (char *)malloc(wrap_cap);
    if (!wrapped) {
        return;
    }
    int n = snprintf(wrapped, wrap_cap, "(function(event){%.*s\n})", (int)attr.len, attr.ptr);
    if (n <= 0) {
        free(wrapped);
        return;
    }
    JSValue fn = JS_Eval(ctx, wrapped, (size_t)n, prop_name, JS_EVAL_TYPE_GLOBAL);
    free(wrapped);
    if (JS_IsException(fn)) {
        webr_js_record_exception(jctx, prop_name);
        return;
    }
    if (JS_IsFunction(ctx, fn)) {
        JSValue ret = JS_Call(ctx, fn, current_target, 1, &event_obj);
        if (JS_IsException(ret)) {
            webr_js_record_exception(jctx, prop_name);
        } else {
            if (JS_IsBool(ret) && JS_ToBool(ctx, ret) == 0 && ev->cancelable) {
                ev->default_prevented = true;
            }
            JS_FreeValue(ctx, ret);
        }
    }
    JS_FreeValue(ctx, fn);
}

static void ev_fire_target_listeners(webr_js_ctx_t *jctx, JSValueConst current_target,
                                     webr_event_listener_t **head, lxb_dom_node_t *lxb_node,
                                     JSValueConst event_obj, ev_data_t *ev, uint8_t phase) {
    JSContext *ctx = jctx->ctx;
    ev->phase      = phase;
    JS_FreeValue(ctx, ev->current_target);
    ev->current_target = JS_DupValue(ctx, current_target);

    if (head && *head) {
        size_t cap   = 0;
        size_t count = 0;
        for (webr_event_listener_t *cur = *head; cur; cur = cur->next) {
            if (strcmp(cur->type, ev->type) != 0) {
                continue;
            }
            if (phase == 1 && !cur->capture) {
                continue;
            }
            if (phase == 3 && cur->capture) {
                continue;
            }
            cap++;
        }

        if (cap > 0) {
            ev_snap_item_t *snap = (ev_snap_item_t *)malloc(cap * sizeof(ev_snap_item_t));
            if (snap) {
                for (webr_event_listener_t *cur = *head; cur && count < cap; cur = cur->next) {
                    if (strcmp(cur->type, ev->type) != 0) {
                        continue;
                    }
                    if (phase == 1 && !cur->capture) {
                        continue;
                    }
                    if (phase == 3 && cur->capture) {
                        continue;
                    }
                    snap[count].cb      = JS_DupValue(ctx, cur->callback);
                    snap[count].capture = cur->capture;
                    snap[count].once    = cur->once;
                    snap[count].passive = cur->passive;
                    count++;
                }

                for (size_t i = 0; i < count; i++) {
                    if (ev->stop_immediate) {
                        break;
                    }
                    if (!ev_listener_exists(*head, ctx, ev->type, snap[i].cb, snap[i].capture)) {
                        continue;
                    }
                    if (snap[i].once) {
                        ev_listener_remove_entry(ctx, head, ev->type, snap[i].cb, snap[i].capture);
                    }
                    ev_invoke_listener(jctx, current_target, snap[i].cb, event_obj, ev, snap[i].passive);
                }

                for (size_t i = 0; i < count; i++) {
                    JS_FreeValue(ctx, snap[i].cb);
                }
                free(snap);
            }
        }
    }

    if ((phase == 2 || phase == 3) && !ev->stop_immediate) {
        ev_invoke_inline_handler(jctx, current_target, lxb_node, event_obj, ev);
    }
}

bool webr_js_dispatch_event_on_node(webr_js_ctx_t *jctx, lxb_dom_node_t *target,
                                    JSValue event_obj, bool *out_default_prevented) {
    if (!jctx || !jctx->ctx || !target) {
        return false;
    }
    JSContext *ctx = jctx->ctx;
    ev_data_t *ev  = ev_unwrap(ctx, event_obj);
    if (!ev) {
        return false;
    }

    /* Build ancestor chain: path[0] = target ... path[count-1] = root */
    size_t           path_cap   = 32u;
    size_t           path_count = 0;
    lxb_dom_node_t **path_nodes = (lxb_dom_node_t **)malloc(path_cap * sizeof(lxb_dom_node_t *));
    if (!path_nodes) {
        return false;
    }

    for (lxb_dom_node_t *cur = target; cur; cur = cur->parent) {
        if (path_count == path_cap) {
            path_cap *= 2u;
            lxb_dom_node_t **grown = (lxb_dom_node_t **)realloc(path_nodes, path_cap * sizeof(lxb_dom_node_t *));
            if (!grown) {
                free(path_nodes);
                return false;
            }
            path_nodes = grown;
        }
        path_nodes[path_count++] = cur;
    }

    lxb_dom_node_t *doc_node = (jctx->env.doc && jctx->env.doc->lxb_doc)
                                   ? lxb_dom_interface_node(jctx->env.doc->lxb_doc)
                                   : NULL;
    bool include_window = (doc_node != NULL && path_count > 0 && path_nodes[path_count - 1u] == doc_node);
    if (include_window && strcmp(ev->type, "load") == 0 && target != doc_node) {
        include_window = false;
    }

    /* Wrap path nodes & construct composedPath array */
    JSValue *path_vals = (JSValue *)malloc(path_count * sizeof(JSValue));
    if (!path_vals) {
        free(path_nodes);
        return false;
    }
    JSValue cpath = JS_NewArray(ctx);
    for (size_t i = 0; i < path_count; i++) {
        path_vals[i] = webr_js_wrap_node(jctx, path_nodes[i]);
        (void)JS_SetPropertyUint32(ctx, cpath, (uint32_t)i, JS_DupValue(ctx, path_vals[i]));
    }
    if (include_window) {
        (void)JS_SetPropertyUint32(ctx, cpath, (uint32_t)path_count, JS_DupValue(ctx, jctx->window_obj));
    }

    JS_FreeValue(ctx, ev->target);
    ev->target = JS_DupValue(ctx, path_vals[0]);
    JS_FreeValue(ctx, ev->composed_path);
    ev->composed_path    = cpath;
    ev->dispatching      = true;
    ev->stop_propagation = false;
    ev->stop_immediate   = false;

    /* Phase 1: CAPTURING_PHASE (Window -> Document -> ... -> parent) */
    if (include_window && !ev->stop_propagation) {
        ev_fire_target_listeners(jctx, jctx->window_obj, &jctx->window_listeners, NULL, event_obj, ev, 1);
    }
    for (size_t i = path_count; i > 1 && !ev->stop_propagation; i--) {
        size_t            idx  = i - 1u;
        webr_node_slot_t *slot = jctx->env.doc ? webr_doc_slot_for_lxb(jctx->env.doc, path_nodes[idx]) : NULL;
        ev_fire_target_listeners(jctx, path_vals[idx], slot ? &slot->listeners : NULL, path_nodes[idx], event_obj, ev, 1);
    }

    /* Phase 2: AT_TARGET */
    if (!ev->stop_propagation) {
        webr_node_slot_t *tslot = jctx->env.doc ? webr_doc_slot_for_lxb(jctx->env.doc, path_nodes[0]) : NULL;
        ev_fire_target_listeners(jctx, path_vals[0], tslot ? &tslot->listeners : NULL, path_nodes[0], event_obj, ev, 2);
    }

    /* Phase 3: BUBBLING_PHASE (parent -> ... -> Document -> Window) */
    if (ev->bubbles && !ev->stop_propagation) {
        for (size_t i = 1; i < path_count && !ev->stop_propagation; i++) {
            webr_node_slot_t *slot = jctx->env.doc ? webr_doc_slot_for_lxb(jctx->env.doc, path_nodes[i]) : NULL;
            ev_fire_target_listeners(jctx, path_vals[i], slot ? &slot->listeners : NULL, path_nodes[i], event_obj, ev, 3);
        }
        if (include_window && !ev->stop_propagation) {
            ev_fire_target_listeners(jctx, jctx->window_obj, &jctx->window_listeners, NULL, event_obj, ev, 3);
        }
    }

    ev->dispatching = false;
    ev->phase       = 0;
    JS_FreeValue(ctx, ev->current_target);
    ev->current_target = JS_NULL;
    JS_FreeValue(ctx, ev->composed_path);
    ev->composed_path = JS_UNDEFINED;

    if (out_default_prevented) {
        *out_default_prevented = ev->default_prevented;
    }

    for (size_t i = 0; i < path_count; i++) {
        JS_FreeValue(ctx, path_vals[i]);
    }
    free(path_vals);
    free(path_nodes);
    return true;
}

bool webr_js_dispatch_event_on_window(webr_js_ctx_t *jctx, JSValue event_obj,
                                      bool *out_default_prevented) {
    if (!jctx || !jctx->ctx) {
        return false;
    }
    JSContext *ctx = jctx->ctx;
    ev_data_t *ev  = ev_unwrap(ctx, event_obj);
    if (!ev) {
        return false;
    }

    JSValue cpath = JS_NewArray(ctx);
    (void)JS_SetPropertyUint32(ctx, cpath, 0, JS_DupValue(ctx, jctx->window_obj));

    JS_FreeValue(ctx, ev->target);
    ev->target = JS_DupValue(ctx, jctx->window_obj);
    JS_FreeValue(ctx, ev->composed_path);
    ev->composed_path    = cpath;
    ev->dispatching      = true;
    ev->stop_propagation = false;
    ev->stop_immediate   = false;

    ev_fire_target_listeners(jctx, jctx->window_obj, &jctx->window_listeners, NULL, event_obj, ev, 2);

    ev->dispatching = false;
    ev->phase       = 0;
    JS_FreeValue(ctx, ev->current_target);
    ev->current_target = JS_NULL;
    JS_FreeValue(ctx, ev->composed_path);
    ev->composed_path = JS_UNDEFINED;

    if (out_default_prevented) {
        *out_default_prevented = ev->default_prevented;
    }
    return true;
}

JSValue webr_js_et_dispatch_event(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || argc < 1) {
        return JS_ThrowTypeError(ctx, "dispatchEvent requires an Event argument");
    }
    ev_data_t *ev = ev_unwrap(ctx, argv[0]);
    if (!ev) {
        return JS_ThrowTypeError(ctx, "dispatchEvent argument must be an Event");
    }

    bool dp = false;
    if (JS_IsUndefined(this_val) || JS_IsNull(this_val) || JS_IsStrictEqual(ctx, this_val, jctx->window_obj)) {
        (void)webr_js_dispatch_event_on_window(jctx, argv[0], &dp);
        return JS_NewBool(ctx, !dp);
    }

    lxb_dom_node_t *node = webr_js_unwrap_node(ctx, this_val);
    if (node) {
        (void)webr_js_dispatch_event_on_node(jctx, node, argv[0], &dp);
        return JS_NewBool(ctx, !dp);
    }

    /* Non-DOM EventTarget (MessagePort, AbortSignal, XHR, custom EventTarget) */
    webr_event_listener_t **head  = ev_get_listener_head(ctx, jctx, this_val, false, NULL, NULL);
    JSValue                 cpath = JS_NewArray(ctx);
    (void)JS_SetPropertyUint32(ctx, cpath, 0, JS_DupValue(ctx, this_val));

    JS_FreeValue(ctx, ev->target);
    ev->target = JS_DupValue(ctx, this_val);
    JS_FreeValue(ctx, ev->composed_path);
    ev->composed_path    = cpath;
    ev->dispatching      = true;
    ev->stop_propagation = false;
    ev->stop_immediate   = false;

    ev_fire_target_listeners(jctx, this_val, head, NULL, argv[0], ev, 2);

    ev->dispatching = false;
    ev->phase       = 0;
    JS_FreeValue(ctx, ev->current_target);
    ev->current_target = JS_NULL;
    JS_FreeValue(ctx, ev->composed_path);
    ev->composed_path = JS_UNDEFINED;

    return JS_NewBool(ctx, !ev->default_prevented);
}

/* ==========================================================================
 * Mode B Browser-Like Input Dispatchers (RFC-0003 §4.2)
 * ========================================================================== */

static void ev_reset_react_value_tracker(webr_js_ctx_t *jctx, lxb_dom_node_t *node,
                                         const char *prev_val, size_t prev_len) {
    JSContext *ctx     = jctx->ctx;
    JSValue    wrapper = webr_js_wrap_node(jctx, node);
    JSValue    tracker = JS_GetPropertyStr(ctx, wrapper, "_valueTracker");
    if (JS_IsObject(tracker)) {
        JSValue set_fn = JS_GetPropertyStr(ctx, tracker, "setValue");
        if (JS_IsFunction(ctx, set_fn)) {
            JSValue old_s = JS_NewStringLen(ctx, prev_val ? prev_val : "", prev_len);
            JSValue r     = JS_Call(ctx, set_fn, tracker, 1, &old_s);
            if (JS_IsException(r)) {
                webr_js_record_exception(jctx, "_valueTracker.setValue");
            } else {
                JS_FreeValue(ctx, r);
            }
            JS_FreeValue(ctx, old_s);
        }
        JS_FreeValue(ctx, set_fn);
    }
    JS_FreeValue(ctx, tracker);
    JS_FreeValue(ctx, wrapper);
}

static lxb_dom_element_t *ev_find_ancestor_tag(lxb_dom_node_t *node, lxb_tag_id_t tag_id) {
    for (lxb_dom_node_t *cur = node; cur; cur = cur->parent) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT && cur->local_name == tag_id) {
            return lxb_dom_interface_element(cur);
        }
    }
    return NULL;
}

static bool ev_is_checkbox_or_radio(lxb_dom_node_t *node, bool *out_is_radio) {
    if (!node || node->type != LXB_DOM_NODE_TYPE_ELEMENT || node->local_name != LXB_TAG_INPUT) {
        return false;
    }
    webr_str_view_t t = webr_dom_get_attr(lxb_dom_interface_element(node), "type");
    if (ev_ascii_ieq(t.ptr, t.len, "checkbox")) {
        if (out_is_radio) {
            *out_is_radio = false;
        }
        return true;
    }
    if (ev_ascii_ieq(t.ptr, t.len, "radio")) {
        if (out_is_radio) {
            *out_is_radio = true;
        }
        return true;
    }
    return false;
}

static void ev_uncheck_radio_siblings(webr_document_t *doc, lxb_dom_node_t *root,
                                      lxb_dom_node_t *except_node, webr_str_view_t name) {
    if (!root || !name.ptr || name.len == 0) {
        return;
    }
    for (lxb_dom_node_t *cur = root->first_child; cur; cur = cur->next) {
        if (cur != except_node && cur->type == LXB_DOM_NODE_TYPE_ELEMENT && cur->local_name == LXB_TAG_INPUT) {
            lxb_dom_element_t *el = lxb_dom_interface_element(cur);
            webr_str_view_t    t  = webr_dom_get_attr(el, "type");
            webr_str_view_t    n  = webr_dom_get_attr(el, "name");
            if (ev_ascii_ieq(t.ptr, t.len, "radio") && n.len == name.len &&
                memcmp(n.ptr, name.ptr, n.len) == 0) {
                webr_node_slot_t *s = webr_doc_slot_for_lxb(doc, cur);
                if (s) {
                    (void)webr_dom_set_checked(doc, s, false);
                }
            }
        }
        if (cur->first_child) {
            ev_uncheck_radio_siblings(doc, cur, except_node, name);
        }
    }
}

static bool ev_is_submit_control(lxb_dom_node_t *node) {
    for (lxb_dom_node_t *cur = node; cur; cur = cur->parent) {
        if (cur->type != LXB_DOM_NODE_TYPE_ELEMENT) {
            continue;
        }
        lxb_dom_element_t *el = lxb_dom_interface_element(cur);
        if (cur->local_name == LXB_TAG_BUTTON) {
            webr_str_view_t t = webr_dom_get_attr(el, "type");
            return !t.ptr || t.len == 0 || ev_ascii_ieq(t.ptr, t.len, "submit");
        }
        if (cur->local_name == LXB_TAG_INPUT) {
            webr_str_view_t t = webr_dom_get_attr(el, "type");
            return ev_ascii_ieq(t.ptr, t.len, "submit") || ev_ascii_ieq(t.ptr, t.len, "image");
        }
        if (cur->local_name == LXB_TAG_FORM) {
            return false;
        }
    }
    return false;
}

static JSValue ev_make_mouse_or_pointer(webr_js_ctx_t *jctx, int sub_id, const char *type, int buttons) {
    JSContext *ctx = jctx->ctx;
    JSValue    ev  = ev_new_sub_event(jctx, sub_id, type, true, true, true, true);
    if (JS_IsException(ev)) {
        return ev;
    }
    (void)JS_SetPropertyStr(ctx, ev, "view", JS_DupValue(ctx, jctx->window_obj));
    (void)JS_SetPropertyStr(ctx, ev, "detail", JS_NewInt32(ctx, 1));
    (void)JS_SetPropertyStr(ctx, ev, "clientX", JS_NewInt32(ctx, 0));
    (void)JS_SetPropertyStr(ctx, ev, "clientY", JS_NewInt32(ctx, 0));
    (void)JS_SetPropertyStr(ctx, ev, "pageX", JS_NewInt32(ctx, 0));
    (void)JS_SetPropertyStr(ctx, ev, "pageY", JS_NewInt32(ctx, 0));
    (void)JS_SetPropertyStr(ctx, ev, "screenX", JS_NewInt32(ctx, 0));
    (void)JS_SetPropertyStr(ctx, ev, "screenY", JS_NewInt32(ctx, 0));
    (void)JS_SetPropertyStr(ctx, ev, "button", JS_NewInt32(ctx, 0));
    (void)JS_SetPropertyStr(ctx, ev, "buttons", JS_NewInt32(ctx, buttons));
    (void)JS_SetPropertyStr(ctx, ev, "ctrlKey", JS_FALSE);
    (void)JS_SetPropertyStr(ctx, ev, "shiftKey", JS_FALSE);
    (void)JS_SetPropertyStr(ctx, ev, "altKey", JS_FALSE);
    (void)JS_SetPropertyStr(ctx, ev, "metaKey", JS_FALSE);
    (void)JS_SetPropertyStr(ctx, ev, "relatedTarget", JS_NULL);
    if (sub_id == EV_SUB_POINTER) {
        (void)JS_SetPropertyStr(ctx, ev, "pointerId", JS_NewInt32(ctx, 1));
        (void)JS_SetPropertyStr(ctx, ev, "width", JS_NewInt32(ctx, 1));
        (void)JS_SetPropertyStr(ctx, ev, "height", JS_NewInt32(ctx, 1));
        (void)JS_SetPropertyStr(ctx, ev, "pressure", JS_NewFloat64(ctx, buttons ? 0.5 : 0.0));
        (void)JS_SetPropertyStr(ctx, ev, "pointerType", JS_NewString(ctx, "mouse"));
        (void)JS_SetPropertyStr(ctx, ev, "isPrimary", JS_TRUE);
    }
    return ev;
}

static JSValue ev_make_focus(webr_js_ctx_t *jctx, const char *type, bool bubbles, JSValueConst related) {
    JSContext *ctx = jctx->ctx;
    JSValue    ev  = ev_new_sub_event(jctx, EV_SUB_FOCUS, type, bubbles, false, true, true);
    if (!JS_IsException(ev)) {
        (void)JS_SetPropertyStr(ctx, ev, "view", JS_DupValue(ctx, jctx->window_obj));
        (void)JS_SetPropertyStr(ctx, ev, "detail", JS_NewInt32(ctx, 0));
        (void)JS_SetPropertyStr(ctx, ev, "relatedTarget", JS_DupValue(ctx, related));
    }
    return ev;
}

static JSValue ev_make_input(webr_js_ctx_t *jctx, const char *type, bool cancelable,
                             const char *data, size_t data_len, const char *input_type) {
    JSContext *ctx = jctx->ctx;
    JSValue    ev  = ev_new_sub_event(jctx, EV_SUB_INPUT, type, true, cancelable, true, true);
    if (!JS_IsException(ev)) {
        (void)JS_SetPropertyStr(ctx, ev, "view", JS_DupValue(ctx, jctx->window_obj));
        (void)JS_SetPropertyStr(ctx, ev, "detail", JS_NewInt32(ctx, 0));
        (void)JS_SetProperty(ctx, ev, jctx->atoms.data,
                             data ? JS_NewStringLen(ctx, data, data_len) : JS_NULL);
        (void)JS_SetPropertyStr(ctx, ev, "inputType", JS_NewString(ctx, input_type ? input_type : "insertText"));
        (void)JS_SetPropertyStr(ctx, ev, "isComposing", JS_FALSE);
    }
    return ev;
}

typedef struct ev_key_info {
    char key[32];
    char code[32];
    int  key_code;
    bool ctrl;
    bool shift;
    bool alt;
    bool meta;
} ev_key_info_t;

static void ev_parse_key(const char *spec, ev_key_info_t *out) {
    memset(out, 0, sizeof(*out));
    if (!spec || spec[0] == '\0') {
        return;
    }

    const char *p = spec;
    while (p) {
        const char *plus = strchr(p, '+');
        if (!plus || plus == p) {
            break;
        }
        size_t plen = (size_t)(plus - p);
        if (ev_ascii_ieq(p, plen, "Control") || ev_ascii_ieq(p, plen, "Ctrl")) {
            out->ctrl = true;
            p         = plus + 1;
        } else if (ev_ascii_ieq(p, plen, "Shift")) {
            out->shift = true;
            p          = plus + 1;
        } else if (ev_ascii_ieq(p, plen, "Alt")) {
            out->alt = true;
            p        = plus + 1;
        } else if (ev_ascii_ieq(p, plen, "Meta") || ev_ascii_ieq(p, plen, "Cmd")) {
            out->meta = true;
            p         = plus + 1;
        } else {
            break;
        }
    }

    if (strcmp(p, "Space") == 0) {
        snprintf(out->key, sizeof(out->key), " ");
        snprintf(out->code, sizeof(out->code), "Space");
        out->key_code = 32;
        return;
    }
    snprintf(out->key, sizeof(out->key), "%s", p);

    static const struct {
        const char *key;
        const char *code;
        int         kc;
    } kmap[] = {
        { "Enter",      "Enter",      13 },
        { "Escape",     "Escape",     27 },
        { "Tab",        "Tab",        9  },
        { "Backspace",  "Backspace",  8  },
        { " ",          "Space",      32 },
        { "Delete",     "Delete",     46 },
        { "ArrowLeft",  "ArrowLeft",  37 },
        { "ArrowUp",    "ArrowUp",    38 },
        { "ArrowRight", "ArrowRight", 39 },
        { "ArrowDown",  "ArrowDown",  40 },
        { "Home",       "Home",       36 },
        { "End",        "End",        35 },
        { "PageUp",     "PageUp",     33 },
        { "PageDown",   "PageDown",   34 }
    };
    for (size_t i = 0; i < sizeof(kmap) / sizeof(kmap[0]); i++) {
        if (strcmp(p, kmap[i].key) == 0) {
            snprintf(out->code, sizeof(out->code), "%s", kmap[i].code);
            out->key_code = kmap[i].kc;
            return;
        }
    }

    if (p[0] != '\0' && p[1] == '\0') {
        unsigned char c = (unsigned char)p[0];
        if (c >= 'a' && c <= 'z') {
            snprintf(out->code, sizeof(out->code), "Key%c", (char)toupper(c));
            out->key_code = (int)toupper(c);
        } else if (c >= 'A' && c <= 'Z') {
            snprintf(out->code, sizeof(out->code), "Key%c", (char)c);
            out->key_code = (int)c;
            out->shift    = true;
        } else if (c >= '0' && c <= '9') {
            snprintf(out->code, sizeof(out->code), "Digit%c", (char)c);
            out->key_code = (int)c;
        } else {
            snprintf(out->code, sizeof(out->code), "%s", p);
            out->key_code = (int)c;
        }
    } else {
        snprintf(out->code, sizeof(out->code), "%s", p);
    }
}

static JSValue ev_make_keyboard(webr_js_ctx_t *jctx, const char *type, const ev_key_info_t *ki) {
    JSContext *ctx = jctx->ctx;
    JSValue    ev  = ev_new_sub_event(jctx, EV_SUB_KEYBOARD, type, true, true, true, true);
    if (!JS_IsException(ev)) {
        (void)JS_SetPropertyStr(ctx, ev, "view", JS_DupValue(ctx, jctx->window_obj));
        (void)JS_SetPropertyStr(ctx, ev, "detail", JS_NewInt32(ctx, 0));
        (void)JS_SetProperty(ctx, ev, jctx->atoms.key, JS_NewString(ctx, ki->key));
        (void)JS_SetProperty(ctx, ev, jctx->atoms.code, JS_NewString(ctx, ki->code));
        (void)JS_SetPropertyStr(ctx, ev, "location", JS_NewInt32(ctx, 0));
        (void)JS_SetPropertyStr(ctx, ev, "ctrlKey", JS_NewBool(ctx, ki->ctrl));
        (void)JS_SetPropertyStr(ctx, ev, "shiftKey", JS_NewBool(ctx, ki->shift));
        (void)JS_SetPropertyStr(ctx, ev, "altKey", JS_NewBool(ctx, ki->alt));
        (void)JS_SetPropertyStr(ctx, ev, "metaKey", JS_NewBool(ctx, ki->meta));
        (void)JS_SetPropertyStr(ctx, ev, "repeat", JS_FALSE);
        (void)JS_SetPropertyStr(ctx, ev, "isComposing", JS_FALSE);
        (void)JS_SetPropertyStr(ctx, ev, "keyCode", JS_NewInt32(ctx, ki->key_code));
        (void)JS_SetPropertyStr(ctx, ev, "which", JS_NewInt32(ctx, ki->key_code));
        (void)JS_SetPropertyStr(ctx, ev, "charCode",
                                JS_NewInt32(ctx, strcmp(type, "keypress") == 0 ? ki->key_code : 0));
    }
    return ev;
}

webr_status_t webr_js_dispatch_focus(webr_js_ctx_t *jctx, webr_node_id_t node_id) {
    if (!jctx || !jctx->ctx || !jctx->env.doc) {
        return WEBR_ERR_INVALID_ARG;
    }
    webr_document_t  *doc  = jctx->env.doc;
    webr_node_slot_t *slot = webr_doc_resolve_id(doc, node_id);
    if (!slot || !slot->lxb_node) {
        return WEBR_ERR_STALE_NODE;
    }
    if (doc->active_node_id == node_id) {
        return WEBR_OK;
    }

    uint64_t prev_deadline = jctx->deadline_ms;
    if (jctx->deadline_ms == 0) {
        webr_js_set_deadline(jctx, jctx->env.exec_timeout_ms ? jctx->env.exec_timeout_ms : 5000u);
    }

    webr_node_slot_t *prev_slot = doc->active_node_id ? webr_doc_resolve_id(doc, doc->active_node_id) : NULL;
    lxb_dom_node_t   *prev_node = prev_slot ? prev_slot->lxb_node : NULL;
    lxb_dom_node_t   *next_node = slot->lxb_node;

    JSContext *ctx      = jctx->ctx;
    JSValue    prev_val = prev_node ? webr_js_wrap_node(jctx, prev_node) : JS_NULL;
    JSValue    next_val = webr_js_wrap_node(jctx, next_node);

    doc->active_node_id = node_id;

    if (prev_node) {
        JSValue ev_blur = ev_make_focus(jctx, "blur", false, next_val);
        (void)webr_js_dispatch_event_on_node(jctx, prev_node, ev_blur, NULL);
        JS_FreeValue(ctx, ev_blur);

        JSValue ev_fout = ev_make_focus(jctx, "focusout", true, next_val);
        (void)webr_js_dispatch_event_on_node(jctx, prev_node, ev_fout, NULL);
        JS_FreeValue(ctx, ev_fout);
    }

    JSValue ev_foc = ev_make_focus(jctx, "focus", false, prev_val);
    (void)webr_js_dispatch_event_on_node(jctx, next_node, ev_foc, NULL);
    JS_FreeValue(ctx, ev_foc);

    JSValue ev_fin = ev_make_focus(jctx, "focusin", true, prev_val);
    (void)webr_js_dispatch_event_on_node(jctx, next_node, ev_fin, NULL);
    JS_FreeValue(ctx, ev_fin);

    JS_FreeValue(ctx, prev_val);
    JS_FreeValue(ctx, next_val);

    webr_js_drain_microtasks(jctx);
    webr_status_t res = jctx->timed_out ? WEBR_ERR_TIMEOUT : WEBR_OK;
    if (prev_deadline == 0) {
        jctx->deadline_ms = 0;
    }
    return res;
}

webr_status_t webr_js_dispatch_click(webr_js_ctx_t *jctx, webr_node_id_t node_id, bool *out_default_prevented) {
    if (!jctx || !jctx->ctx || !jctx->env.doc) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (out_default_prevented) {
        *out_default_prevented = false;
    }
    webr_document_t  *doc  = jctx->env.doc;
    webr_node_slot_t *slot = webr_doc_resolve_id(doc, node_id);
    if (!slot || !slot->lxb_node) {
        return WEBR_ERR_STALE_NODE;
    }
    lxb_dom_node_t *node = slot->lxb_node;
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT && webr_dom_is_disabled(lxb_dom_interface_element(node))) {
        return WEBR_ERR_DISABLED;
    }

    webr_js_activate_user(jctx);
    uint64_t prev_deadline = jctx->deadline_ms;
    if (jctx->deadline_ms == 0) {
        webr_js_set_deadline(jctx, jctx->env.exec_timeout_ms ? jctx->env.exec_timeout_ms : 5000u);
    }
    JSContext *ctx = jctx->ctx;

    /* 1. pointerdown */
    JSValue ev_pd = ev_make_mouse_or_pointer(jctx, EV_SUB_POINTER, "pointerdown", 1);
    (void)webr_js_dispatch_event_on_node(jctx, node, ev_pd, NULL);
    JS_FreeValue(ctx, ev_pd);

    /* 2. mousedown */
    bool    md_dp = false;
    JSValue ev_md = ev_make_mouse_or_pointer(jctx, EV_SUB_MOUSE, "mousedown", 1);
    (void)webr_js_dispatch_event_on_node(jctx, node, ev_md, &md_dp);
    JS_FreeValue(ctx, ev_md);

    /* 3. focus (unless mousedown was canceled) */
    if (!md_dp) {
        (void)webr_js_dispatch_focus(jctx, node_id);
    }

    /* 4. pointerup */
    JSValue ev_pu = ev_make_mouse_or_pointer(jctx, EV_SUB_POINTER, "pointerup", 0);
    (void)webr_js_dispatch_event_on_node(jctx, node, ev_pu, NULL);
    JS_FreeValue(ctx, ev_pu);

    /* 5. mouseup */
    JSValue ev_mu = ev_make_mouse_or_pointer(jctx, EV_SUB_MOUSE, "mouseup", 0);
    (void)webr_js_dispatch_event_on_node(jctx, node, ev_mu, NULL);
    JS_FreeValue(ctx, ev_mu);

    /* Pre-click checkbox/radio state activation (reverted if click defaultPrevented) */
    bool is_radio        = false;
    bool is_check_ctrl   = ev_is_checkbox_or_radio(node, &is_radio);
    bool prev_checked    = false;
    if (is_check_ctrl) {
        prev_checked = webr_dom_get_input_checked(slot);
        if (is_radio) {
            if (!prev_checked) {
                lxb_dom_element_t *form  = ev_find_ancestor_tag(node->parent, LXB_TAG_FORM);
                lxb_dom_node_t    *scope = form ? lxb_dom_interface_node(form)
                                                : lxb_dom_interface_node(doc->lxb_doc);
                ev_uncheck_radio_siblings(doc, scope, node,
                                          webr_dom_get_attr(lxb_dom_interface_element(node), "name"));
                (void)webr_dom_set_checked(doc, slot, true);
            }
        } else {
            (void)webr_dom_set_checked(doc, slot, !prev_checked);
        }
        ev_reset_react_value_tracker(jctx, node, prev_checked ? "true" : "false", prev_checked ? 4u : 5u);
    }

    /* 6. click */
    bool    click_dp = false;
    JSValue ev_ck    = ev_make_mouse_or_pointer(jctx, EV_SUB_MOUSE, "click", 0);
    (void)webr_js_dispatch_event_on_node(jctx, node, ev_ck, &click_dp);
    JS_FreeValue(ctx, ev_ck);

    if (is_check_ctrl) {
        if (click_dp) {
            (void)webr_dom_set_checked(doc, slot, prev_checked);
        } else if (!is_radio || !prev_checked) {
            JSValue ev_inp = webr_js_new_event(jctx, "input", true, false, true, true);
            (void)webr_js_dispatch_event_on_node(jctx, node, ev_inp, NULL);
            JS_FreeValue(ctx, ev_inp);

            JSValue ev_chg = webr_js_new_event(jctx, "change", true, false, false, true);
            (void)webr_js_dispatch_event_on_node(jctx, node, ev_chg, NULL);
            JS_FreeValue(ctx, ev_chg);
        }
    }

    /* Submit button inside <form>: dispatch form submit event when click not prevented */
    if (!click_dp && ev_is_submit_control(node)) {
        lxb_dom_element_t *form = ev_find_ancestor_tag(node->parent, LXB_TAG_FORM);
        if (form) {
            webr_node_id_t form_id   = webr_doc_id_for_lxb(doc, lxb_dom_interface_node(form));
            bool           submit_dp = false;
            if (form_id != WEBR_NODE_ID_NULL) {
                (void)webr_js_dispatch_submit(jctx, form_id, &submit_dp);
                if (submit_dp) {
                    click_dp = true;
                }
            }
        }
    }

    webr_js_drain_microtasks(jctx);
    if (out_default_prevented) {
        *out_default_prevented = click_dp;
    }
    webr_status_t res = jctx->timed_out ? WEBR_ERR_TIMEOUT : WEBR_OK;
    if (prev_deadline == 0) {
        jctx->deadline_ms = 0;
    }
    return res;
}

static size_t ev_utf8_char_len(const char *s, size_t remaining) {
    if (remaining == 0) {
        return 0;
    }
    unsigned char c = (unsigned char)s[0];
    size_t        n = 1u;
    if ((c & 0xE0u) == 0xC0u) {
        n = 2u;
    } else if ((c & 0xF0u) == 0xE0u) {
        n = 3u;
    } else if ((c & 0xF8u) == 0xF0u) {
        n = 4u;
    }
    return n <= remaining ? n : remaining;
}

webr_status_t webr_js_dispatch_fill(webr_js_ctx_t *jctx, webr_node_id_t node_id,
                                    const char *text, size_t len, bool key_by_key) {
    if (!jctx || !jctx->ctx || !jctx->env.doc) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (!text && len > 0) {
        return WEBR_ERR_INVALID_ARG;
    }
    webr_document_t  *doc  = jctx->env.doc;
    webr_node_slot_t *slot = webr_doc_resolve_id(doc, node_id);
    if (!slot || !slot->lxb_node) {
        return WEBR_ERR_STALE_NODE;
    }
    lxb_dom_node_t *node = slot->lxb_node;
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT && webr_dom_is_disabled(lxb_dom_interface_element(node))) {
        return WEBR_ERR_DISABLED;
    }

    webr_js_activate_user(jctx);
    uint64_t prev_deadline = jctx->deadline_ms;
    if (jctx->deadline_ms == 0) {
        webr_js_set_deadline(jctx, jctx->env.exec_timeout_ms ? jctx->env.exec_timeout_ms : 5000u);
    }
    JSContext *ctx = jctx->ctx;

    (void)webr_js_dispatch_focus(jctx, node_id);

    if (!key_by_key || len == 0) {
        const char *itype  = (len == 0) ? "deleteContentBackward" : "insertText";
        bool        bi_dp  = false;
        JSValue     ev_bi  = ev_make_input(jctx, "beforeinput", true, len > 0 ? text : NULL, len, itype);
        (void)webr_js_dispatch_event_on_node(jctx, node, ev_bi, &bi_dp);
        JS_FreeValue(ctx, ev_bi);

        if (!bi_dp) {
            webr_str_view_t prev_v = webr_dom_get_input_value(doc, slot);
            char           *prev_c = prev_v.ptr ? (char *)malloc(prev_v.len + 1u) : NULL;
            size_t          prev_l = prev_v.len;
            if (prev_c && prev_l > 0) {
                memcpy(prev_c, prev_v.ptr, prev_l);
                prev_c[prev_l] = '\0';
            }

            webr_status_t st = webr_dom_set_dirty_value(doc, slot, text ? text : "", len);
            if (st != WEBR_OK) {
                free(prev_c);
                if (prev_deadline == 0) {
                    jctx->deadline_ms = 0;
                }
                return st;
            }
            ev_reset_react_value_tracker(jctx, node, prev_c ? prev_c : "", prev_c ? prev_l : 0u);
            free(prev_c);

            JSValue ev_in = ev_make_input(jctx, "input", false, len > 0 ? text : NULL, len, itype);
            (void)webr_js_dispatch_event_on_node(jctx, node, ev_in, NULL);
            JS_FreeValue(ctx, ev_in);

            JSValue ev_ch = webr_js_new_event(jctx, "change", true, false, false, true);
            (void)webr_js_dispatch_event_on_node(jctx, node, ev_ch, NULL);
            JS_FreeValue(ctx, ev_ch);
        }
    } else {
        /* Key-by-key mode: reset to empty then type each UTF-8 codepoint */
        webr_sbuf_t acc;
        webr_sbuf_init(&acc, NULL);

        size_t pos = 0;
        while (pos < len && !jctx->timed_out) {
            size_t clen = ev_utf8_char_len(text + pos, len - pos);
            char   ch_str[8];
            memcpy(ch_str, text + pos, clen);
            ch_str[clen] = '\0';

            ev_key_info_t ki;
            ev_parse_key(ch_str, &ki);

            bool    kd_dp = false;
            JSValue ev_kd = ev_make_keyboard(jctx, "keydown", &ki);
            (void)webr_js_dispatch_event_on_node(jctx, node, ev_kd, &kd_dp);
            JS_FreeValue(ctx, ev_kd);

            if (!kd_dp) {
                bool    bi_dp = false;
                JSValue ev_bi = ev_make_input(jctx, "beforeinput", true, ch_str, clen, "insertText");
                (void)webr_js_dispatch_event_on_node(jctx, node, ev_bi, &bi_dp);
                JS_FreeValue(ctx, ev_bi);

                if (!bi_dp) {
                    webr_str_view_t prev_v = webr_dom_get_input_value(doc, slot);
                    char           *prev_c = prev_v.ptr ? (char *)malloc(prev_v.len + 1u) : NULL;
                    size_t          prev_l = prev_v.len;
                    if (prev_c && prev_l > 0) {
                        memcpy(prev_c, prev_v.ptr, prev_l);
                        prev_c[prev_l] = '\0';
                    }

                    (void)webr_sbuf_append(&acc, ch_str, clen);
                    (void)webr_dom_set_dirty_value(doc, slot, acc.data ? acc.data : "", acc.len);
                    ev_reset_react_value_tracker(jctx, node, prev_c ? prev_c : "", prev_c ? prev_l : 0u);
                    free(prev_c);

                    JSValue ev_in = ev_make_input(jctx, "input", false, ch_str, clen, "insertText");
                    (void)webr_js_dispatch_event_on_node(jctx, node, ev_in, NULL);
                    JS_FreeValue(ctx, ev_in);
                }
            }

            JSValue ev_ku = ev_make_keyboard(jctx, "keyup", &ki);
            (void)webr_js_dispatch_event_on_node(jctx, node, ev_ku, NULL);
            JS_FreeValue(ctx, ev_ku);

            webr_js_drain_microtasks(jctx);
            pos += clen;
        }
        webr_sbuf_free(&acc);

        JSValue ev_ch = webr_js_new_event(jctx, "change", true, false, false, true);
        (void)webr_js_dispatch_event_on_node(jctx, node, ev_ch, NULL);
        JS_FreeValue(ctx, ev_ch);
    }

    webr_js_drain_microtasks(jctx);
    webr_status_t res = jctx->timed_out ? WEBR_ERR_TIMEOUT : WEBR_OK;
    if (prev_deadline == 0) {
        jctx->deadline_ms = 0;
    }
    return res;
}

static void ev_select_single_option(webr_document_t *doc, lxb_dom_node_t *root, webr_node_slot_t *chosen) {
    for (lxb_dom_node_t *cur = root->first_child; cur; cur = cur->next) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT && cur->local_name == LXB_TAG_OPTION) {
            webr_node_slot_t *s = webr_doc_slot_for_lxb(doc, cur);
            if (s) {
                (void)webr_dom_set_selected(doc, s, s == chosen);
            }
        }
        if (cur->first_child) {
            ev_select_single_option(doc, cur, chosen);
        }
    }
}

webr_status_t webr_js_dispatch_select(webr_js_ctx_t *jctx, webr_node_id_t node_id) {
    if (!jctx || !jctx->ctx || !jctx->env.doc) {
        return WEBR_ERR_INVALID_ARG;
    }
    webr_document_t  *doc  = jctx->env.doc;
    webr_node_slot_t *slot = webr_doc_resolve_id(doc, node_id);
    if (!slot || !slot->lxb_node) {
        return WEBR_ERR_STALE_NODE;
    }
    lxb_dom_node_t *node = slot->lxb_node;
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT && webr_dom_is_disabled(lxb_dom_interface_element(node))) {
        return WEBR_ERR_DISABLED;
    }

    webr_js_activate_user(jctx);
    uint64_t prev_deadline = jctx->deadline_ms;
    if (jctx->deadline_ms == 0) {
        webr_js_set_deadline(jctx, jctx->env.exec_timeout_ms ? jctx->env.exec_timeout_ms : 5000u);
    }
    JSContext *ctx = jctx->ctx;

    lxb_dom_node_t *dispatch_target = node;
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT && node->local_name == LXB_TAG_OPTION) {
        lxb_dom_element_t *sel_el = ev_find_ancestor_tag(node->parent, LXB_TAG_SELECT);
        if (sel_el) {
            if (webr_dom_is_disabled(sel_el)) {
                if (prev_deadline == 0) {
                    jctx->deadline_ms = 0;
                }
                return WEBR_ERR_DISABLED;
            }
            dispatch_target = lxb_dom_interface_node(sel_el);
            webr_node_slot_t *sel_slot = webr_doc_slot_for_lxb(doc, dispatch_target);
            webr_str_view_t   prev_v   = sel_slot ? webr_dom_get_input_value(doc, sel_slot)
                                                  : (webr_str_view_t){ NULL, 0 };
            char             *prev_c   = prev_v.ptr ? (char *)malloc(prev_v.len + 1u) : NULL;
            if (prev_c && prev_v.len > 0) {
                memcpy(prev_c, prev_v.ptr, prev_v.len);
                prev_c[prev_v.len] = '\0';
            }

            if (webr_dom_has_attr(sel_el, "multiple")) {
                (void)webr_dom_set_selected(doc, slot, true);
            } else {
                ev_select_single_option(doc, dispatch_target, slot);
            }
            ev_reset_react_value_tracker(jctx, dispatch_target, prev_c ? prev_c : "", prev_c ? prev_v.len : 0u);
            free(prev_c);
        } else {
            (void)webr_dom_set_selected(doc, slot, true);
        }
    }

    webr_node_id_t target_id = webr_doc_id_for_lxb(doc, dispatch_target);
    if (target_id != WEBR_NODE_ID_NULL) {
        (void)webr_js_dispatch_focus(jctx, target_id);
    }

    JSValue ev_in = webr_js_new_event(jctx, "input", true, false, true, true);
    (void)webr_js_dispatch_event_on_node(jctx, dispatch_target, ev_in, NULL);
    JS_FreeValue(ctx, ev_in);

    JSValue ev_ch = webr_js_new_event(jctx, "change", true, false, false, true);
    (void)webr_js_dispatch_event_on_node(jctx, dispatch_target, ev_ch, NULL);
    JS_FreeValue(ctx, ev_ch);

    webr_js_drain_microtasks(jctx);
    webr_status_t res = jctx->timed_out ? WEBR_ERR_TIMEOUT : WEBR_OK;
    if (prev_deadline == 0) {
        jctx->deadline_ms = 0;
    }
    return res;
}

webr_status_t webr_js_dispatch_press(webr_js_ctx_t *jctx, webr_node_id_t node_id,
                                     const char *key, bool *out_default_prevented) {
    if (!jctx || !jctx->ctx || !jctx->env.doc || !key) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (out_default_prevented) {
        *out_default_prevented = false;
    }

    webr_document_t  *doc  = jctx->env.doc;
    webr_node_slot_t *slot = NULL;
    lxb_dom_node_t   *node = NULL;

    if (node_id != WEBR_NODE_ID_NULL) {
        slot = webr_doc_resolve_id(doc, node_id);
        if (!slot || !slot->lxb_node) {
            return WEBR_ERR_STALE_NODE;
        }
        node = slot->lxb_node;
    } else if (doc->active_node_id != WEBR_NODE_ID_NULL) {
        slot = webr_doc_resolve_id(doc, doc->active_node_id);
        if (slot) {
            node = slot->lxb_node;
        }
    }
    if (!node && doc->lxb_doc) {
        if (doc->lxb_doc->body) {
            node = lxb_dom_interface_node(doc->lxb_doc->body);
        } else {
            node = lxb_dom_interface_node(doc->lxb_doc);
        }
    }
    if (!node) {
        return WEBR_ERR_NOT_FOUND;
    }

    webr_js_activate_user(jctx);
    uint64_t prev_deadline = jctx->deadline_ms;
    if (jctx->deadline_ms == 0) {
        webr_js_set_deadline(jctx, jctx->env.exec_timeout_ms ? jctx->env.exec_timeout_ms : 5000u);
    }
    JSContext *ctx = jctx->ctx;

    ev_key_info_t ki;
    ev_parse_key(key, &ki);

    bool    kd_dp = false;
    JSValue ev_kd = ev_make_keyboard(jctx, "keydown", &ki);
    (void)webr_js_dispatch_event_on_node(jctx, node, ev_kd, &kd_dp);
    JS_FreeValue(ctx, ev_kd);

    if (!kd_dp) {
        bool is_enter = (strcmp(ki.key, "Enter") == 0);
        bool is_space = (strcmp(ki.key, " ") == 0);
        if (is_enter || (ki.key[0] != '\0' && ki.key[1] == '\0' && !ki.ctrl && !ki.alt && !ki.meta)) {
            JSValue ev_kp = ev_make_keyboard(jctx, "keypress", &ki);
            (void)webr_js_dispatch_event_on_node(jctx, node, ev_kp, NULL);
            JS_FreeValue(ctx, ev_kp);
        }
        if (is_enter && node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            if (node->local_name == LXB_TAG_INPUT) {
                lxb_dom_element_t *form = ev_find_ancestor_tag(node->parent, LXB_TAG_FORM);
                if (form) {
                    webr_node_id_t fid = webr_doc_id_for_lxb(doc, lxb_dom_interface_node(form));
                    if (fid != WEBR_NODE_ID_NULL) {
                        bool sdp = false;
                        (void)webr_js_dispatch_submit(jctx, fid, &sdp);
                        if (sdp) {
                            kd_dp = true;
                        }
                    }
                }
            } else if (node->local_name == LXB_TAG_BUTTON || node->local_name == LXB_TAG_A) {
                webr_node_id_t tid = webr_doc_id_for_lxb(doc, node);
                if (tid != WEBR_NODE_ID_NULL) {
                    bool cdp = false;
                    (void)webr_js_dispatch_click(jctx, tid, &cdp);
                    if (cdp) {
                        kd_dp = true;
                    }
                }
            }
        } else if (is_space && node->type == LXB_DOM_NODE_TYPE_ELEMENT && node->local_name == LXB_TAG_BUTTON) {
            webr_node_id_t tid = webr_doc_id_for_lxb(doc, node);
            if (tid != WEBR_NODE_ID_NULL) {
                bool cdp = false;
                (void)webr_js_dispatch_click(jctx, tid, &cdp);
                if (cdp) {
                    kd_dp = true;
                }
            }
        }
    }

    JSValue ev_ku = ev_make_keyboard(jctx, "keyup", &ki);
    (void)webr_js_dispatch_event_on_node(jctx, node, ev_ku, NULL);
    JS_FreeValue(ctx, ev_ku);

    webr_js_drain_microtasks(jctx);
    if (out_default_prevented) {
        *out_default_prevented = kd_dp;
    }
    webr_status_t res = jctx->timed_out ? WEBR_ERR_TIMEOUT : WEBR_OK;
    if (prev_deadline == 0) {
        jctx->deadline_ms = 0;
    }
    return res;
}

webr_status_t webr_js_dispatch_submit(webr_js_ctx_t *jctx, webr_node_id_t form_id, bool *out_default_prevented) {
    if (!jctx || !jctx->ctx || !jctx->env.doc) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (out_default_prevented) {
        *out_default_prevented = false;
    }
    webr_document_t  *doc  = jctx->env.doc;
    webr_node_slot_t *slot = webr_doc_resolve_id(doc, form_id);
    if (!slot || !slot->lxb_node) {
        return WEBR_ERR_STALE_NODE;
    }

    webr_js_activate_user(jctx);
    uint64_t prev_deadline = jctx->deadline_ms;
    if (jctx->deadline_ms == 0) {
        webr_js_set_deadline(jctx, jctx->env.exec_timeout_ms ? jctx->env.exec_timeout_ms : 5000u);
    }

    bool    dp = false;
    JSValue ev = webr_js_new_event(jctx, "submit", true, true, false, true);
    (void)webr_js_dispatch_event_on_node(jctx, slot->lxb_node, ev, &dp);
    JS_FreeValue(jctx->ctx, ev);

    webr_js_drain_microtasks(jctx);
    if (out_default_prevented) {
        *out_default_prevented = dp;
    }
    webr_status_t res = jctx->timed_out ? WEBR_ERR_TIMEOUT : WEBR_OK;
    if (prev_deadline == 0) {
        jctx->deadline_ms = 0;
    }
    return res;
}

/* ==========================================================================
 * Init & Cleanup
 * ========================================================================== */

bool webr_js_init_events(webr_js_ctx_t *jctx) {
    if (!jctx || !jctx->rt || !jctx->ctx) {
        return false;
    }
    JSRuntime *rt     = jctx->rt;
    JSContext *ctx    = jctx->ctx;
    JSValue    global = jctx->window_obj;

    static const JSClassDef et_def = {
        "EventTarget", ev_et_finalizer, ev_et_gc_mark, NULL, NULL
    };
    static const JSClassDef ev_def = {
        "Event", ev_finalizer, ev_gc_mark, NULL, NULL
    };
    if (JS_NewClass(rt, jctx->classes[WEBR_CLS_EVENT_TARGET], &et_def) < 0 ||
        JS_NewClass(rt, jctx->classes[WEBR_CLS_EVENT], &ev_def) < 0) {
        return false;
    }

    ev_ctx_state_t *st = (ev_ctx_state_t *)calloc(1u, sizeof(*st));
    if (!st) {
        return false;
    }
    st->jctx = jctx;
    for (size_t i = 0; i < EV_SUB_COUNT; i++) {
        st->sub_protos[i] = JS_UNDEFINED;
    }
    JSValue priv_sym  = JS_NewPrivateSymbol(ctx, "webr.listeners");
    st->sym_listeners = JS_ValueToAtom(ctx, priv_sym);
    JS_FreeValue(ctx, priv_sym);

    webr_mutex_lock(&g_ev_state_mu);
    st->next        = g_ev_state_head;
    g_ev_state_head = st;
    webr_mutex_unlock(&g_ev_state_mu);

    /* 1. EventTarget prototype & constructor */
    JSValue et_proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, et_proto, ev_et_proto_funcs,
                               (int)(sizeof(ev_et_proto_funcs) / sizeof(ev_et_proto_funcs[0])));
    JS_SetClassProto(ctx, jctx->classes[WEBR_CLS_EVENT_TARGET], JS_DupValue(ctx, et_proto));
    jctx->protos[WEBR_CLS_EVENT_TARGET] = et_proto;

    JSValue et_ctor = JS_NewCFunction2(ctx, js_et_ctor, "EventTarget", 0, JS_CFUNC_constructor, 0);
    JS_SetConstructor(ctx, et_ctor, et_proto);
    (void)JS_SetPropertyStr(ctx, global, "EventTarget", et_ctor);

    /* Expose EventTarget methods directly on window/globalThis */
    (void)JS_SetPropertyStr(ctx, global, "addEventListener",
                            JS_NewCFunction(ctx, webr_js_et_add_listener, "addEventListener", 2));
    (void)JS_SetPropertyStr(ctx, global, "removeEventListener",
                            JS_NewCFunction(ctx, webr_js_et_remove_listener, "removeEventListener", 2));
    (void)JS_SetPropertyStr(ctx, global, "dispatchEvent",
                            JS_NewCFunction(ctx, webr_js_et_dispatch_event, "dispatchEvent", 1));

    /* 2. Event base prototype & constructor */
    JSValue ev_proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, ev_proto, ev_proto_funcs,
                               (int)(sizeof(ev_proto_funcs) / sizeof(ev_proto_funcs[0])));
    JS_SetClassProto(ctx, jctx->classes[WEBR_CLS_EVENT], JS_DupValue(ctx, ev_proto));
    jctx->protos[WEBR_CLS_EVENT]  = ev_proto;
    st->sub_protos[EV_SUB_EVENT]  = JS_DupValue(ctx, ev_proto);

    /* 3. Table-driven Event & subclass hierarchy */
    static const struct {
        int         sub_id;
        int         parent_id;
        const char *name;
    } sub_table[] = {
        { EV_SUB_EVENT,      -1,           "Event"           },
        { EV_SUB_CUSTOM,     EV_SUB_EVENT, "CustomEvent"     },
        { EV_SUB_UI,         EV_SUB_EVENT, "UIEvent"         },
        { EV_SUB_MOUSE,      EV_SUB_UI,    "MouseEvent"      },
        { EV_SUB_POINTER,    EV_SUB_MOUSE, "PointerEvent"    },
        { EV_SUB_KEYBOARD,   EV_SUB_UI,    "KeyboardEvent"   },
        { EV_SUB_INPUT,      EV_SUB_UI,    "InputEvent"      },
        { EV_SUB_FOCUS,      EV_SUB_UI,    "FocusEvent"      },
        { EV_SUB_MESSAGE,    EV_SUB_EVENT, "MessageEvent"    },
        { EV_SUB_HASHCHANGE, EV_SUB_EVENT, "HashChangeEvent" },
        { EV_SUB_POPSTATE,   EV_SUB_EVENT, "PopStateEvent"   }
    };

    for (size_t i = 0; i < sizeof(sub_table) / sizeof(sub_table[0]); i++) {
        int     sid = sub_table[i].sub_id;
        int     pid = sub_table[i].parent_id;
        JSValue proto;
        if (sid == EV_SUB_EVENT) {
            proto = st->sub_protos[EV_SUB_EVENT];
        } else {
            proto               = JS_NewObjectProto(ctx, st->sub_protos[pid]);
            st->sub_protos[sid] = proto;
        }

        if (sid == EV_SUB_CUSTOM) {
            (void)JS_SetPropertyStr(ctx, proto, "initCustomEvent",
                                    JS_NewCFunction(ctx, js_ev_init_custom_event, "initCustomEvent", 4));
        } else if (sid == EV_SUB_KEYBOARD) {
            (void)JS_SetPropertyStr(ctx, proto, "getModifierState",
                                    JS_NewCFunction(ctx, js_kb_get_modifier_state, "getModifierState", 1));
        }

        JSValue ctor = JS_NewCFunctionMagic(ctx, js_event_sub_ctor, sub_table[i].name, 1,
                                            JS_CFUNC_constructor_magic, sid);
        JS_SetConstructor(ctx, ctor, proto);
        if (sid == EV_SUB_EVENT) {
            (void)JS_SetPropertyStr(ctx, ctor, "NONE", JS_NewInt32(ctx, 0));
            (void)JS_SetPropertyStr(ctx, ctor, "CAPTURING_PHASE", JS_NewInt32(ctx, 1));
            (void)JS_SetPropertyStr(ctx, ctor, "AT_TARGET", JS_NewInt32(ctx, 2));
            (void)JS_SetPropertyStr(ctx, ctor, "BUBBLING_PHASE", JS_NewInt32(ctx, 3));
        }
        (void)JS_SetPropertyStr(ctx, global, sub_table[i].name, ctor);
    }

    return true;
}

void webr_js_cleanup_events(webr_js_ctx_t *jctx) {
    if (!jctx) {
        return;
    }

    /* 1. Free window-level listeners */
    webr_js_free_listeners(jctx->ctx, &jctx->window_listeners);

    /* 2. Free all DOM node listeners before JS_FreeContext/JS_FreeRuntime */
    if (jctx->env.doc && jctx->ctx) {
        webr_slab_t *slab = &jctx->env.doc->node_slab;
        for (uint32_t idx = 1u; idx <= slab->bump_next; idx++) {
            uint32_t zero_based = idx - 1u;
            size_t   blk_idx    = (size_t)(zero_based / slab->slots_per_block);
            uint32_t off        = zero_based % slab->slots_per_block;
            if (blk_idx >= slab->block_count || !slab->blocks[blk_idx]->alive[off]) {
                continue;
            }
            webr_node_slot_t *slot = (webr_node_slot_t *)webr_slab_get_slot(slab, idx);
            if (slot && slot->listeners) {
                webr_js_free_listeners(jctx->ctx, &slot->listeners);
            }
        }
    }

    /* 3. Unlink & free per-context event state */
    ev_ctx_state_t *st = NULL;
    webr_mutex_lock(&g_ev_state_mu);
    ev_ctx_state_t **pp = &g_ev_state_head;
    while (*pp) {
        if ((*pp)->jctx == jctx) {
            st  = *pp;
            *pp = st->next;
            break;
        }
        pp = &(*pp)->next;
    }
    webr_mutex_unlock(&g_ev_state_mu);

    if (st) {
        if (jctx->ctx) {
            for (size_t i = 0; i < EV_SUB_COUNT; i++) {
                JS_FreeValue(jctx->ctx, st->sub_protos[i]);
            }
            if (st->sym_listeners != JS_ATOM_NULL) {
                JS_FreeAtom(jctx->ctx, st->sym_listeners);
            }
        }
        free(st);
    }
}
