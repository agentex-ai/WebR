#include "js/webr_js_internal.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * WebR Tier-1 Web APIs, Fetch/XHR, Storage, Location/History & W3C WebMCP
 * ========================================================================== */

#define WEBR_ARRAY_LEN(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* --------------------------------------------------------------------------
 * Common String, Encoding, JSON & QuickJS Helpers
 * -------------------------------------------------------------------------- */
static char *webr_xstrndup(const char *s, size_t len) {
    char *p;
    if (!s) return NULL;
    p = (char *)malloc(len + 1u);
    if (!p) return NULL;
    if (len > 0u) memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

static char *webr_xstrdup(const char *s) {
    return s ? webr_xstrndup(s, strlen(s)) : NULL;
}

static void webr_ascii_lower(char *s) {
    if (!s) return;
    for (; *s; s++) {
        if (*s >= 'A' && *s <= 'Z') *s = (char)(*s + ('a' - 'A'));
    }
}

static void webr_ascii_upper(char *s) {
    if (!s) return;
    for (; *s; s++) {
        if (*s >= 'a' && *s <= 'z') *s = (char)(*s - ('a' - 'A'));
    }
}

static bool webr_json_append_str(webr_sbuf_t *sb, const char *s, size_t len) {
    size_t i;
    if (!webr_sbuf_append_char(sb, '"')) return false;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
            case '"':  if (!webr_sbuf_append(sb, "\\\"", 2)) return false; break;
            case '\\': if (!webr_sbuf_append(sb, "\\\\", 2)) return false; break;
            case '\b': if (!webr_sbuf_append(sb, "\\b", 2)) return false; break;
            case '\f': if (!webr_sbuf_append(sb, "\\f", 2)) return false; break;
            case '\n': if (!webr_sbuf_append(sb, "\\n", 2)) return false; break;
            case '\r': if (!webr_sbuf_append(sb, "\\r", 2)) return false; break;
            case '\t': if (!webr_sbuf_append(sb, "\\t", 2)) return false; break;
            default:
                if (c < 0x20u) {
                    if (!webr_sbuf_appendf(sb, "\\u%04x", (unsigned int)c)) return false;
                } else {
                    if (!webr_sbuf_append_char(sb, (char)c)) return false;
                }
                break;
        }
    }
    return webr_sbuf_append_char(sb, '"');
}

static bool webr_json_append_cstr(webr_sbuf_t *sb, const char *s) {
    if (!s) return webr_sbuf_append(sb, "null", 4);
    return webr_json_append_str(sb, s, strlen(s));
}

static int webr_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static bool webr_form_encode(webr_sbuf_t *sb, const char *s, size_t len) {
    static const char hex[] = "0123456789ABCDEF";
    size_t i;
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == ' ') {
            if (!webr_sbuf_append_char(sb, '+')) return false;
        } else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c == '*' || c == '-' ||
                   c == '.' || c == '_') {
            if (!webr_sbuf_append_char(sb, (char)c)) return false;
        } else {
            char enc[3];
            enc[0] = '%';
            enc[1] = hex[c >> 4];
            enc[2] = hex[c & 0x0Fu];
            if (!webr_sbuf_append(sb, enc, 3)) return false;
        }
    }
    return true;
}

static bool webr_form_decode(webr_sbuf_t *sb, const char *s, size_t len) {
    size_t i;
    for (i = 0; i < len; i++) {
        if (s[i] == '+') {
            if (!webr_sbuf_append_char(sb, ' ')) return false;
        } else if (s[i] == '%' && i + 2u < len) {
            int hi = webr_hex_val(s[i + 1u]);
            int lo = webr_hex_val(s[i + 2u]);
            if (hi >= 0 && lo >= 0) {
                if (!webr_sbuf_append_char(sb, (char)((hi << 4) | lo))) return false;
                i += 2u;
                continue;
            }
            if (!webr_sbuf_append_char(sb, '%')) return false;
        } else {
            if (!webr_sbuf_append_char(sb, s[i])) return false;
        }
    }
    return true;
}

static const char *webr_http_reason_phrase(int32_t code) {
    switch (code) {
        case 100: return "Continue";
        case 101: return "Switching Protocols";
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 415: return "Unsupported Media Type";
        case 422: return "Unprocessable Entity";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default:  return "";
    }
}

static JSValue webr_make_error_obj(JSContext *ctx, const char *err_name, const char *msg) {
    JSValue err = JS_NewError(ctx);
    if (JS_IsException(err)) return err;
    if (err_name) {
        JS_DefinePropertyValueStr(ctx, err, "name", JS_NewString(ctx, err_name), JS_PROP_C_W_E);
    }
    if (msg) {
        JS_DefinePropertyValueStr(ctx, err, "message", JS_NewString(ctx, msg), JS_PROP_C_W_E);
    }
    return err;
}

static JSValue webr_throw_dom_exc(JSContext *ctx, const char *err_name, const char *msg) {
    return JS_Throw(ctx, webr_make_error_obj(ctx, err_name, msg));
}

static JSValue webr_make_resolved_promise(JSContext *ctx, JSValue val) {
    JSValue resolving[2];
    JSValue prom = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(prom)) {
        JS_FreeValue(ctx, val);
        return prom;
    }
    JSValue r = JS_Call(ctx, resolving[0], JS_UNDEFINED, 1, &val);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, val);
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    return prom;
}

static JSValue webr_make_rejected_promise(JSContext *ctx, JSValue reason) {
    JSValue resolving[2];
    JSValue prom = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(prom)) {
        JS_FreeValue(ctx, reason);
        return prom;
    }
    JSValue r = JS_Call(ctx, resolving[1], JS_UNDEFINED, 1, &reason);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, reason);
    JS_FreeValue(ctx, resolving[0]);
    JS_FreeValue(ctx, resolving[1]);
    return prom;
}

static JSAtom webr_symbol_iterator_atom(JSContext *ctx) {
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue sym_ctor = JS_GetPropertyStr(ctx, global, "Symbol");
    JSValue sym_iter = JS_GetPropertyStr(ctx, sym_ctor, "iterator");
    JSAtom atom = JS_ValueToAtom(ctx, sym_iter);
    JS_FreeValue(ctx, sym_iter);
    JS_FreeValue(ctx, sym_ctor);
    JS_FreeValue(ctx, global);
    return atom;
}

/* Native array-backed JS iterator: { next(), [Symbol.iterator]() { return this; } } */
static JSValue webr_arr_iter_next(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv, int magic, JSValue *func_data) {
    uint32_t idx = 0, len = 0;
    JSValue arr, len_v, res;
    (void)this_val; (void)argc; (void)argv; (void)magic;

    arr = func_data[0];
    JS_ToUint32(ctx, &idx, func_data[1]);
    len_v = JS_GetPropertyStr(ctx, arr, "length");
    JS_ToUint32(ctx, &len, len_v);
    JS_FreeValue(ctx, len_v);

    res = JS_NewObject(ctx);
    if (idx >= len) {
        JS_DefinePropertyValueStr(ctx, res, "value", JS_UNDEFINED, JS_PROP_C_W_E);
        JS_DefinePropertyValueStr(ctx, res, "done", JS_TRUE, JS_PROP_C_W_E);
        return res;
    }
    JS_DefinePropertyValueStr(ctx, res, "value", JS_GetPropertyUint32(ctx, arr, idx), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, res, "done", JS_FALSE, JS_PROP_C_W_E);
    JS_FreeValue(ctx, func_data[1]);
    func_data[1] = JS_NewUint32(ctx, idx + 1u);
    return res;
}

static JSValue webr_arr_iter_self(JSContext *ctx, JSValueConst this_val,
                                  int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    return JS_DupValue(ctx, this_val);
}

static JSValue webr_make_array_iterator(JSContext *ctx, JSValue arr) {
    JSValue iter = JS_NewObject(ctx);
    JSValue fdata[2];
    JSValue next_fn;
    JSAtom sym_iter;

    fdata[0] = arr;
    fdata[1] = JS_NewUint32(ctx, 0);
    next_fn = JS_NewCFunctionData(ctx, webr_arr_iter_next, 0, 0, 2, fdata);
    JS_FreeValue(ctx, arr);
    JS_DefinePropertyValueStr(ctx, iter, "next", next_fn, JS_PROP_C_W_E);
    sym_iter = webr_symbol_iterator_atom(ctx);
    if (sym_iter != JS_ATOM_NULL) {
        JS_DefinePropertyValue(ctx, iter, sym_iter,
                               JS_NewCFunction(ctx, webr_arr_iter_self, "[Symbol.iterator]", 0),
                               JS_PROP_C_W_E);
        JS_FreeAtom(ctx, sym_iter);
    }
    return iter;
}

static void webr_attach_sym_iter(JSContext *ctx, JSValue proto, JSCFunction *fn) {
    JSAtom sym_iter = webr_symbol_iterator_atom(ctx);
    if (sym_iter != JS_ATOM_NULL) {
        JS_DefinePropertyValue(ctx, proto, sym_iter,
                               JS_NewCFunction(ctx, fn, "entries", 0),
                               JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, sym_iter);
    }
}

static void webr_register_class(webr_js_ctx_t *jctx, int cls_idx, const char *cls_name,
                                JSClassFinalizer *finalizer, JSClassGCMark *gc_mark,
                                const JSCFunctionListEntry *proto_funcs, int proto_len,
                                JSValueConst parent_proto,
                                JSCFunction *ctor_fn, const char *ctor_name, int ctor_len,
                                const JSCFunctionListEntry *static_funcs, int static_len) {
    JSContext *ctx = jctx->ctx;
    JSClassDef def;
    JSValue proto;

    if (!jctx->classes[cls_idx]) {
        JS_NewClassID(jctx->rt, &jctx->classes[cls_idx]);
    }
    if (!JS_IsRegisteredClass(jctx->rt, jctx->classes[cls_idx])) {
        memset(&def, 0, sizeof(def));
        def.class_name = cls_name;
        def.finalizer = finalizer;
        def.gc_mark = gc_mark;
        JS_NewClass(jctx->rt, jctx->classes[cls_idx], &def);
    }
    if (!JS_IsUndefined(parent_proto) && !JS_IsNull(parent_proto)) {
        proto = JS_NewObjectProto(ctx, parent_proto);
    } else {
        proto = JS_NewObject(ctx);
    }
    if (proto_funcs && proto_len > 0) {
        JS_SetPropertyFunctionList(ctx, proto, proto_funcs, proto_len);
    }
    if (!JS_IsUndefined(jctx->protos[cls_idx])) {
        JS_FreeValue(ctx, jctx->protos[cls_idx]);
    }
    jctx->protos[cls_idx] = JS_DupValue(ctx, proto);
    JS_SetClassProto(ctx, jctx->classes[cls_idx], proto);

    if (ctor_fn && ctor_name) {
        JSValue global = JS_GetGlobalObject(ctx);
        JSValue ctor = JS_NewCFunction2(ctx, ctor_fn, ctor_name, ctor_len,
                                        JS_CFUNC_constructor, 0);
        JS_SetConstructor(ctx, ctor, jctx->protos[cls_idx]);
        if (static_funcs && static_len > 0) {
            JS_SetPropertyFunctionList(ctx, ctor, static_funcs, static_len);
        }
        JS_DefinePropertyValueStr(ctx, global, ctor_name, ctor,
                                  JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        JS_FreeValue(ctx, global);
    }
}

/* Extract raw bytes from ArrayBuffer or TypedArray/DataView */
static bool webr_get_buffer_source(JSContext *ctx, JSValueConst val,
                                   const uint8_t **out_ptr, size_t *out_len) {
    size_t sz = 0, byte_off = 0, byte_len = 0, bpe = 0;
    uint8_t *p = JS_GetArrayBuffer(ctx, &sz, val);
    if (p) {
        *out_ptr = p;
        *out_len = sz;
        return true;
    }
    JSValue ab = JS_GetTypedArrayBuffer(ctx, val, &byte_off, &byte_len, &bpe);
    if (!JS_IsException(ab)) {
        p = JS_GetArrayBuffer(ctx, &sz, ab);
        JS_FreeValue(ctx, ab);
        if (p && byte_off + byte_len <= sz) {
            *out_ptr = p + byte_off;
            *out_len = byte_len;
            return true;
        }
    } else {
        JSValue ex = JS_GetException(ctx);
        JS_FreeValue(ctx, ex);
    }
    return false;
}

/* Local listener helpers for EventTarget subclasses (AbortSignal, XMLHttpRequest) */
static void webr_local_free_listeners_rt(JSRuntime *rt, webr_event_listener_t **head) {
    webr_event_listener_t *cur = *head;
    while (cur) {
        webr_event_listener_t *nxt = cur->next;
        free(cur->type);
        JS_FreeValueRT(rt, cur->callback);
        free(cur);
        cur = nxt;
    }
    *head = NULL;
}

static void webr_local_add_listener(JSContext *ctx, webr_event_listener_t **head,
                                    const char *type, JSValueConst cb, JSValueConst opts) {
    bool capture = false, once = false, passive = false;
    webr_event_listener_t *cur, *node, **tail;

    if (!type || (!JS_IsFunction(ctx, cb) && !JS_IsObject(cb))) return;
    if (JS_IsBool(opts)) {
        capture = JS_ToBool(ctx, opts) > 0;
    } else if (JS_IsObject(opts)) {
        JSValue v = JS_GetPropertyStr(ctx, opts, "capture");
        capture = JS_ToBool(ctx, v) > 0;
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, opts, "once");
        once = JS_ToBool(ctx, v) > 0;
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, opts, "passive");
        passive = JS_ToBool(ctx, v) > 0;
        JS_FreeValue(ctx, v);
    }
    tail = head;
    for (cur = *head; cur; cur = cur->next) {
        if (strcmp(cur->type, type) == 0 &&
            cur->capture == capture &&
            JS_VALUE_GET_PTR(cur->callback) == JS_VALUE_GET_PTR(cb)) {
            return;
        }
        tail = &cur->next;
    }
    node = (webr_event_listener_t *)calloc(1, sizeof(*node));
    if (!node) return;
    node->type = webr_xstrdup(type);
    node->callback = JS_DupValue(ctx, cb);
    node->capture = capture;
    node->once = once;
    node->passive = passive;
    *tail = node;
}

static void webr_local_remove_listener(JSContext *ctx, webr_event_listener_t **head,
                                       const char *type, JSValueConst cb, JSValueConst opts) {
    bool capture = false;
    webr_event_listener_t **pp = head;
    if (!type) return;
    if (JS_IsBool(opts)) {
        capture = JS_ToBool(ctx, opts) > 0;
    } else if (JS_IsObject(opts)) {
        JSValue v = JS_GetPropertyStr(ctx, opts, "capture");
        capture = JS_ToBool(ctx, v) > 0;
        JS_FreeValue(ctx, v);
    }
    while (*pp) {
        webr_event_listener_t *cur = *pp;
        if (strcmp(cur->type, type) == 0 &&
            cur->capture == capture &&
            JS_VALUE_GET_PTR(cur->callback) == JS_VALUE_GET_PTR(cb)) {
            *pp = cur->next;
            free(cur->type);
            JS_FreeValue(ctx, cur->callback);
            free(cur);
            return;
        }
        pp = &cur->next;
    }
}

static bool webr_local_dispatch_event(webr_js_ctx_t *jctx, JSValueConst target_obj,
                                      webr_event_listener_t **head,
                                      JSValueConst on_handler, JSValueConst ev_obj) {
    JSContext *ctx = jctx->ctx;
    JSValue type_v = JS_GetProperty(ctx, ev_obj, jctx->atoms.type);
    const char *etype = JS_ToCString(ctx, type_v);
    JSValue *cbs = NULL;
    size_t cb_count = 0, cb_cap = 0, i;
    webr_event_listener_t **pp;

    JS_FreeValue(ctx, type_v);
    if (!etype) return true;

    JS_DefinePropertyValue(ctx, ev_obj, jctx->atoms.target, JS_DupValue(ctx, target_obj), JS_PROP_C_W_E);
    JS_DefinePropertyValue(ctx, ev_obj, jctx->atoms.currentTarget, JS_DupValue(ctx, target_obj), JS_PROP_C_W_E);

    if (JS_IsFunction(ctx, on_handler)) {
        JSValue r = JS_Call(ctx, on_handler, target_obj, 1, &ev_obj);
        if (JS_IsException(r)) webr_js_record_exception(jctx, etype);
        JS_FreeValue(ctx, r);
    }

    pp = head;
    while (*pp) {
        webr_event_listener_t *cur = *pp;
        if (strcmp(cur->type, etype) == 0) {
            if (cb_count == cb_cap) {
                size_t nc = cb_cap ? cb_cap * 2u : 4u;
                JSValue *nb = (JSValue *)realloc(cbs, nc * sizeof(*cbs));
                if (!nb) break;
                cbs = nb;
                cb_cap = nc;
            }
            cbs[cb_count++] = JS_DupValue(ctx, cur->callback);
            if (cur->once) {
                *pp = cur->next;
                free(cur->type);
                JS_FreeValue(ctx, cur->callback);
                free(cur);
                continue;
            }
        }
        pp = &(*pp)->next;
    }

    for (i = 0; i < cb_count; i++) {
        JSValue r;
        if (JS_IsFunction(ctx, cbs[i])) {
            r = JS_Call(ctx, cbs[i], target_obj, 1, &ev_obj);
        } else {
            JSValue he = JS_GetPropertyStr(ctx, cbs[i], "handleEvent");
            if (JS_IsFunction(ctx, he)) {
                r = JS_Call(ctx, he, cbs[i], 1, &ev_obj);
            } else {
                r = JS_UNDEFINED;
            }
            JS_FreeValue(ctx, he);
        }
        if (JS_IsException(r)) webr_js_record_exception(jctx, etype);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, cbs[i]);
    }
    free(cbs);
    JS_FreeCString(ctx, etype);

    JSValue dp = JS_GetProperty(ctx, ev_obj, jctx->atoms.defaultPrevented);
    bool not_prevented = !(JS_ToBool(ctx, dp) > 0);
    JS_FreeValue(ctx, dp);
    return not_prevented;
}

/* ==========================================================================
 * 1. URL & URLSearchParams (backed by webr_url_parse)
 * ========================================================================== */
typedef struct webr_kv {
    char *key;
    char *val;
} webr_kv_t;

typedef struct webr_js_url webr_js_url_t;

typedef struct webr_js_usp {
    webr_kv_t     *items;
    size_t         count;
    size_t         cap;
    webr_js_url_t *owner_url; /* weak back-pointer cleared when URL finalizes */
} webr_js_usp_t;

struct webr_js_url {
    webr_parsed_url_t parsed;
    char             *username;
    char             *password;
    JSValue           search_params; /* owned URLSearchParams or JS_UNDEFINED */
};

static void url_rebuild_href(webr_js_url_t *u) {
    webr_sbuf_t sb;
    webr_sbuf_init(&sb, NULL);
    webr_sbuf_append_str(&sb, u->parsed.scheme);
    webr_sbuf_append_str(&sb, "://");
    if (u->username && u->username[0]) {
        webr_sbuf_append_str(&sb, u->username);
        if (u->password && u->password[0]) {
            webr_sbuf_append_char(&sb, ':');
            webr_sbuf_append_str(&sb, u->password);
        }
        webr_sbuf_append_char(&sb, '@');
    }
    if (strchr(u->parsed.host, ':')) {
        webr_sbuf_append_char(&sb, '[');
        webr_sbuf_append_str(&sb, u->parsed.host);
        webr_sbuf_append_char(&sb, ']');
    } else {
        webr_sbuf_append_str(&sb, u->parsed.host);
    }
    if (u->parsed.has_explicit_port) {
        webr_sbuf_appendf(&sb, ":%u", (unsigned int)u->parsed.port);
    }
    webr_sbuf_append_str(&sb, (u->parsed.path && u->parsed.path[0]) ? u->parsed.path : "/");
    if (u->parsed.query && u->parsed.query[0]) {
        webr_sbuf_append_char(&sb, '?');
        webr_sbuf_append_str(&sb, u->parsed.query);
    }
    if (u->parsed.fragment && u->parsed.fragment[0]) {
        webr_sbuf_append_char(&sb, '#');
        webr_sbuf_append_str(&sb, u->parsed.fragment);
    }
    free(u->parsed.href);
    u->parsed.href = webr_xstrndup(sb.data ? sb.data : "", sb.len);
    webr_sbuf_free(&sb);
}

static void usp_clear(webr_js_usp_t *usp) {
    size_t i;
    for (i = 0; i < usp->count; i++) {
        free(usp->items[i].key);
        free(usp->items[i].val);
    }
    usp->count = 0;
}

static bool usp_append_raw(webr_js_usp_t *usp, const char *k, const char *v) {
    if (usp->count == usp->cap) {
        size_t nc = usp->cap ? usp->cap * 2u : 8u;
        webr_kv_t *nb = (webr_kv_t *)realloc(usp->items, nc * sizeof(*nb));
        if (!nb) return false;
        usp->items = nb;
        usp->cap = nc;
    }
    usp->items[usp->count].key = webr_xstrdup(k ? k : "");
    usp->items[usp->count].val = webr_xstrdup(v ? v : "");
    usp->count++;
    return true;
}

static void usp_serialize(const webr_js_usp_t *usp, webr_sbuf_t *sb) {
    size_t i;
    for (i = 0; i < usp->count; i++) {
        if (i > 0u) webr_sbuf_append_char(sb, '&');
        webr_form_encode(sb, usp->items[i].key, strlen(usp->items[i].key));
        webr_sbuf_append_char(sb, '=');
        webr_form_encode(sb, usp->items[i].val, strlen(usp->items[i].val));
    }
}

static void usp_sync_owner_url(webr_js_usp_t *usp) {
    if (!usp->owner_url) return;
    webr_sbuf_t sb;
    webr_sbuf_init(&sb, NULL);
    usp_serialize(usp, &sb);
    free(usp->owner_url->parsed.query);
    usp->owner_url->parsed.query = (sb.len > 0u) ? webr_xstrndup(sb.data, sb.len) : NULL;
    webr_sbuf_free(&sb);
    url_rebuild_href(usp->owner_url);
}

static void usp_parse_query(webr_js_usp_t *usp, const char *q, size_t len) {
    size_t pos = 0;
    if (!q || len == 0u) return;
    if (q[0] == '?') { q++; len--; }
    while (pos < len) {
        size_t amp = pos;
        const char *eq;
        webr_sbuf_t ks, vs;
        while (amp < len && q[amp] != '&') amp++;
        if (amp > pos) {
            webr_sbuf_init(&ks, NULL);
            webr_sbuf_init(&vs, NULL);
            eq = (const char *)memchr(q + pos, '=', amp - pos);
            if (eq) {
                size_t klen = (size_t)(eq - (q + pos));
                webr_form_decode(&ks, q + pos, klen);
                webr_form_decode(&vs, eq + 1, (amp - pos) - klen - 1u);
            } else {
                webr_form_decode(&ks, q + pos, amp - pos);
            }
            usp_append_raw(usp, ks.data ? ks.data : "", vs.data ? vs.data : "");
            webr_sbuf_free(&ks);
            webr_sbuf_free(&vs);
        }
        pos = amp + 1u;
    }
}

static void usp_finalizer(JSRuntime *rt, JSValue val) {
    webr_js_usp_t *usp = (webr_js_usp_t *)JS_GetOpaque(val, JS_GetClassID(val));
    (void)rt;
    if (!usp) return;
    usp_clear(usp);
    free(usp->items);
    free(usp);
}

static webr_js_usp_t *usp_get(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    return (webr_js_usp_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_URL_SEARCH_PARAMS]);
}

static JSValue usp_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    JSValue obj;
    webr_js_usp_t *usp;

    if (JS_IsException(proto) || !JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = JS_DupValue(ctx, jctx->protos[WEBR_CLS_URL_SEARCH_PARAMS]);
    }
    obj = JS_NewObjectProtoClass(ctx, proto, jctx->classes[WEBR_CLS_URL_SEARCH_PARAMS]);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;

    usp = (webr_js_usp_t *)calloc(1, sizeof(*usp));
    if (!usp) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    JS_SetOpaque(obj, usp);

    if (argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        webr_js_usp_t *other = (webr_js_usp_t *)JS_GetOpaque(argv[0],
                               jctx->classes[WEBR_CLS_URL_SEARCH_PARAMS]);
        if (other) {
            size_t i;
            for (i = 0; i < other->count; i++) {
                usp_append_raw(usp, other->items[i].key, other->items[i].val);
            }
        } else if (JS_IsArray(argv[0])) {
            JSValue lv = JS_GetPropertyStr(ctx, argv[0], "length");
            uint32_t len = 0, i;
            JS_ToUint32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            for (i = 0; i < len; i++) {
                JSValue pair = JS_GetPropertyUint32(ctx, argv[0], i);
                JSValue kv = JS_GetPropertyUint32(ctx, pair, 0);
                JSValue vv = JS_GetPropertyUint32(ctx, pair, 1);
                const char *ks = JS_ToCString(ctx, kv);
                const char *vs = JS_ToCString(ctx, vv);
                if (ks && vs) usp_append_raw(usp, ks, vs);
                JS_FreeCString(ctx, ks);
                JS_FreeCString(ctx, vs);
                JS_FreeValue(ctx, kv);
                JS_FreeValue(ctx, vv);
                JS_FreeValue(ctx, pair);
            }
        } else if (JS_IsObject(argv[0])) {
            JSPropertyEnum *tab = NULL;
            uint32_t count = 0, i;
            if (JS_GetOwnPropertyNames(ctx, &tab, &count, argv[0],
                                       JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                for (i = 0; i < count; i++) {
                    const char *ks = JS_AtomToCString(ctx, tab[i].atom);
                    JSValue vv = JS_GetProperty(ctx, argv[0], tab[i].atom);
                    const char *vs = JS_ToCString(ctx, vv);
                    if (ks && vs) usp_append_raw(usp, ks, vs);
                    JS_FreeCString(ctx, ks);
                    JS_FreeCString(ctx, vs);
                    JS_FreeValue(ctx, vv);
                }
                JS_FreePropertyEnum(ctx, tab, count);
            }
        } else {
            size_t slen = 0;
            const char *s = JS_ToCStringLen(ctx, &slen, argv[0]);
            if (s) {
                usp_parse_query(usp, s, slen);
                JS_FreeCString(ctx, s);
            }
        }
    }
    return obj;
}

static JSValue usp_append(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_usp_t *usp = usp_get(ctx, this_val);
    const char *k, *v;
    if (!usp) return JS_EXCEPTION;
    if (argc < 2) return JS_ThrowTypeError(ctx, "URLSearchParams.append requires 2 arguments");
    k = JS_ToCString(ctx, argv[0]);
    v = JS_ToCString(ctx, argv[1]);
    if (k && v) { usp_append_raw(usp, k, v); usp_sync_owner_url(usp); }
    JS_FreeCString(ctx, k);
    JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}

static JSValue usp_delete(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_usp_t *usp = usp_get(ctx, this_val);
    const char *k, *v = NULL;
    size_t i, w = 0;
    if (!usp) return JS_EXCEPTION;
    if (argc < 1) return JS_UNDEFINED;
    k = JS_ToCString(ctx, argv[0]);
    if (!k) return JS_EXCEPTION;
    if (argc >= 2 && !JS_IsUndefined(argv[1])) v = JS_ToCString(ctx, argv[1]);
    for (i = 0; i < usp->count; i++) {
        if (strcmp(usp->items[i].key, k) == 0 && (!v || strcmp(usp->items[i].val, v) == 0)) {
            free(usp->items[i].key);
            free(usp->items[i].val);
        } else {
            usp->items[w++] = usp->items[i];
        }
    }
    usp->count = w;
    JS_FreeCString(ctx, k);
    if (v) JS_FreeCString(ctx, v);
    usp_sync_owner_url(usp);
    return JS_UNDEFINED;
}

static JSValue usp_get_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_usp_t *usp = usp_get(ctx, this_val);
    const char *k;
    size_t i;
    if (!usp) return JS_EXCEPTION;
    if (argc < 1) return JS_NULL;
    k = JS_ToCString(ctx, argv[0]);
    if (!k) return JS_EXCEPTION;
    for (i = 0; i < usp->count; i++) {
        if (strcmp(usp->items[i].key, k) == 0) {
            JSValue out = JS_NewString(ctx, usp->items[i].val);
            JS_FreeCString(ctx, k);
            return out;
        }
    }
    JS_FreeCString(ctx, k);
    return JS_NULL;
}

static JSValue usp_get_all(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_usp_t *usp = usp_get(ctx, this_val);
    const char *k;
    JSValue arr;
    size_t i;
    uint32_t n = 0;
    if (!usp) return JS_EXCEPTION;
    arr = JS_NewArray(ctx);
    if (argc < 1) return arr;
    k = JS_ToCString(ctx, argv[0]);
    if (!k) { JS_FreeValue(ctx, arr); return JS_EXCEPTION; }
    for (i = 0; i < usp->count; i++) {
        if (strcmp(usp->items[i].key, k) == 0) {
            JS_SetPropertyUint32(ctx, arr, n++, JS_NewString(ctx, usp->items[i].val));
        }
    }
    JS_FreeCString(ctx, k);
    return arr;
}

static JSValue usp_has(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_usp_t *usp = usp_get(ctx, this_val);
    const char *k, *v = NULL;
    size_t i;
    bool found = false;
    if (!usp) return JS_EXCEPTION;
    if (argc < 1) return JS_FALSE;
    k = JS_ToCString(ctx, argv[0]);
    if (!k) return JS_EXCEPTION;
    if (argc >= 2 && !JS_IsUndefined(argv[1])) v = JS_ToCString(ctx, argv[1]);
    for (i = 0; i < usp->count; i++) {
        if (strcmp(usp->items[i].key, k) == 0 && (!v || strcmp(usp->items[i].val, v) == 0)) {
            found = true;
            break;
        }
    }
    JS_FreeCString(ctx, k);
    if (v) JS_FreeCString(ctx, v);
    return JS_NewBool(ctx, found);
}

static JSValue usp_set(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_usp_t *usp = usp_get(ctx, this_val);
    const char *k, *v;
    size_t i, w = 0;
    bool replaced = false;
    if (!usp) return JS_EXCEPTION;
    if (argc < 2) return JS_ThrowTypeError(ctx, "URLSearchParams.set requires 2 arguments");
    k = JS_ToCString(ctx, argv[0]);
    v = JS_ToCString(ctx, argv[1]);
    if (!k || !v) { JS_FreeCString(ctx, k); JS_FreeCString(ctx, v); return JS_EXCEPTION; }
    for (i = 0; i < usp->count; i++) {
        if (strcmp(usp->items[i].key, k) == 0) {
            if (!replaced) {
                free(usp->items[i].val);
                usp->items[i].val = webr_xstrdup(v);
                usp->items[w++] = usp->items[i];
                replaced = true;
            } else {
                free(usp->items[i].key);
                free(usp->items[i].val);
            }
        } else {
            usp->items[w++] = usp->items[i];
        }
    }
    usp->count = w;
    if (!replaced) usp_append_raw(usp, k, v);
    JS_FreeCString(ctx, k);
    JS_FreeCString(ctx, v);
    usp_sync_owner_url(usp);
    return JS_UNDEFINED;
}

static JSValue usp_sort(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_usp_t *usp = usp_get(ctx, this_val);
    size_t i;
    (void)argc; (void)argv;
    if (!usp) return JS_EXCEPTION;
    /* Stable insertion sort by key */
    for (i = 1; i < usp->count; i++) {
        webr_kv_t cur = usp->items[i];
        size_t j = i;
        while (j > 0u && strcmp(usp->items[j - 1u].key, cur.key) > 0) {
            usp->items[j] = usp->items[j - 1u];
            j--;
        }
        usp->items[j] = cur;
    }
    usp_sync_owner_url(usp);
    return JS_UNDEFINED;
}

static JSValue usp_to_string(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_usp_t *usp = usp_get(ctx, this_val);
    webr_sbuf_t sb;
    JSValue out;
    (void)argc; (void)argv;
    if (!usp) return JS_EXCEPTION;
    webr_sbuf_init(&sb, NULL);
    usp_serialize(usp, &sb);
    out = JS_NewStringLen(ctx, sb.data ? sb.data : "", sb.len);
    webr_sbuf_free(&sb);
    return out;
}

static JSValue usp_size_get(JSContext *ctx, JSValueConst this_val) {
    webr_js_usp_t *usp = usp_get(ctx, this_val);
    if (!usp) return JS_EXCEPTION;
    return JS_NewUint32(ctx, (uint32_t)usp->count);
}

static JSValue usp_iter_common(JSContext *ctx, JSValueConst this_val, int kind) {
    webr_js_usp_t *usp = usp_get(ctx, this_val);
    JSValue arr;
    size_t i;
    if (!usp) return JS_EXCEPTION;
    arr = JS_NewArray(ctx);
    for (i = 0; i < usp->count; i++) {
        if (kind == 0) {
            JSValue pair = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, pair, 0, JS_NewString(ctx, usp->items[i].key));
            JS_SetPropertyUint32(ctx, pair, 1, JS_NewString(ctx, usp->items[i].val));
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i, pair);
        } else if (kind == 1) {
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i, JS_NewString(ctx, usp->items[i].key));
        } else {
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i, JS_NewString(ctx, usp->items[i].val));
        }
    }
    return webr_make_array_iterator(ctx, arr);
}

static JSValue usp_entries(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    return usp_iter_common(ctx, this_val, 0);
}
static JSValue usp_keys(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    return usp_iter_common(ctx, this_val, 1);
}
static JSValue usp_values(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    return usp_iter_common(ctx, this_val, 2);
}

static JSValue usp_for_each(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_usp_t *usp = usp_get(ctx, this_val);
    JSValueConst this_arg = (argc >= 2) ? argv[1] : JS_UNDEFINED;
    size_t i;
    if (!usp) return JS_EXCEPTION;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "forEach callback is not a function");
    }
    for (i = 0; i < usp->count; i++) {
        JSValue args[3];
        JSValue r;
        args[0] = JS_NewString(ctx, usp->items[i].val);
        args[1] = JS_NewString(ctx, usp->items[i].key);
        args[2] = JS_DupValue(ctx, this_val);
        r = JS_Call(ctx, argv[0], this_arg, 3, args);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
        JS_FreeValue(ctx, args[2]);
        if (JS_IsException(r)) return r;
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry k_usp_proto[] = {
    JS_CFUNC_DEF("append", 2, usp_append),
    JS_CFUNC_DEF("delete", 1, usp_delete),
    JS_CFUNC_DEF("get", 1, usp_get_fn),
    JS_CFUNC_DEF("getAll", 1, usp_get_all),
    JS_CFUNC_DEF("has", 1, usp_has),
    JS_CFUNC_DEF("set", 2, usp_set),
    JS_CFUNC_DEF("sort", 0, usp_sort),
    JS_CFUNC_DEF("toString", 0, usp_to_string),
    JS_CFUNC_DEF("entries", 0, usp_entries),
    JS_CFUNC_DEF("keys", 0, usp_keys),
    JS_CFUNC_DEF("values", 0, usp_values),
    JS_CFUNC_DEF("forEach", 1, usp_for_each),
    JS_CGETSET_DEF("size", usp_size_get, NULL),
};

/* URL implementation */
static void url_finalizer(JSRuntime *rt, JSValue val) {
    webr_js_url_t *u = (webr_js_url_t *)JS_GetOpaque(val, JS_GetClassID(val));
    if (!u) return;
    if (!JS_IsUndefined(u->search_params)) {
        webr_js_usp_t *usp = (webr_js_usp_t *)JS_GetOpaque(u->search_params,
                                                            JS_GetClassID(u->search_params));
        if (usp) usp->owner_url = NULL;
        JS_FreeValueRT(rt, u->search_params);
    }
    webr_url_free(&u->parsed);
    free(u->username);
    free(u->password);
    free(u);
}

static void url_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_url_t *u = (webr_js_url_t *)JS_GetOpaque(val, JS_GetClassID(val));
    if (u && !JS_IsUndefined(u->search_params)) {
        JS_MarkValue(rt, u->search_params, mark_func);
    }
}

static void url_sync_usp_from_query(JSContext *ctx, webr_js_url_t *u) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (JS_IsUndefined(u->search_params)) return;
    webr_js_usp_t *usp = (webr_js_usp_t *)JS_GetOpaque(u->search_params,
                          jctx->classes[WEBR_CLS_URL_SEARCH_PARAMS]);
    if (!usp) return;
    usp_clear(usp);
    if (u->parsed.query) usp_parse_query(usp, u->parsed.query, strlen(u->parsed.query));
}

static JSValue url_new_instance(JSContext *ctx, JSValueConst proto,
                                const char *url_s, const char *base_s) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_url_t *u = (webr_js_url_t *)calloc(1, sizeof(*u));
    JSValue obj;
    if (!u) return JS_ThrowOutOfMemory(ctx);
    u->search_params = JS_UNDEFINED;
    if (!webr_url_parse(url_s, base_s, &u->parsed)) {
        free(u);
        return JS_ThrowTypeError(ctx, "Invalid URL");
    }
    obj = JS_NewObjectProtoClass(ctx, proto, jctx->classes[WEBR_CLS_URL]);
    if (JS_IsException(obj)) {
        webr_url_free(&u->parsed);
        free(u);
        return obj;
    }
    JS_SetOpaque(obj, u);
    return obj;
}

static JSValue url_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    const char *url_s, *base_s = NULL;
    JSValue proto, obj;
    if (argc < 1) return JS_ThrowTypeError(ctx, "URL constructor requires at least 1 argument");
    url_s = JS_ToCString(ctx, argv[0]);
    if (!url_s) return JS_EXCEPTION;
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
        base_s = JS_ToCString(ctx, argv[1]);
        if (!base_s) { JS_FreeCString(ctx, url_s); return JS_EXCEPTION; }
    }
    proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    if (JS_IsException(proto) || !JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = JS_DupValue(ctx, jctx->protos[WEBR_CLS_URL]);
    }
    obj = url_new_instance(ctx, proto, url_s, base_s);
    JS_FreeValue(ctx, proto);
    JS_FreeCString(ctx, url_s);
    if (base_s) JS_FreeCString(ctx, base_s);
    return obj;
}

static JSValue url_static_can_parse(JSContext *ctx, JSValueConst this_val,
                                    int argc, JSValueConst *argv) {
    const char *url_s, *base_s = NULL;
    webr_parsed_url_t tmp;
    bool ok;
    (void)this_val;
    if (argc < 1) return JS_FALSE;
    url_s = JS_ToCString(ctx, argv[0]);
    if (!url_s) return JS_EXCEPTION;
    if (argc >= 2 && !JS_IsUndefined(argv[1])) base_s = JS_ToCString(ctx, argv[1]);
    memset(&tmp, 0, sizeof(tmp));
    ok = webr_url_parse(url_s, base_s, &tmp);
    webr_url_free(&tmp);
    JS_FreeCString(ctx, url_s);
    if (base_s) JS_FreeCString(ctx, base_s);
    return JS_NewBool(ctx, ok);
}

static JSValue url_static_parse(JSContext *ctx, JSValueConst this_val,
                                int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    const char *url_s, *base_s = NULL;
    JSValue obj;
    (void)this_val;
    if (argc < 1) return JS_NULL;
    url_s = JS_ToCString(ctx, argv[0]);
    if (!url_s) return JS_EXCEPTION;
    if (argc >= 2 && !JS_IsUndefined(argv[1])) base_s = JS_ToCString(ctx, argv[1]);
    obj = url_new_instance(ctx, jctx->protos[WEBR_CLS_URL], url_s, base_s);
    JS_FreeCString(ctx, url_s);
    if (base_s) JS_FreeCString(ctx, base_s);
    if (JS_IsException(obj)) {
        JSValue ex = JS_GetException(ctx);
        JS_FreeValue(ctx, ex);
        return JS_NULL;
    }
    return obj;
}

enum {
    URL_PROP_HREF = 0,
    URL_PROP_ORIGIN,
    URL_PROP_PROTOCOL,
    URL_PROP_HOST,
    URL_PROP_HOSTNAME,
    URL_PROP_PORT,
    URL_PROP_PATHNAME,
    URL_PROP_SEARCH,
    URL_PROP_HASH,
    URL_PROP_USERNAME,
    URL_PROP_PASSWORD
};

static JSValue url_prop_get(JSContext *ctx, JSValueConst this_val, int magic) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_url_t *u = (webr_js_url_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_URL]);
    webr_sbuf_t sb;
    JSValue out;
    if (!u) return JS_EXCEPTION;

    switch (magic) {
        case URL_PROP_HREF:
            return JS_NewString(ctx, u->parsed.href ? u->parsed.href : "");
        case URL_PROP_ORIGIN:
            webr_sbuf_init(&sb, NULL);
            if (!webr_url_extract_origin(u->parsed.href, &sb)) webr_sbuf_append_str(&sb, "null");
            out = JS_NewStringLen(ctx, sb.data ? sb.data : "null", sb.len);
            webr_sbuf_free(&sb);
            return out;
        case URL_PROP_PROTOCOL:
            webr_sbuf_init(&sb, NULL);
            webr_sbuf_appendf(&sb, "%s:", u->parsed.scheme);
            out = JS_NewStringLen(ctx, sb.data ? sb.data : "", sb.len);
            webr_sbuf_free(&sb);
            return out;
        case URL_PROP_HOST:
            webr_sbuf_init(&sb, NULL);
            webr_sbuf_append_str(&sb, u->parsed.host);
            if (u->parsed.has_explicit_port) {
                webr_sbuf_appendf(&sb, ":%u", (unsigned int)u->parsed.port);
            }
            out = JS_NewStringLen(ctx, sb.data ? sb.data : "", sb.len);
            webr_sbuf_free(&sb);
            return out;
        case URL_PROP_HOSTNAME:
            return JS_NewString(ctx, u->parsed.host);
        case URL_PROP_PORT:
            if (!u->parsed.has_explicit_port) return JS_NewString(ctx, "");
            webr_sbuf_init(&sb, NULL);
            webr_sbuf_appendf(&sb, "%u", (unsigned int)u->parsed.port);
            out = JS_NewStringLen(ctx, sb.data ? sb.data : "", sb.len);
            webr_sbuf_free(&sb);
            return out;
        case URL_PROP_PATHNAME:
            return JS_NewString(ctx, u->parsed.path ? u->parsed.path : "/");
        case URL_PROP_SEARCH:
            if (!u->parsed.query || !u->parsed.query[0]) return JS_NewString(ctx, "");
            webr_sbuf_init(&sb, NULL);
            webr_sbuf_appendf(&sb, "?%s", u->parsed.query);
            out = JS_NewStringLen(ctx, sb.data ? sb.data : "", sb.len);
            webr_sbuf_free(&sb);
            return out;
        case URL_PROP_HASH:
            if (!u->parsed.fragment || !u->parsed.fragment[0]) return JS_NewString(ctx, "");
            webr_sbuf_init(&sb, NULL);
            webr_sbuf_appendf(&sb, "#%s", u->parsed.fragment);
            out = JS_NewStringLen(ctx, sb.data ? sb.data : "", sb.len);
            webr_sbuf_free(&sb);
            return out;
        case URL_PROP_USERNAME:
            return JS_NewString(ctx, u->username ? u->username : "");
        case URL_PROP_PASSWORD:
            return JS_NewString(ctx, u->password ? u->password : "");
        default:
            return JS_UNDEFINED;
    }
}

static JSValue url_prop_set(JSContext *ctx, JSValueConst this_val, JSValueConst val, int magic) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_url_t *u = (webr_js_url_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_URL]);
    const char *s;
    if (!u) return JS_EXCEPTION;
    s = JS_ToCString(ctx, val);
    if (!s) return JS_EXCEPTION;

    switch (magic) {
        case URL_PROP_HREF: {
            webr_parsed_url_t np;
            memset(&np, 0, sizeof(np));
            if (!webr_url_parse(s, NULL, &np)) {
                JS_FreeCString(ctx, s);
                return JS_ThrowTypeError(ctx, "Invalid URL");
            }
            webr_url_free(&u->parsed);
            u->parsed = np;
            url_sync_usp_from_query(ctx, u);
            JS_FreeCString(ctx, s);
            return JS_UNDEFINED;
        }
        case URL_PROP_PROTOCOL: {
            size_t len = strlen(s);
            if (len > 0u && s[len - 1u] == ':') len--;
            if (len > 0u && len < sizeof(u->parsed.scheme)) {
                memcpy(u->parsed.scheme, s, len);
                u->parsed.scheme[len] = '\0';
                webr_ascii_lower(u->parsed.scheme);
            }
            break;
        }
        case URL_PROP_HOST: {
            const char *colon = strrchr(s, ':');
            if (colon && colon[1] != '\0') {
                size_t hlen = (size_t)(colon - s);
                long p = strtol(colon + 1, NULL, 10);
                if (hlen < sizeof(u->parsed.host) && p > 0 && p <= 65535) {
                    memcpy(u->parsed.host, s, hlen);
                    u->parsed.host[hlen] = '\0';
                    webr_ascii_lower(u->parsed.host);
                    u->parsed.port = (uint16_t)p;
                    u->parsed.has_explicit_port = true;
                }
            } else if (strlen(s) < sizeof(u->parsed.host)) {
                strcpy(u->parsed.host, s);
                webr_ascii_lower(u->parsed.host);
                u->parsed.has_explicit_port = false;
                u->parsed.port = (strcmp(u->parsed.scheme, "https") == 0) ? 443u : 80u;
            }
            break;
        }
        case URL_PROP_HOSTNAME:
            if (strlen(s) < sizeof(u->parsed.host)) {
                strcpy(u->parsed.host, s);
                webr_ascii_lower(u->parsed.host);
            }
            break;
        case URL_PROP_PORT:
            if (s[0] == '\0') {
                u->parsed.has_explicit_port = false;
                u->parsed.port = (strcmp(u->parsed.scheme, "https") == 0) ? 443u : 80u;
            } else {
                long p = strtol(s, NULL, 10);
                if (p > 0 && p <= 65535) {
                    u->parsed.port = (uint16_t)p;
                    u->parsed.has_explicit_port = true;
                }
            }
            break;
        case URL_PROP_PATHNAME:
            free(u->parsed.path);
            if (s[0] == '/') {
                u->parsed.path = webr_xstrdup(s);
            } else {
                webr_sbuf_t sb;
                webr_sbuf_init(&sb, NULL);
                webr_sbuf_appendf(&sb, "/%s", s);
                u->parsed.path = webr_xstrndup(sb.data ? sb.data : "/", sb.len);
                webr_sbuf_free(&sb);
            }
            break;
        case URL_PROP_SEARCH: {
            const char *q = (s[0] == '?') ? (s + 1) : s;
            free(u->parsed.query);
            u->parsed.query = (q[0] != '\0') ? webr_xstrdup(q) : NULL;
            url_sync_usp_from_query(ctx, u);
            break;
        }
        case URL_PROP_HASH: {
            const char *f = (s[0] == '#') ? (s + 1) : s;
            free(u->parsed.fragment);
            u->parsed.fragment = (f[0] != '\0') ? webr_xstrdup(f) : NULL;
            break;
        }
        case URL_PROP_USERNAME:
            free(u->username);
            u->username = webr_xstrdup(s);
            break;
        case URL_PROP_PASSWORD:
            free(u->password);
            u->password = webr_xstrdup(s);
            break;
        default:
            break;
    }
    JS_FreeCString(ctx, s);
    url_rebuild_href(u);
    return JS_UNDEFINED;
}

static JSValue url_search_params_get(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_url_t *u = (webr_js_url_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_URL]);
    if (!u) return JS_EXCEPTION;
    if (JS_IsUndefined(u->search_params)) {
        JSValue obj = JS_NewObjectProtoClass(ctx, jctx->protos[WEBR_CLS_URL_SEARCH_PARAMS],
                                             jctx->classes[WEBR_CLS_URL_SEARCH_PARAMS]);
        webr_js_usp_t *usp = (webr_js_usp_t *)calloc(1, sizeof(*usp));
        if (!usp) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
        usp->owner_url = u;
        if (u->parsed.query) usp_parse_query(usp, u->parsed.query, strlen(u->parsed.query));
        JS_SetOpaque(obj, usp);
        u->search_params = obj;
    }
    return JS_DupValue(ctx, u->search_params);
}

static JSValue url_to_string(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    return url_prop_get(ctx, this_val, URL_PROP_HREF);
}

static const JSCFunctionListEntry k_url_proto[] = {
    JS_CGETSET_MAGIC_DEF("href", url_prop_get, url_prop_set, URL_PROP_HREF),
    JS_CGETSET_MAGIC_DEF("origin", url_prop_get, NULL, URL_PROP_ORIGIN),
    JS_CGETSET_MAGIC_DEF("protocol", url_prop_get, url_prop_set, URL_PROP_PROTOCOL),
    JS_CGETSET_MAGIC_DEF("host", url_prop_get, url_prop_set, URL_PROP_HOST),
    JS_CGETSET_MAGIC_DEF("hostname", url_prop_get, url_prop_set, URL_PROP_HOSTNAME),
    JS_CGETSET_MAGIC_DEF("port", url_prop_get, url_prop_set, URL_PROP_PORT),
    JS_CGETSET_MAGIC_DEF("pathname", url_prop_get, url_prop_set, URL_PROP_PATHNAME),
    JS_CGETSET_MAGIC_DEF("search", url_prop_get, url_prop_set, URL_PROP_SEARCH),
    JS_CGETSET_MAGIC_DEF("hash", url_prop_get, url_prop_set, URL_PROP_HASH),
    JS_CGETSET_MAGIC_DEF("username", url_prop_get, url_prop_set, URL_PROP_USERNAME),
    JS_CGETSET_MAGIC_DEF("password", url_prop_get, url_prop_set, URL_PROP_PASSWORD),
    JS_CGETSET_DEF("searchParams", url_search_params_get, NULL),
    JS_CFUNC_DEF("toString", 0, url_to_string),
    JS_CFUNC_DEF("toJSON", 0, url_to_string),
};

static const JSCFunctionListEntry k_url_static[] = {
    JS_CFUNC_DEF("canParse", 1, url_static_can_parse),
    JS_CFUNC_DEF("parse", 1, url_static_parse),
};

/* ==========================================================================
 * 2. TextEncoder & TextDecoder (UTF-8)
 * ========================================================================== */
static bool webr_utf8_validate(const uint8_t *buf, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint8_t c = buf[i];
        if (c < 0x80u) {
            i++;
        } else if ((c & 0xE0u) == 0xC0u) {
            if (i + 1u >= len || (buf[i + 1u] & 0xC0u) != 0x80u || c < 0xC2u) return false;
            i += 2u;
        } else if ((c & 0xF0u) == 0xE0u) {
            if (i + 2u >= len || (buf[i + 1u] & 0xC0u) != 0x80u || (buf[i + 2u] & 0xC0u) != 0x80u) return false;
            if ((c == 0xE0u && buf[i + 1u] < 0xA0u) || (c == 0xEDu && buf[i + 1u] >= 0xA0u)) return false;
            i += 3u;
        } else if ((c & 0xF8u) == 0xF0u) {
            if (i + 3u >= len || (buf[i + 1u] & 0xC0u) != 0x80u ||
                (buf[i + 2u] & 0xC0u) != 0x80u || (buf[i + 3u] & 0xC0u) != 0x80u) return false;
            if ((c == 0xF0u && buf[i + 1u] < 0x90u) || c > 0xF4u ||
                (c == 0xF4u && buf[i + 1u] > 0x8Fu)) return false;
            i += 4u;
        } else {
            return false;
        }
    }
    return true;
}

static JSValue te_encode(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    const char *s = "";
    size_t len = 0;
    JSValue out;
    (void)this_val;
    if (argc >= 1 && !JS_IsUndefined(argv[0])) {
        s = JS_ToCStringLen(ctx, &len, argv[0]);
        if (!s) return JS_EXCEPTION;
        out = JS_NewUint8ArrayCopy(ctx, (const uint8_t *)s, len);
        JS_FreeCString(ctx, s);
        return out;
    }
    return JS_NewUint8ArrayCopy(ctx, (const uint8_t *)s, 0);
}

static JSValue te_encode_into(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    const char *s;
    size_t slen = 0, byte_off = 0, byte_len = 0, bpe = 0, ab_sz = 0;
    JSValue ab, res;
    uint8_t *dst;
    size_t written = 0, read_units = 0, i = 0;
    (void)this_val;
    if (argc < 2) return JS_ThrowTypeError(ctx, "encodeInto requires 2 arguments");
    s = JS_ToCStringLen(ctx, &slen, argv[0]);
    if (!s) return JS_EXCEPTION;
    ab = JS_GetTypedArrayBuffer(ctx, argv[1], &byte_off, &byte_len, &bpe);
    if (JS_IsException(ab)) { JS_FreeCString(ctx, s); return ab; }
    dst = JS_GetArrayBuffer(ctx, &ab_sz, ab);
    if (dst && byte_off + byte_len <= ab_sz) {
        dst += byte_off;
        while (i < slen) {
            unsigned char c = (unsigned char)s[i];
            size_t clen = (c < 0x80u) ? 1u : ((c & 0xE0u) == 0xC0u) ? 2u :
                          ((c & 0xF0u) == 0xE0u) ? 3u : 4u;
            if (i + clen > slen) clen = slen - i;
            if (written + clen > byte_len) break;
            memcpy(dst + written, s + i, clen);
            written += clen;
            read_units += (clen == 4u) ? 2u : 1u;
            i += clen;
        }
    }
    JS_FreeValue(ctx, ab);
    JS_FreeCString(ctx, s);
    res = JS_NewObject(ctx);
    JS_DefinePropertyValueStr(ctx, res, "read", JS_NewUint32(ctx, (uint32_t)read_units), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, res, "written", JS_NewUint32(ctx, (uint32_t)written), JS_PROP_C_W_E);
    return res;
}

static JSValue te_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    JSValue obj;
    (void)argc; (void)argv;
    obj = JS_IsObject(proto) ? JS_NewObjectProto(ctx, proto) : JS_NewObject(ctx);
    JS_FreeValue(ctx, proto);
    JS_DefinePropertyValueStr(ctx, obj, "encoding", JS_NewString(ctx, "utf-8"),
                              JS_PROP_ENUMERABLE | JS_PROP_CONFIGURABLE);
    return obj;
}

static JSValue td_decode(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    const uint8_t *ptr = NULL;
    size_t len = 0;
    JSValue fv, ibv;
    bool fatal, ignore_bom;

    if (argc < 1 || JS_IsUndefined(argv[0])) return JS_NewString(ctx, "");
    if (!webr_get_buffer_source(ctx, argv[0], &ptr, &len)) {
        return JS_ThrowTypeError(ctx, "TextDecoder.decode expects an ArrayBuffer or ArrayBufferView");
    }
    fv = JS_GetPropertyStr(ctx, this_val, "fatal");
    ibv = JS_GetPropertyStr(ctx, this_val, "ignoreBOM");
    fatal = JS_ToBool(ctx, fv) > 0;
    ignore_bom = JS_ToBool(ctx, ibv) > 0;
    JS_FreeValue(ctx, fv);
    JS_FreeValue(ctx, ibv);

    if (!ignore_bom && len >= 3u && ptr[0] == 0xEFu && ptr[1] == 0xBBu && ptr[2] == 0xBFu) {
        ptr += 3u;
        len -= 3u;
    }
    if (fatal && !webr_utf8_validate(ptr, len)) {
        return JS_ThrowTypeError(ctx, "The encoded data was not valid UTF-8");
    }
    return JS_NewStringLen(ctx, (const char *)ptr, len);
}

static JSValue td_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    JSValue obj = JS_IsObject(proto) ? JS_NewObjectProto(ctx, proto) : JS_NewObject(ctx);
    bool fatal = false, ignore_bom = false;
    const char *enc = "utf-8";
    JS_FreeValue(ctx, proto);

    if (argc >= 1 && !JS_IsUndefined(argv[0])) {
        const char *lbl = JS_ToCString(ctx, argv[0]);
        if (!lbl) { JS_FreeValue(ctx, obj); return JS_EXCEPTION; }
        if (strcasecmp(lbl, "utf-8") == 0 || strcasecmp(lbl, "utf8") == 0 ||
            strcasecmp(lbl, "unicode-1-1-utf-8") == 0 || strcasecmp(lbl, "ascii") == 0 ||
            strcasecmp(lbl, "us-ascii") == 0) {
            enc = "utf-8";
        } else if (strcasecmp(lbl, "latin1") == 0 || strcasecmp(lbl, "iso-8859-1") == 0 ||
                   strcasecmp(lbl, "windows-1252") == 0) {
            enc = "windows-1252";
        } else {
            JS_FreeCString(ctx, lbl);
            JS_FreeValue(ctx, obj);
            return JS_ThrowRangeError(ctx, "Unsupported TextDecoder encoding");
        }
        JS_FreeCString(ctx, lbl);
    }
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue v = JS_GetPropertyStr(ctx, argv[1], "fatal");
        fatal = JS_ToBool(ctx, v) > 0;
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "ignoreBOM");
        ignore_bom = JS_ToBool(ctx, v) > 0;
        JS_FreeValue(ctx, v);
    }
    JS_DefinePropertyValueStr(ctx, obj, "encoding", JS_NewString(ctx, enc), JS_PROP_ENUMERABLE | JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, obj, "fatal", JS_NewBool(ctx, fatal), JS_PROP_ENUMERABLE | JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, obj, "ignoreBOM", JS_NewBool(ctx, ignore_bom), JS_PROP_ENUMERABLE | JS_PROP_CONFIGURABLE);
    return obj;
}

static const JSCFunctionListEntry k_te_proto[] = {
    JS_CFUNC_DEF("encode", 1, te_encode),
    JS_CFUNC_DEF("encodeInto", 2, te_encode_into),
};
static const JSCFunctionListEntry k_td_proto[] = {
    JS_CFUNC_DEF("decode", 1, td_decode),
};

/* ==========================================================================
 * 3. Shared Async Task List (fetch(), XHR, AbortSignal.timeout)
 * ========================================================================== */
typedef enum webr_webapi_task_kind {
    WEBR_WT_FETCH = 0,
    WEBR_WT_XHR,
    WEBR_WT_ABORT_TIMEOUT
} webr_webapi_task_kind_t;

typedef struct webr_js_xhr webr_js_xhr_t;
typedef struct webr_js_abort_signal webr_js_abort_signal_t;

typedef void (*webr_abort_native_fn)(void *ud);
typedef struct webr_abort_cb_node {
    webr_abort_native_fn       fn;
    void                      *ud;
    struct webr_abort_cb_node *next;
} webr_abort_cb_node_t;

struct webr_js_fetch_task {
    webr_webapi_task_kind_t    kind;
    webr_js_ctx_t             *jctx;
    webr_net_async_req_t      *areq;
    webr_timer_id_t            timer_id;
    bool                       same_origin;
    bool                       no_cors;
    bool                       include_creds;
    bool                       cancelled;
    char                      *req_url;
    JSValue                    resolve_fn;
    JSValue                    reject_fn;
    JSValue                    owner_obj;   /* XHR object or AbortSignal object */
    JSValue                    signal_obj;  /* fetch AbortSignal (optional) */
    webr_js_xhr_t             *xhr;
    struct webr_js_fetch_task *next;
};

static void webapi_task_link(webr_js_ctx_t *jctx, webr_js_fetch_task_t *t) {
    t->next = jctx->fetch_tasks;
    jctx->fetch_tasks = t;
    if (t->kind == WEBR_WT_FETCH || t->kind == WEBR_WT_XHR) {
        jctx->inflight_fetches++;
    }
}

static void webapi_task_unlink(webr_js_ctx_t *jctx, webr_js_fetch_task_t *t) {
    webr_js_fetch_task_t **pp = &jctx->fetch_tasks;
    while (*pp) {
        if (*pp == t) {
            *pp = t->next;
            t->next = NULL;
            if ((t->kind == WEBR_WT_FETCH || t->kind == WEBR_WT_XHR) && jctx->inflight_fetches > 0u) {
                jctx->inflight_fetches--;
            }
            return;
        }
        pp = &(*pp)->next;
    }
}

/* ==========================================================================
 * 4. AbortController & AbortSignal
 * ========================================================================== */
struct webr_js_abort_signal {
    webr_js_ctx_t        *jctx;
    bool                  aborted;
    JSValue               reason;
    JSValue               onabort;
    webr_event_listener_t *listeners;
    webr_abort_cb_node_t  *native_cbs;
};

typedef struct webr_js_abort_ctrl {
    JSValue signal_obj;
} webr_js_abort_ctrl_t;

static void abort_signal_add_native_cb(webr_js_abort_signal_t *sig, webr_abort_native_fn fn, void *ud) {
    webr_abort_cb_node_t *n;
    if (!sig || !fn) return;
    n = (webr_abort_cb_node_t *)malloc(sizeof(*n));
    if (!n) return;
    n->fn = fn;
    n->ud = ud;
    n->next = sig->native_cbs;
    sig->native_cbs = n;
}

static void abort_signal_remove_native_cb(webr_js_abort_signal_t *sig, void *ud) {
    webr_abort_cb_node_t **pp;
    if (!sig) return;
    pp = &sig->native_cbs;
    while (*pp) {
        if ((*pp)->ud == ud) {
            webr_abort_cb_node_t *rm = *pp;
            *pp = rm->next;
            free(rm);
            return;
        }
        pp = &(*pp)->next;
    }
}

static void abort_signal_fire(webr_js_ctx_t *jctx, JSValueConst sig_obj, JSValueConst reason_in) {
    JSContext *ctx = jctx->ctx;
    webr_js_abort_signal_t *sig = (webr_js_abort_signal_t *)JS_GetOpaque(
        sig_obj, jctx->classes[WEBR_CLS_ABORT_SIGNAL]);
    webr_abort_cb_node_t *cbs;
    JSValue ev;

    if (!sig || sig->aborted) return;
    sig->aborted = true;
    JS_FreeValue(ctx, sig->reason);
    if (JS_IsUndefined(reason_in)) {
        sig->reason = webr_make_error_obj(ctx, "AbortError", "The operation was aborted.");
    } else {
        sig->reason = JS_DupValue(ctx, reason_in);
    }

    /* Detach native callbacks before invoking to avoid reentrancy corruption */
    cbs = sig->native_cbs;
    sig->native_cbs = NULL;
    while (cbs) {
        webr_abort_cb_node_t *nxt = cbs->next;
        cbs->fn(cbs->ud);
        free(cbs);
        cbs = nxt;
    }

    ev = webr_js_new_event(jctx, "abort", false, false, false, true);
    if (!JS_IsException(ev)) {
        webr_local_dispatch_event(jctx, sig_obj, &sig->listeners, sig->onabort, ev);
        JS_FreeValue(ctx, ev);
    }
}

static JSValue abort_signal_new(webr_js_ctx_t *jctx) {
    JSContext *ctx = jctx->ctx;
    JSValue obj = JS_NewObjectProtoClass(ctx, jctx->protos[WEBR_CLS_ABORT_SIGNAL],
                                         jctx->classes[WEBR_CLS_ABORT_SIGNAL]);
    webr_js_abort_signal_t *sig;
    if (JS_IsException(obj)) return obj;
    sig = (webr_js_abort_signal_t *)calloc(1, sizeof(*sig));
    if (!sig) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    sig->jctx = jctx;
    sig->reason = JS_UNDEFINED;
    sig->onabort = JS_NULL;
    JS_SetOpaque(obj, sig);
    return obj;
}

static void abort_signal_finalizer(JSRuntime *rt, JSValue val) {
    webr_js_abort_signal_t *sig = (webr_js_abort_signal_t *)JS_GetOpaque(val, JS_GetClassID(val));
    webr_abort_cb_node_t *n;
    if (!sig) return;
    JS_FreeValueRT(rt, sig->reason);
    JS_FreeValueRT(rt, sig->onabort);
    webr_local_free_listeners_rt(rt, &sig->listeners);
    n = sig->native_cbs;
    while (n) {
        webr_abort_cb_node_t *nxt = n->next;
        free(n);
        n = nxt;
    }
    free(sig);
}

static void abort_signal_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_abort_signal_t *sig = (webr_js_abort_signal_t *)JS_GetOpaque(val, JS_GetClassID(val));
    if (!sig) return;
    JS_MarkValue(rt, sig->reason, mark_func);
    JS_MarkValue(rt, sig->onabort, mark_func);
    webr_js_mark_listeners(rt, sig->listeners, mark_func);
}

static JSValue abort_signal_aborted_get(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_abort_signal_t *sig = (webr_js_abort_signal_t *)JS_GetOpaque2(
        ctx, this_val, jctx->classes[WEBR_CLS_ABORT_SIGNAL]);
    return sig ? JS_NewBool(ctx, sig->aborted) : JS_EXCEPTION;
}

static JSValue abort_signal_reason_get(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_abort_signal_t *sig = (webr_js_abort_signal_t *)JS_GetOpaque2(
        ctx, this_val, jctx->classes[WEBR_CLS_ABORT_SIGNAL]);
    return sig ? JS_DupValue(ctx, sig->reason) : JS_EXCEPTION;
}

static JSValue abort_signal_onabort_get(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_abort_signal_t *sig = (webr_js_abort_signal_t *)JS_GetOpaque2(
        ctx, this_val, jctx->classes[WEBR_CLS_ABORT_SIGNAL]);
    return sig ? JS_DupValue(ctx, sig->onabort) : JS_EXCEPTION;
}

static JSValue abort_signal_onabort_set(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_abort_signal_t *sig = (webr_js_abort_signal_t *)JS_GetOpaque2(
        ctx, this_val, jctx->classes[WEBR_CLS_ABORT_SIGNAL]);
    if (!sig) return JS_EXCEPTION;
    JS_FreeValue(ctx, sig->onabort);
    sig->onabort = JS_IsFunction(ctx, val) ? JS_DupValue(ctx, val) : JS_NULL;
    return JS_UNDEFINED;
}

static JSValue abort_signal_throw_if_aborted(JSContext *ctx, JSValueConst this_val,
                                             int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_abort_signal_t *sig = (webr_js_abort_signal_t *)JS_GetOpaque2(
        ctx, this_val, jctx->classes[WEBR_CLS_ABORT_SIGNAL]);
    (void)argc; (void)argv;
    if (!sig) return JS_EXCEPTION;
    if (sig->aborted) return JS_Throw(ctx, JS_DupValue(ctx, sig->reason));
    return JS_UNDEFINED;
}

static JSValue abort_signal_add_el(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_abort_signal_t *sig = (webr_js_abort_signal_t *)JS_GetOpaque2(
        ctx, this_val, jctx->classes[WEBR_CLS_ABORT_SIGNAL]);
    const char *type;
    if (!sig) return JS_EXCEPTION;
    if (argc < 2) return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type) return JS_EXCEPTION;
    webr_local_add_listener(ctx, &sig->listeners, type, argv[1], argc >= 3 ? argv[2] : JS_UNDEFINED);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}

static JSValue abort_signal_rem_el(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_abort_signal_t *sig = (webr_js_abort_signal_t *)JS_GetOpaque2(
        ctx, this_val, jctx->classes[WEBR_CLS_ABORT_SIGNAL]);
    const char *type;
    if (!sig) return JS_EXCEPTION;
    if (argc < 2) return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type) return JS_EXCEPTION;
    webr_local_remove_listener(ctx, &sig->listeners, type, argv[1], argc >= 3 ? argv[2] : JS_UNDEFINED);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}

static JSValue abort_signal_dispatch(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_abort_signal_t *sig = (webr_js_abort_signal_t *)JS_GetOpaque2(
        ctx, this_val, jctx->classes[WEBR_CLS_ABORT_SIGNAL]);
    if (!sig || argc < 1) return JS_FALSE;
    return JS_NewBool(ctx, webr_local_dispatch_event(jctx, this_val, &sig->listeners, sig->onabort, argv[0]));
}

static JSValue abort_signal_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    (void)new_target; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}

static JSValue abort_signal_static_abort(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue sig_obj = abort_signal_new(jctx);
    (void)this_val;
    if (JS_IsException(sig_obj)) return sig_obj;
    abort_signal_fire(jctx, sig_obj, argc >= 1 ? argv[0] : JS_UNDEFINED);
    return sig_obj;
}

static void abort_timeout_timer_cb(webr_timer_id_t tid, void *ud) {
    webr_js_fetch_task_t *t = (webr_js_fetch_task_t *)ud;
    webr_js_ctx_t *jctx = t->jctx;
    JSContext *ctx = jctx->ctx;
    JSValue sig_obj = t->owner_obj;
    JSValue err;
    (void)tid;

    webapi_task_unlink(jctx, t);
    t->owner_obj = JS_UNDEFINED;
    free(t);

    err = webr_make_error_obj(ctx, "TimeoutError", "The operation timed out.");
    abort_signal_fire(jctx, sig_obj, err);
    JS_FreeValue(ctx, err);
    JS_FreeValue(ctx, sig_obj);
    webr_js_drain_microtasks(jctx);
}

static JSValue abort_signal_static_timeout(JSContext *ctx, JSValueConst this_val,
                                           int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    int64_t ms = 0;
    JSValue sig_obj;
    webr_js_fetch_task_t *t;
    (void)this_val;
    if (argc < 1 || JS_ToInt64(ctx, &ms, argv[0]) < 0) return JS_EXCEPTION;
    if (ms < 0) ms = 0;
    sig_obj = abort_signal_new(jctx);
    if (JS_IsException(sig_obj)) return sig_obj;
    if (jctx->env.loop) {
        t = (webr_js_fetch_task_t *)calloc(1, sizeof(*t));
        if (t) {
            t->kind = WEBR_WT_ABORT_TIMEOUT;
            t->jctx = jctx;
            t->resolve_fn = JS_UNDEFINED;
            t->reject_fn = JS_UNDEFINED;
            t->signal_obj = JS_UNDEFINED;
            t->owner_obj = JS_DupValue(ctx, sig_obj);
            t->timer_id = webr_loop_timer_add(jctx->env.loop, (uint64_t)ms, 0,
                                              abort_timeout_timer_cb, t);
            webapi_task_link(jctx, t);
        }
    }
    return sig_obj;
}

static const JSCFunctionListEntry k_abort_signal_proto[] = {
    JS_CGETSET_DEF("aborted", abort_signal_aborted_get, NULL),
    JS_CGETSET_DEF("reason", abort_signal_reason_get, NULL),
    JS_CGETSET_DEF("onabort", abort_signal_onabort_get, abort_signal_onabort_set),
    JS_CFUNC_DEF("throwIfAborted", 0, abort_signal_throw_if_aborted),
    JS_CFUNC_DEF("addEventListener", 2, abort_signal_add_el),
    JS_CFUNC_DEF("removeEventListener", 2, abort_signal_rem_el),
    JS_CFUNC_DEF("dispatchEvent", 1, abort_signal_dispatch),
};

static const JSCFunctionListEntry k_abort_signal_static[] = {
    JS_CFUNC_DEF("abort", 0, abort_signal_static_abort),
    JS_CFUNC_DEF("timeout", 1, abort_signal_static_timeout),
};

static void abort_ctrl_finalizer(JSRuntime *rt, JSValue val) {
    webr_js_abort_ctrl_t *c = (webr_js_abort_ctrl_t *)JS_GetOpaque(val, JS_GetClassID(val));
    if (!c) return;
    JS_FreeValueRT(rt, c->signal_obj);
    free(c);
}

static void abort_ctrl_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_abort_ctrl_t *c = (webr_js_abort_ctrl_t *)JS_GetOpaque(val, JS_GetClassID(val));
    if (c) JS_MarkValue(rt, c->signal_obj, mark_func);
}

static JSValue abort_ctrl_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    JSValue obj;
    webr_js_abort_ctrl_t *c;
    (void)argc; (void)argv;
    if (JS_IsException(proto) || !JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = JS_DupValue(ctx, jctx->protos[WEBR_CLS_ABORT_CONTROLLER]);
    }
    obj = JS_NewObjectProtoClass(ctx, proto, jctx->classes[WEBR_CLS_ABORT_CONTROLLER]);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;
    c = (webr_js_abort_ctrl_t *)calloc(1, sizeof(*c));
    if (!c) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    c->signal_obj = abort_signal_new(jctx);
    JS_SetOpaque(obj, c);
    return obj;
}

static JSValue abort_ctrl_signal_get(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_abort_ctrl_t *c = (webr_js_abort_ctrl_t *)JS_GetOpaque2(
        ctx, this_val, jctx->classes[WEBR_CLS_ABORT_CONTROLLER]);
    return c ? JS_DupValue(ctx, c->signal_obj) : JS_EXCEPTION;
}

static JSValue abort_ctrl_abort(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_abort_ctrl_t *c = (webr_js_abort_ctrl_t *)JS_GetOpaque2(
        ctx, this_val, jctx->classes[WEBR_CLS_ABORT_CONTROLLER]);
    if (!c) return JS_EXCEPTION;
    abort_signal_fire(jctx, c->signal_obj, argc >= 1 ? argv[0] : JS_UNDEFINED);
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry k_abort_ctrl_proto[] = {
    JS_CGETSET_DEF("signal", abort_ctrl_signal_get, NULL),
    JS_CFUNC_DEF("abort", 0, abort_ctrl_abort),
};

/* ==========================================================================
 * 5. FormData (needed by body extraction & standalone)
 * ========================================================================== */
typedef struct webr_fd_entry {
    char *name;
    char *value;
    char *filename;
} webr_fd_entry_t;

typedef struct webr_js_formdata {
    webr_fd_entry_t *items;
    size_t           count;
    size_t           cap;
} webr_js_formdata_t;

static void fd_append_raw(webr_js_formdata_t *fd, const char *name,
                          const char *val, const char *filename) {
    if (fd->count == fd->cap) {
        size_t nc = fd->cap ? fd->cap * 2u : 8u;
        webr_fd_entry_t *nb = (webr_fd_entry_t *)realloc(fd->items, nc * sizeof(*nb));
        if (!nb) return;
        fd->items = nb;
        fd->cap = nc;
    }
    fd->items[fd->count].name = webr_xstrdup(name ? name : "");
    fd->items[fd->count].value = webr_xstrdup(val ? val : "");
    fd->items[fd->count].filename = filename ? webr_xstrdup(filename) : NULL;
    fd->count++;
}

static void fd_finalizer(JSRuntime *rt, JSValue val) {
    webr_js_formdata_t *fd = (webr_js_formdata_t *)JS_GetOpaque(val, JS_GetClassID(val));
    size_t i;
    (void)rt;
    if (!fd) return;
    for (i = 0; i < fd->count; i++) {
        free(fd->items[i].name);
        free(fd->items[i].value);
        free(fd->items[i].filename);
    }
    free(fd->items);
    free(fd);
}

static void fd_collect_form_controls(webr_document_t *doc, lxb_dom_node_t *root,
                                     webr_js_formdata_t *fd) {
    lxb_dom_node_t *cur;
    for (cur = root->first_child; cur; cur = cur->next) {
        if (cur->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
        lxb_dom_element_t *el = lxb_dom_interface_element(cur);
        lxb_tag_id_t tag = lxb_dom_element_tag_id(el);
        if (tag == LXB_TAG_TEMPLATE) continue;

        if (!webr_dom_is_disabled(el)) {
            webr_str_view_t nm = webr_dom_get_attr(el, "name");
            if (nm.ptr && nm.len > 0u) {
                char *nstr = webr_xstrndup(nm.ptr, nm.len);
                webr_node_slot_t *slot = webr_doc_slot_for_lxb(doc, cur);
                if (tag == LXB_TAG_INPUT && slot) {
                    webr_str_view_t itype = webr_dom_get_attr(el, "type");
                    bool is_chk = (itype.ptr &&
                        ((itype.len == 8u && strncasecmp(itype.ptr, "checkbox", 8) == 0) ||
                         (itype.len == 5u && strncasecmp(itype.ptr, "radio", 5) == 0)));
                    bool is_skip = (itype.ptr &&
                        ((itype.len == 6u && strncasecmp(itype.ptr, "submit", 6) == 0) ||
                         (itype.len == 6u && strncasecmp(itype.ptr, "button", 6) == 0) ||
                         (itype.len == 5u && strncasecmp(itype.ptr, "reset", 5) == 0) ||
                         (itype.len == 5u && strncasecmp(itype.ptr, "image", 5) == 0)));
                    if (!is_skip) {
                        if (is_chk) {
                            if (webr_dom_get_input_checked(slot)) {
                                webr_str_view_t v = webr_dom_get_input_value(doc, slot);
                                char *vs = (v.ptr && v.len > 0u) ? webr_xstrndup(v.ptr, v.len) : webr_xstrdup("on");
                                fd_append_raw(fd, nstr, vs, NULL);
                                free(vs);
                            }
                        } else {
                            webr_str_view_t v = webr_dom_get_input_value(doc, slot);
                            char *vs = webr_xstrndup(v.ptr ? v.ptr : "", v.len);
                            fd_append_raw(fd, nstr, vs, NULL);
                            free(vs);
                        }
                    }
                } else if (tag == LXB_TAG_TEXTAREA && slot) {
                    webr_str_view_t v = webr_dom_get_input_value(doc, slot);
                    char *vs = webr_xstrndup(v.ptr ? v.ptr : "", v.len);
                    fd_append_raw(fd, nstr, vs, NULL);
                    free(vs);
                } else if (tag == LXB_TAG_SELECT) {
                    lxb_dom_node_t *opt;
                    for (opt = cur->first_child; opt; ) {
                        if (opt->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                            lxb_dom_element_tag_id(lxb_dom_interface_element(opt)) == LXB_TAG_OPTION) {
                            lxb_dom_element_t *oel = lxb_dom_interface_element(opt);
                            webr_node_slot_t *oslot = webr_doc_slot_for_lxb(doc, opt);
                            if (oslot && !webr_dom_is_disabled(oel) && webr_dom_get_option_selected(oslot)) {
                                webr_str_view_t ov = webr_dom_get_attr(oel, "value");
                                if (ov.ptr) {
                                    char *vs = webr_xstrndup(ov.ptr, ov.len);
                                    fd_append_raw(fd, nstr, vs, NULL);
                                    free(vs);
                                } else {
                                    size_t tlen = 0;
                                    lxb_char_t *tc = lxb_dom_node_text_content(opt, &tlen);
                                    char *vs = webr_xstrndup(tc ? (const char *)tc : "", tlen);
                                    fd_append_raw(fd, nstr, vs, NULL);
                                    free(vs);
                                    if (tc) lxb_dom_document_destroy_text(opt->owner_document, tc);
                                }
                            }
                        }
                        if (opt->first_child) {
                            opt = opt->first_child;
                        } else {
                            while (opt != cur && !opt->next) opt = opt->parent;
                            if (opt == cur) break;
                            opt = opt->next;
                        }
                    }
                }
                free(nstr);
            }
        }
        if (tag != LXB_TAG_SELECT) {
            fd_collect_form_controls(doc, cur, fd);
        }
    }
}

static JSValue fd_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    JSValue obj;
    webr_js_formdata_t *fd;
    if (JS_IsException(proto) || !JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = JS_DupValue(ctx, jctx->protos[WEBR_CLS_FORM_DATA]);
    }
    obj = JS_NewObjectProtoClass(ctx, proto, jctx->classes[WEBR_CLS_FORM_DATA]);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;
    fd = (webr_js_formdata_t *)calloc(1, sizeof(*fd));
    if (!fd) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    JS_SetOpaque(obj, fd);

    if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        lxb_dom_node_t *node = webr_js_unwrap_node(ctx, argv[0]);
        if (!node || node->type != LXB_DOM_NODE_TYPE_ELEMENT ||
            lxb_dom_element_tag_id(lxb_dom_interface_element(node)) != LXB_TAG_FORM) {
            JS_FreeValue(ctx, obj);
            return JS_ThrowTypeError(ctx, "FormData argument is not an HTMLFormElement");
        }
        if (jctx->env.doc) fd_collect_form_controls(jctx->env.doc, node, fd);
    }
    return obj;
}

static webr_js_formdata_t *fd_get_self(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    return (webr_js_formdata_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_FORM_DATA]);
}

static JSValue fd_append(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_formdata_t *fd = fd_get_self(ctx, this_val);
    const char *n, *v, *fn = NULL;
    if (!fd) return JS_EXCEPTION;
    if (argc < 2) return JS_ThrowTypeError(ctx, "FormData.append requires 2 arguments");
    n = JS_ToCString(ctx, argv[0]);
    v = JS_ToCString(ctx, argv[1]);
    if (argc >= 3 && !JS_IsUndefined(argv[2])) fn = JS_ToCString(ctx, argv[2]);
    if (n && v) fd_append_raw(fd, n, v, fn);
    JS_FreeCString(ctx, n);
    JS_FreeCString(ctx, v);
    if (fn) JS_FreeCString(ctx, fn);
    return JS_UNDEFINED;
}

static JSValue fd_set_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_formdata_t *fd = fd_get_self(ctx, this_val);
    const char *n, *v, *fn = NULL;
    size_t i, w = 0;
    bool replaced = false;
    if (!fd) return JS_EXCEPTION;
    if (argc < 2) return JS_ThrowTypeError(ctx, "FormData.set requires 2 arguments");
    n = JS_ToCString(ctx, argv[0]);
    v = JS_ToCString(ctx, argv[1]);
    if (argc >= 3 && !JS_IsUndefined(argv[2])) fn = JS_ToCString(ctx, argv[2]);
    if (!n || !v) { JS_FreeCString(ctx, n); JS_FreeCString(ctx, v); if (fn) JS_FreeCString(ctx, fn); return JS_EXCEPTION; }
    for (i = 0; i < fd->count; i++) {
        if (strcmp(fd->items[i].name, n) == 0) {
            if (!replaced) {
                free(fd->items[i].value);
                free(fd->items[i].filename);
                fd->items[i].value = webr_xstrdup(v);
                fd->items[i].filename = fn ? webr_xstrdup(fn) : NULL;
                fd->items[w++] = fd->items[i];
                replaced = true;
            } else {
                free(fd->items[i].name);
                free(fd->items[i].value);
                free(fd->items[i].filename);
            }
        } else {
            fd->items[w++] = fd->items[i];
        }
    }
    fd->count = w;
    if (!replaced) fd_append_raw(fd, n, v, fn);
    JS_FreeCString(ctx, n);
    JS_FreeCString(ctx, v);
    if (fn) JS_FreeCString(ctx, fn);
    return JS_UNDEFINED;
}

static JSValue fd_get_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_formdata_t *fd = fd_get_self(ctx, this_val);
    const char *n;
    size_t i;
    if (!fd) return JS_EXCEPTION;
    if (argc < 1) return JS_NULL;
    n = JS_ToCString(ctx, argv[0]);
    if (!n) return JS_EXCEPTION;
    for (i = 0; i < fd->count; i++) {
        if (strcmp(fd->items[i].name, n) == 0) {
            JSValue out = JS_NewString(ctx, fd->items[i].value);
            JS_FreeCString(ctx, n);
            return out;
        }
    }
    JS_FreeCString(ctx, n);
    return JS_NULL;
}

static JSValue fd_get_all(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_formdata_t *fd = fd_get_self(ctx, this_val);
    const char *n;
    JSValue arr;
    size_t i;
    uint32_t k = 0;
    if (!fd) return JS_EXCEPTION;
    arr = JS_NewArray(ctx);
    if (argc < 1) return arr;
    n = JS_ToCString(ctx, argv[0]);
    if (!n) { JS_FreeValue(ctx, arr); return JS_EXCEPTION; }
    for (i = 0; i < fd->count; i++) {
        if (strcmp(fd->items[i].name, n) == 0) {
            JS_SetPropertyUint32(ctx, arr, k++, JS_NewString(ctx, fd->items[i].value));
        }
    }
    JS_FreeCString(ctx, n);
    return arr;
}

static JSValue fd_delete(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_formdata_t *fd = fd_get_self(ctx, this_val);
    const char *n;
    size_t i, w = 0;
    if (!fd) return JS_EXCEPTION;
    if (argc < 1) return JS_UNDEFINED;
    n = JS_ToCString(ctx, argv[0]);
    if (!n) return JS_EXCEPTION;
    for (i = 0; i < fd->count; i++) {
        if (strcmp(fd->items[i].name, n) == 0) {
            free(fd->items[i].name);
            free(fd->items[i].value);
            free(fd->items[i].filename);
        } else {
            fd->items[w++] = fd->items[i];
        }
    }
    fd->count = w;
    JS_FreeCString(ctx, n);
    return JS_UNDEFINED;
}

static JSValue fd_has(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_formdata_t *fd = fd_get_self(ctx, this_val);
    const char *n;
    size_t i;
    bool found = false;
    if (!fd) return JS_EXCEPTION;
    if (argc < 1) return JS_FALSE;
    n = JS_ToCString(ctx, argv[0]);
    if (!n) return JS_EXCEPTION;
    for (i = 0; i < fd->count; i++) {
        if (strcmp(fd->items[i].name, n) == 0) { found = true; break; }
    }
    JS_FreeCString(ctx, n);
    return JS_NewBool(ctx, found);
}

static JSValue fd_iter_common(JSContext *ctx, JSValueConst this_val, int kind) {
    webr_js_formdata_t *fd = fd_get_self(ctx, this_val);
    JSValue arr;
    size_t i;
    if (!fd) return JS_EXCEPTION;
    arr = JS_NewArray(ctx);
    for (i = 0; i < fd->count; i++) {
        if (kind == 0) {
            JSValue pair = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, pair, 0, JS_NewString(ctx, fd->items[i].name));
            JS_SetPropertyUint32(ctx, pair, 1, JS_NewString(ctx, fd->items[i].value));
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i, pair);
        } else if (kind == 1) {
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i, JS_NewString(ctx, fd->items[i].name));
        } else {
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i, JS_NewString(ctx, fd->items[i].value));
        }
    }
    return webr_make_array_iterator(ctx, arr);
}

static JSValue fd_entries(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    return fd_iter_common(ctx, this_val, 0);
}
static JSValue fd_keys(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    return fd_iter_common(ctx, this_val, 1);
}
static JSValue fd_values(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    return fd_iter_common(ctx, this_val, 2);
}

static JSValue fd_for_each(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_formdata_t *fd = fd_get_self(ctx, this_val);
    JSValueConst this_arg = (argc >= 2) ? argv[1] : JS_UNDEFINED;
    size_t i;
    if (!fd) return JS_EXCEPTION;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "forEach callback is not a function");
    }
    for (i = 0; i < fd->count; i++) {
        JSValue args[3];
        JSValue r;
        args[0] = JS_NewString(ctx, fd->items[i].value);
        args[1] = JS_NewString(ctx, fd->items[i].name);
        args[2] = JS_DupValue(ctx, this_val);
        r = JS_Call(ctx, argv[0], this_arg, 3, args);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
        JS_FreeValue(ctx, args[2]);
        if (JS_IsException(r)) return r;
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry k_fd_proto[] = {
    JS_CFUNC_DEF("append", 2, fd_append),
    JS_CFUNC_DEF("set", 2, fd_set_fn),
    JS_CFUNC_DEF("get", 1, fd_get_fn),
    JS_CFUNC_DEF("getAll", 1, fd_get_all),
    JS_CFUNC_DEF("delete", 1, fd_delete),
    JS_CFUNC_DEF("has", 1, fd_has),
    JS_CFUNC_DEF("entries", 0, fd_entries),
    JS_CFUNC_DEF("keys", 0, fd_keys),
    JS_CFUNC_DEF("values", 0, fd_values),
    JS_CFUNC_DEF("forEach", 1, fd_for_each),
};

/* ==========================================================================
 * 6. Headers, Request, Response & async fetch()
 * ========================================================================== */
typedef struct webr_js_headers {
    webr_kv_t *items;
    size_t     count;
    size_t     cap;
} webr_js_headers_t;

static void hdr_append_raw(webr_js_headers_t *h, const char *name, const char *val) {
    char *k;
    if (!name) return;
    if (h->count == h->cap) {
        size_t nc = h->cap ? h->cap * 2u : 8u;
        webr_kv_t *nb = (webr_kv_t *)realloc(h->items, nc * sizeof(*nb));
        if (!nb) return;
        h->items = nb;
        h->cap = nc;
    }
    k = webr_xstrdup(name);
    webr_ascii_lower(k);
    h->items[h->count].key = k;
    h->items[h->count].val = webr_xstrdup(val ? val : "");
    h->count++;
}

static void hdr_set_raw(webr_js_headers_t *h, const char *name, const char *val) {
    size_t i, w = 0;
    bool replaced = false;
    if (!name) return;
    for (i = 0; i < h->count; i++) {
        if (strcasecmp(h->items[i].key, name) == 0) {
            if (!replaced) {
                free(h->items[i].val);
                h->items[i].val = webr_xstrdup(val ? val : "");
                h->items[w++] = h->items[i];
                replaced = true;
            } else {
                free(h->items[i].key);
                free(h->items[i].val);
            }
        } else {
            h->items[w++] = h->items[i];
        }
    }
    h->count = w;
    if (!replaced) hdr_append_raw(h, name, val);
}

static bool hdr_has_raw(const webr_js_headers_t *h, const char *name) {
    size_t i;
    for (i = 0; i < h->count; i++) {
        if (strcasecmp(h->items[i].key, name) == 0) return true;
    }
    return false;
}

static char *hdr_get_joined(const webr_js_headers_t *h, const char *name) {
    webr_sbuf_t sb;
    size_t i;
    bool found = false;
    webr_sbuf_init(&sb, NULL);
    for (i = 0; i < h->count; i++) {
        if (strcasecmp(h->items[i].key, name) == 0) {
            if (found) webr_sbuf_append(&sb, ", ", 2);
            webr_sbuf_append_str(&sb, h->items[i].val);
            found = true;
        }
    }
    if (!found) { webr_sbuf_free(&sb); return NULL; }
    char *out = webr_xstrndup(sb.data ? sb.data : "", sb.len);
    webr_sbuf_free(&sb);
    return out;
}

static void hdr_fill_from_js(JSContext *ctx, webr_js_headers_t *h, JSValueConst init) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_headers_t *other;
    if (JS_IsUndefined(init) || JS_IsNull(init)) return;
    other = (webr_js_headers_t *)JS_GetOpaque(init, jctx->classes[WEBR_CLS_HEADERS]);
    if (other) {
        size_t i;
        for (i = 0; i < other->count; i++) hdr_append_raw(h, other->items[i].key, other->items[i].val);
    } else if (JS_IsArray(init)) {
        JSValue lv = JS_GetPropertyStr(ctx, init, "length");
        uint32_t len = 0, i;
        JS_ToUint32(ctx, &len, lv);
        JS_FreeValue(ctx, lv);
        for (i = 0; i < len; i++) {
            JSValue pair = JS_GetPropertyUint32(ctx, init, i);
            JSValue kv = JS_GetPropertyUint32(ctx, pair, 0);
            JSValue vv = JS_GetPropertyUint32(ctx, pair, 1);
            const char *ks = JS_ToCString(ctx, kv);
            const char *vs = JS_ToCString(ctx, vv);
            if (ks && vs) hdr_append_raw(h, ks, vs);
            JS_FreeCString(ctx, ks);
            JS_FreeCString(ctx, vs);
            JS_FreeValue(ctx, kv);
            JS_FreeValue(ctx, vv);
            JS_FreeValue(ctx, pair);
        }
    } else if (JS_IsObject(init)) {
        JSPropertyEnum *tab = NULL;
        uint32_t count = 0, i;
        if (JS_GetOwnPropertyNames(ctx, &tab, &count, init,
                                   JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
            for (i = 0; i < count; i++) {
                const char *ks = JS_AtomToCString(ctx, tab[i].atom);
                JSValue vv = JS_GetProperty(ctx, init, tab[i].atom);
                const char *vs = JS_ToCString(ctx, vv);
                if (ks && vs) hdr_append_raw(h, ks, vs);
                JS_FreeCString(ctx, ks);
                JS_FreeCString(ctx, vs);
                JS_FreeValue(ctx, vv);
            }
            JS_FreePropertyEnum(ctx, tab, count);
        }
    }
}

static JSValue hdr_new_obj(webr_js_ctx_t *jctx, webr_js_headers_t **out_h) {
    JSContext *ctx = jctx->ctx;
    JSValue obj = JS_NewObjectProtoClass(ctx, jctx->protos[WEBR_CLS_HEADERS],
                                         jctx->classes[WEBR_CLS_HEADERS]);
    webr_js_headers_t *h;
    if (JS_IsException(obj)) return obj;
    h = (webr_js_headers_t *)calloc(1, sizeof(*h));
    if (!h) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    JS_SetOpaque(obj, h);
    if (out_h) *out_h = h;
    return obj;
}

static void hdr_finalizer(JSRuntime *rt, JSValue val) {
    webr_js_headers_t *h = (webr_js_headers_t *)JS_GetOpaque(val, JS_GetClassID(val));
    size_t i;
    (void)rt;
    if (!h) return;
    for (i = 0; i < h->count; i++) {
        free(h->items[i].key);
        free(h->items[i].val);
    }
    free(h->items);
    free(h);
}

static webr_js_headers_t *hdr_self(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    return (webr_js_headers_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_HEADERS]);
}

static JSValue hdr_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    JSValue obj;
    webr_js_headers_t *h;
    if (JS_IsException(proto) || !JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = JS_DupValue(ctx, jctx->protos[WEBR_CLS_HEADERS]);
    }
    obj = JS_NewObjectProtoClass(ctx, proto, jctx->classes[WEBR_CLS_HEADERS]);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;
    h = (webr_js_headers_t *)calloc(1, sizeof(*h));
    if (!h) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    JS_SetOpaque(obj, h);
    if (argc >= 1) hdr_fill_from_js(ctx, h, argv[0]);
    return obj;
}

static JSValue hdr_append(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_headers_t *h = hdr_self(ctx, this_val);
    const char *k, *v;
    if (!h) return JS_EXCEPTION;
    if (argc < 2) return JS_ThrowTypeError(ctx, "Headers.append requires 2 arguments");
    k = JS_ToCString(ctx, argv[0]);
    v = JS_ToCString(ctx, argv[1]);
    if (k && v) hdr_append_raw(h, k, v);
    JS_FreeCString(ctx, k);
    JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}

static JSValue hdr_set(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_headers_t *h = hdr_self(ctx, this_val);
    const char *k, *v;
    if (!h) return JS_EXCEPTION;
    if (argc < 2) return JS_ThrowTypeError(ctx, "Headers.set requires 2 arguments");
    k = JS_ToCString(ctx, argv[0]);
    v = JS_ToCString(ctx, argv[1]);
    if (k && v) hdr_set_raw(h, k, v);
    JS_FreeCString(ctx, k);
    JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}

static JSValue hdr_get_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_headers_t *h = hdr_self(ctx, this_val);
    const char *k;
    char *val;
    JSValue out;
    if (!h) return JS_EXCEPTION;
    if (argc < 1) return JS_NULL;
    k = JS_ToCString(ctx, argv[0]);
    if (!k) return JS_EXCEPTION;
    val = hdr_get_joined(h, k);
    JS_FreeCString(ctx, k);
    if (!val) return JS_NULL;
    out = JS_NewString(ctx, val);
    free(val);
    return out;
}

static JSValue hdr_has(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_headers_t *h = hdr_self(ctx, this_val);
    const char *k;
    bool ok;
    if (!h) return JS_EXCEPTION;
    if (argc < 1) return JS_FALSE;
    k = JS_ToCString(ctx, argv[0]);
    if (!k) return JS_EXCEPTION;
    ok = hdr_has_raw(h, k);
    JS_FreeCString(ctx, k);
    return JS_NewBool(ctx, ok);
}

static JSValue hdr_delete(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_headers_t *h = hdr_self(ctx, this_val);
    const char *k;
    size_t i, w = 0;
    if (!h) return JS_EXCEPTION;
    if (argc < 1) return JS_UNDEFINED;
    k = JS_ToCString(ctx, argv[0]);
    if (!k) return JS_EXCEPTION;
    for (i = 0; i < h->count; i++) {
        if (strcasecmp(h->items[i].key, k) == 0) {
            free(h->items[i].key);
            free(h->items[i].val);
        } else {
            h->items[w++] = h->items[i];
        }
    }
    h->count = w;
    JS_FreeCString(ctx, k);
    return JS_UNDEFINED;
}

static JSValue hdr_get_set_cookie(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_headers_t *h = hdr_self(ctx, this_val);
    JSValue arr;
    size_t i;
    uint32_t n = 0;
    (void)argc; (void)argv;
    if (!h) return JS_EXCEPTION;
    arr = JS_NewArray(ctx);
    for (i = 0; i < h->count; i++) {
        if (strcasecmp(h->items[i].key, "set-cookie") == 0) {
            JS_SetPropertyUint32(ctx, arr, n++, JS_NewString(ctx, h->items[i].val));
        }
    }
    return arr;
}

static JSValue hdr_iter_common(JSContext *ctx, JSValueConst this_val, int kind) {
    webr_js_headers_t *h = hdr_self(ctx, this_val);
    JSValue arr;
    size_t i;
    if (!h) return JS_EXCEPTION;
    arr = JS_NewArray(ctx);
    for (i = 0; i < h->count; i++) {
        if (kind == 0) {
            JSValue pair = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, pair, 0, JS_NewString(ctx, h->items[i].key));
            JS_SetPropertyUint32(ctx, pair, 1, JS_NewString(ctx, h->items[i].val));
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i, pair);
        } else if (kind == 1) {
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i, JS_NewString(ctx, h->items[i].key));
        } else {
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i, JS_NewString(ctx, h->items[i].val));
        }
    }
    return webr_make_array_iterator(ctx, arr);
}

static JSValue hdr_entries(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    return hdr_iter_common(ctx, this_val, 0);
}
static JSValue hdr_keys(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    return hdr_iter_common(ctx, this_val, 1);
}
static JSValue hdr_values(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    return hdr_iter_common(ctx, this_val, 2);
}

static JSValue hdr_for_each(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_headers_t *h = hdr_self(ctx, this_val);
    JSValueConst this_arg = (argc >= 2) ? argv[1] : JS_UNDEFINED;
    size_t i;
    if (!h) return JS_EXCEPTION;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "forEach callback is not a function");
    }
    for (i = 0; i < h->count; i++) {
        JSValue args[3];
        JSValue r;
        args[0] = JS_NewString(ctx, h->items[i].val);
        args[1] = JS_NewString(ctx, h->items[i].key);
        args[2] = JS_DupValue(ctx, this_val);
        r = JS_Call(ctx, argv[0], this_arg, 3, args);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
        JS_FreeValue(ctx, args[2]);
        if (JS_IsException(r)) return r;
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry k_hdr_proto[] = {
    JS_CFUNC_DEF("append", 2, hdr_append),
    JS_CFUNC_DEF("set", 2, hdr_set),
    JS_CFUNC_DEF("get", 1, hdr_get_fn),
    JS_CFUNC_DEF("has", 1, hdr_has),
    JS_CFUNC_DEF("delete", 1, hdr_delete),
    JS_CFUNC_DEF("getSetCookie", 0, hdr_get_set_cookie),
    JS_CFUNC_DEF("entries", 0, hdr_entries),
    JS_CFUNC_DEF("keys", 0, hdr_keys),
    JS_CFUNC_DEF("values", 0, hdr_values),
    JS_CFUNC_DEF("forEach", 1, hdr_for_each),
};

/* Body extraction helper for Request / Response / fetch / XHR */
static bool webr_extract_body(JSContext *ctx, JSValueConst val,
                              uint8_t **out_buf, size_t *out_len, char **out_ct) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    const uint8_t *raw = NULL;
    size_t raw_len = 0;
    webr_js_usp_t *usp;
    webr_js_formdata_t *fd;

    *out_buf = NULL;
    *out_len = 0;
    if (out_ct) *out_ct = NULL;
    if (JS_IsUndefined(val) || JS_IsNull(val)) return true;

    if (webr_get_buffer_source(ctx, val, &raw, &raw_len)) {
        if (raw_len > 0u) {
            *out_buf = (uint8_t *)malloc(raw_len);
            if (!*out_buf) return false;
            memcpy(*out_buf, raw, raw_len);
            *out_len = raw_len;
        }
        return true;
    }

    usp = (webr_js_usp_t *)JS_GetOpaque(val, jctx->classes[WEBR_CLS_URL_SEARCH_PARAMS]);
    if (usp) {
        webr_sbuf_t sb;
        webr_sbuf_init(&sb, NULL);
        usp_serialize(usp, &sb);
        if (sb.len > 0u) {
            *out_buf = (uint8_t *)malloc(sb.len);
            if (*out_buf) { memcpy(*out_buf, sb.data, sb.len); *out_len = sb.len; }
        }
        webr_sbuf_free(&sb);
        if (out_ct) *out_ct = webr_xstrdup("application/x-www-form-urlencoded;charset=UTF-8");
        return true;
    }

    fd = (webr_js_formdata_t *)JS_GetOpaque(val, jctx->classes[WEBR_CLS_FORM_DATA]);
    if (fd) {
        static const char k_bound[] = "----WebRFormBoundary7MA4YWxkTrZu0gW";
        webr_sbuf_t sb;
        size_t i;
        webr_sbuf_init(&sb, NULL);
        for (i = 0; i < fd->count; i++) {
            webr_sbuf_appendf(&sb, "--%s\r\nContent-Disposition: form-data; name=\"%s\"",
                              k_bound, fd->items[i].name);
            if (fd->items[i].filename) {
                webr_sbuf_appendf(&sb, "; filename=\"%s\"", fd->items[i].filename);
            }
            webr_sbuf_appendf(&sb, "\r\n\r\n%s\r\n", fd->items[i].value);
        }
        webr_sbuf_appendf(&sb, "--%s--\r\n", k_bound);
        if (sb.len > 0u) {
            *out_buf = (uint8_t *)malloc(sb.len);
            if (*out_buf) { memcpy(*out_buf, sb.data, sb.len); *out_len = sb.len; }
        }
        webr_sbuf_free(&sb);
        if (out_ct) {
            webr_sbuf_t ctsb;
            webr_sbuf_init(&ctsb, NULL);
            webr_sbuf_appendf(&ctsb, "multipart/form-data; boundary=%s", k_bound);
            *out_ct = webr_xstrndup(ctsb.data, ctsb.len);
            webr_sbuf_free(&ctsb);
        }
        return true;
    }

    {
        size_t slen = 0;
        const char *s = JS_ToCStringLen(ctx, &slen, val);
        if (!s) return false;
        if (slen > 0u) {
            *out_buf = (uint8_t *)malloc(slen);
            if (!*out_buf) { JS_FreeCString(ctx, s); return false; }
            memcpy(*out_buf, s, slen);
            *out_len = slen;
        }
        JS_FreeCString(ctx, s);
        if (out_ct) *out_ct = webr_xstrdup("text/plain;charset=UTF-8");
        return true;
    }
}

/* Body consumer shared by Request & Response */
static JSValue webr_consume_body_promise(JSContext *ctx, uint8_t *body, size_t body_len,
                                         bool *body_used, int kind) {
    if (*body_used) {
        return webr_make_rejected_promise(ctx,
            webr_make_error_obj(ctx, "TypeError", "Body has already been consumed."));
    }
    *body_used = true;
    if (kind == 0) { /* text() */
        return webr_make_resolved_promise(ctx,
            JS_NewStringLen(ctx, body ? (const char *)body : "", body_len));
    } else if (kind == 1) { /* json() */
        char *zbuf = (char *)malloc(body_len + 1u);
        if (!zbuf) {
            return webr_make_rejected_promise(ctx,
                webr_make_error_obj(ctx, "RangeError", "Out of memory parsing JSON body."));
        }
        if (body && body_len > 0u) {
            memcpy(zbuf, body, body_len);
        }
        zbuf[body_len] = '\0';
        JSValue parsed = JS_ParseJSON(ctx, zbuf, body_len, "<body.json>");
        free(zbuf);
        if (JS_IsException(parsed)) {
            JSValue ex = JS_GetException(ctx);
            return webr_make_rejected_promise(ctx, ex);
        }
        return webr_make_resolved_promise(ctx, parsed);
    } else if (kind == 2) { /* arrayBuffer() */
        return webr_make_resolved_promise(ctx,
            JS_NewArrayBufferCopy(ctx, body ? body : (const uint8_t *)"", body_len));
    } else { /* bytes() */
        return webr_make_resolved_promise(ctx,
            JS_NewUint8ArrayCopy(ctx, body ? body : (const uint8_t *)"", body_len));
    }
}

/* Request class */
typedef struct webr_js_request {
    char    *url;
    char    *method;
    char    *mode;
    char    *credentials;
    char    *redirect;
    JSValue  headers_obj;
    JSValue  signal_obj;
    uint8_t *body;
    size_t   body_len;
    bool     body_used;
} webr_js_request_t;

static void req_finalizer(JSRuntime *rt, JSValue val) {
    webr_js_request_t *r = (webr_js_request_t *)JS_GetOpaque(val, JS_GetClassID(val));
    if (!r) return;
    free(r->url);
    free(r->method);
    free(r->mode);
    free(r->credentials);
    free(r->redirect);
    free(r->body);
    JS_FreeValueRT(rt, r->headers_obj);
    JS_FreeValueRT(rt, r->signal_obj);
    free(r);
}

static void req_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_request_t *r = (webr_js_request_t *)JS_GetOpaque(val, JS_GetClassID(val));
    if (!r) return;
    JS_MarkValue(rt, r->headers_obj, mark_func);
    JS_MarkValue(rt, r->signal_obj, mark_func);
}

static bool req_init_from_args(JSContext *ctx, webr_js_request_t *r,
                               JSValueConst input, JSValueConst init) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_request_t *src = (webr_js_request_t *)JS_GetOpaque(input, jctx->classes[WEBR_CLS_REQUEST]);
    webr_js_headers_t *hdrs = NULL;

    r->headers_obj = hdr_new_obj(jctx, &hdrs);
    r->signal_obj = JS_UNDEFINED;

    if (src) {
        r->url = webr_xstrdup(src->url);
        r->method = webr_xstrdup(src->method);
        r->mode = webr_xstrdup(src->mode);
        r->credentials = webr_xstrdup(src->credentials);
        r->redirect = webr_xstrdup(src->redirect);
        if (hdrs) hdr_fill_from_js(ctx, hdrs, src->headers_obj);
        if (!JS_IsUndefined(src->signal_obj)) r->signal_obj = JS_DupValue(ctx, src->signal_obj);
        if (src->body && src->body_len > 0u) {
            r->body = (uint8_t *)malloc(src->body_len);
            if (r->body) { memcpy(r->body, src->body, src->body_len); r->body_len = src->body_len; }
        }
    } else {
        const char *raw_url = JS_ToCString(ctx, input);
        webr_parsed_url_t pu;
        if (!raw_url) return false;
        memset(&pu, 0, sizeof(pu));
        if (webr_url_parse(raw_url, jctx->current_url, &pu)) {
            r->url = webr_xstrdup(pu.href);
            webr_url_free(&pu);
        } else {
            JS_FreeCString(ctx, raw_url);
            JS_ThrowTypeError(ctx, "Invalid URL");
            return false;
        }
        JS_FreeCString(ctx, raw_url);
        r->method = webr_xstrdup("GET");
        r->mode = webr_xstrdup("cors");
        r->credentials = webr_xstrdup("same-origin");
        r->redirect = webr_xstrdup("follow");
    }

    if (JS_IsObject(init)) {
        JSValue v;
        v = JS_GetProperty(ctx, init, jctx->atoms.method);
        if (!JS_IsUndefined(v)) {
            const char *ms = JS_ToCString(ctx, v);
            if (ms) {
                free(r->method);
                r->method = webr_xstrdup(ms);
                webr_ascii_upper(r->method);
                JS_FreeCString(ctx, ms);
            }
        }
        JS_FreeValue(ctx, v);

        v = JS_GetProperty(ctx, init, jctx->atoms.headers);
        if (!JS_IsUndefined(v) && !JS_IsNull(v) && hdrs) {
            size_t i;
            for (i = 0; i < hdrs->count; i++) { free(hdrs->items[i].key); free(hdrs->items[i].val); }
            hdrs->count = 0;
            hdr_fill_from_js(ctx, hdrs, v);
        }
        JS_FreeValue(ctx, v);

        v = JS_GetPropertyStr(ctx, init, "mode");
        if (!JS_IsUndefined(v)) {
            const char *s = JS_ToCString(ctx, v);
            if (s) { free(r->mode); r->mode = webr_xstrdup(s); JS_FreeCString(ctx, s); }
        }
        JS_FreeValue(ctx, v);

        v = JS_GetPropertyStr(ctx, init, "credentials");
        if (!JS_IsUndefined(v)) {
            const char *s = JS_ToCString(ctx, v);
            if (s) { free(r->credentials); r->credentials = webr_xstrdup(s); JS_FreeCString(ctx, s); }
        }
        JS_FreeValue(ctx, v);

        v = JS_GetPropertyStr(ctx, init, "redirect");
        if (!JS_IsUndefined(v)) {
            const char *s = JS_ToCString(ctx, v);
            if (s) { free(r->redirect); r->redirect = webr_xstrdup(s); JS_FreeCString(ctx, s); }
        }
        JS_FreeValue(ctx, v);

        v = JS_GetProperty(ctx, init, jctx->atoms.signal);
        if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
            JS_FreeValue(ctx, r->signal_obj);
            r->signal_obj = JS_DupValue(ctx, v);
        }
        JS_FreeValue(ctx, v);

        v = JS_GetProperty(ctx, init, jctx->atoms.body);
        if (!JS_IsUndefined(v) && !JS_IsNull(v)) {
            char *ct = NULL;
            free(r->body);
            r->body = NULL;
            r->body_len = 0;
            webr_extract_body(ctx, v, &r->body, &r->body_len, &ct);
            if (ct) {
                if (hdrs && !hdr_has_raw(hdrs, "content-type")) hdr_set_raw(hdrs, "content-type", ct);
                free(ct);
            }
        }
        JS_FreeValue(ctx, v);
    }
    return true;
}

static JSValue req_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue proto, obj;
    webr_js_request_t *r;
    if (argc < 1) return JS_ThrowTypeError(ctx, "Request requires at least 1 argument");
    proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    if (JS_IsException(proto) || !JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = JS_DupValue(ctx, jctx->protos[WEBR_CLS_REQUEST]);
    }
    obj = JS_NewObjectProtoClass(ctx, proto, jctx->classes[WEBR_CLS_REQUEST]);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;
    r = (webr_js_request_t *)calloc(1, sizeof(*r));
    if (!r) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    r->headers_obj = JS_UNDEFINED;
    r->signal_obj = JS_UNDEFINED;
    JS_SetOpaque(obj, r);
    if (!req_init_from_args(ctx, r, argv[0], argc >= 2 ? argv[1] : JS_UNDEFINED)) {
        JS_FreeValue(ctx, obj);
        return JS_EXCEPTION;
    }
    return obj;
}

static JSValue req_prop_get(JSContext *ctx, JSValueConst this_val, int magic) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_request_t *r = (webr_js_request_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_REQUEST]);
    if (!r) return JS_EXCEPTION;
    switch (magic) {
        case 0: return JS_NewString(ctx, r->url ? r->url : "");
        case 1: return JS_NewString(ctx, r->method ? r->method : "GET");
        case 2: return JS_DupValue(ctx, r->headers_obj);
        case 3: return JS_NewString(ctx, r->mode ? r->mode : "cors");
        case 4: return JS_NewString(ctx, r->credentials ? r->credentials : "same-origin");
        case 5: return JS_NewString(ctx, r->redirect ? r->redirect : "follow");
        case 6: return JS_NewBool(ctx, r->body_used);
        case 7: return JS_IsUndefined(r->signal_obj) ? JS_NULL : JS_DupValue(ctx, r->signal_obj);
        default: return JS_UNDEFINED;
    }
}

static JSValue req_body_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_request_t *r = (webr_js_request_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_REQUEST]);
    (void)argc; (void)argv;
    if (!r) return JS_EXCEPTION;
    return webr_consume_body_promise(ctx, r->body, r->body_len, &r->body_used, magic);
}

static JSValue req_clone(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_request_t *r = (webr_js_request_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_REQUEST]);
    JSValue obj;
    webr_js_request_t *nr;
    (void)argc; (void)argv;
    if (!r) return JS_EXCEPTION;
    if (r->body_used) return JS_ThrowTypeError(ctx, "Request body has already been consumed");
    obj = JS_NewObjectProtoClass(ctx, jctx->protos[WEBR_CLS_REQUEST], jctx->classes[WEBR_CLS_REQUEST]);
    if (JS_IsException(obj)) return obj;
    nr = (webr_js_request_t *)calloc(1, sizeof(*nr));
    if (!nr) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    nr->headers_obj = JS_UNDEFINED;
    nr->signal_obj = JS_UNDEFINED;
    JS_SetOpaque(obj, nr);
    req_init_from_args(ctx, nr, this_val, JS_UNDEFINED);
    return obj;
}

static const JSCFunctionListEntry k_req_proto[] = {
    JS_CGETSET_MAGIC_DEF("url", req_prop_get, NULL, 0),
    JS_CGETSET_MAGIC_DEF("method", req_prop_get, NULL, 1),
    JS_CGETSET_MAGIC_DEF("headers", req_prop_get, NULL, 2),
    JS_CGETSET_MAGIC_DEF("mode", req_prop_get, NULL, 3),
    JS_CGETSET_MAGIC_DEF("credentials", req_prop_get, NULL, 4),
    JS_CGETSET_MAGIC_DEF("redirect", req_prop_get, NULL, 5),
    JS_CGETSET_MAGIC_DEF("bodyUsed", req_prop_get, NULL, 6),
    JS_CGETSET_MAGIC_DEF("signal", req_prop_get, NULL, 7),
    JS_CFUNC_MAGIC_DEF("text", 0, req_body_fn, 0),
    JS_CFUNC_MAGIC_DEF("json", 0, req_body_fn, 1),
    JS_CFUNC_MAGIC_DEF("arrayBuffer", 0, req_body_fn, 2),
    JS_CFUNC_MAGIC_DEF("bytes", 0, req_body_fn, 3),
    JS_CFUNC_DEF("clone", 0, req_clone),
};

/* Response class */
typedef struct webr_js_response {
    int32_t  status;
    char    *status_text;
    char    *url;
    char    *type;
    bool     redirected;
    JSValue  headers_obj;
    uint8_t *body;
    size_t   body_len;
    bool     body_used;
} webr_js_response_t;

static void resp_finalizer(JSRuntime *rt, JSValue val) {
    webr_js_response_t *r = (webr_js_response_t *)JS_GetOpaque(val, JS_GetClassID(val));
    if (!r) return;
    free(r->status_text);
    free(r->url);
    free(r->type);
    free(r->body);
    JS_FreeValueRT(rt, r->headers_obj);
    free(r);
}

static void resp_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_response_t *r = (webr_js_response_t *)JS_GetOpaque(val, JS_GetClassID(val));
    if (r) JS_MarkValue(rt, r->headers_obj, mark_func);
}

static JSValue resp_create_native(webr_js_ctx_t *jctx, int32_t status, const char *status_text,
                                  const char *url, const char *type, bool redirected,
                                  const webr_http_header_t *hdrs, size_t hdr_count,
                                  const uint8_t *body, size_t body_len) {
    JSContext *ctx = jctx->ctx;
    JSValue obj = JS_NewObjectProtoClass(ctx, jctx->protos[WEBR_CLS_RESPONSE],
                                         jctx->classes[WEBR_CLS_RESPONSE]);
    webr_js_response_t *r;
    webr_js_headers_t *h = NULL;
    size_t i;

    if (JS_IsException(obj)) return obj;
    r = (webr_js_response_t *)calloc(1, sizeof(*r));
    if (!r) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    r->status = status;
    r->status_text = webr_xstrdup(status_text ? status_text : webr_http_reason_phrase(status));
    r->url = webr_xstrdup(url ? url : "");
    r->type = webr_xstrdup(type ? type : "default");
    r->redirected = redirected;
    r->headers_obj = hdr_new_obj(jctx, &h);
    if (h && hdrs) {
        for (i = 0; i < hdr_count; i++) {
            hdr_append_raw(h, hdrs[i].name, hdrs[i].value);
        }
    }
    if (body && body_len > 0u) {
        r->body = (uint8_t *)malloc(body_len + 1u);
        if (r->body) {
            memcpy(r->body, body, body_len);
            r->body[body_len] = '\0';
            r->body_len = body_len;
        }
    }
    JS_SetOpaque(obj, r);
    return obj;
}

static JSValue resp_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    JSValue obj;
    webr_js_response_t *r;
    webr_js_headers_t *h = NULL;
    char *ct = NULL;

    if (JS_IsException(proto) || !JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = JS_DupValue(ctx, jctx->protos[WEBR_CLS_RESPONSE]);
    }
    obj = JS_NewObjectProtoClass(ctx, proto, jctx->classes[WEBR_CLS_RESPONSE]);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;

    r = (webr_js_response_t *)calloc(1, sizeof(*r));
    if (!r) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    r->status = 200;
    r->type = webr_xstrdup("default");
    r->url = webr_xstrdup("");
    r->headers_obj = hdr_new_obj(jctx, &h);
    JS_SetOpaque(obj, r);

    if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        webr_extract_body(ctx, argv[0], &r->body, &r->body_len, &ct);
    }
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue v = JS_GetProperty(ctx, argv[1], jctx->atoms.status);
        if (!JS_IsUndefined(v)) {
            int32_t sc = 200;
            if (JS_ToInt32(ctx, &sc, v) == 0) r->status = sc;
        }
        JS_FreeValue(ctx, v);
        v = JS_GetPropertyStr(ctx, argv[1], "statusText");
        if (!JS_IsUndefined(v)) {
            const char *st = JS_ToCString(ctx, v);
            if (st) { r->status_text = webr_xstrdup(st); JS_FreeCString(ctx, st); }
        }
        JS_FreeValue(ctx, v);
        v = JS_GetProperty(ctx, argv[1], jctx->atoms.headers);
        if (!JS_IsUndefined(v) && !JS_IsNull(v) && h) hdr_fill_from_js(ctx, h, v);
        JS_FreeValue(ctx, v);
    }
    if (!r->status_text) r->status_text = webr_xstrdup(webr_http_reason_phrase(r->status));
    if (ct) {
        if (h && !hdr_has_raw(h, "content-type")) hdr_set_raw(h, "content-type", ct);
        free(ct);
    }
    return obj;
}

static JSValue resp_prop_get(JSContext *ctx, JSValueConst this_val, int magic) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_response_t *r = (webr_js_response_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_RESPONSE]);
    if (!r) return JS_EXCEPTION;
    switch (magic) {
        case 0: return JS_NewBool(ctx, r->status >= 200 && r->status <= 299);
        case 1: return JS_NewInt32(ctx, r->status);
        case 2: return JS_NewString(ctx, r->status_text ? r->status_text : "");
        case 3: return JS_NewString(ctx, r->url ? r->url : "");
        case 4: return JS_NewString(ctx, r->type ? r->type : "default");
        case 5: return JS_NewBool(ctx, r->redirected);
        case 6: return JS_DupValue(ctx, r->headers_obj);
        case 7: return JS_NewBool(ctx, r->body_used);
        default: return JS_UNDEFINED;
    }
}

static JSValue resp_body_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_response_t *r = (webr_js_response_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_RESPONSE]);
    (void)argc; (void)argv;
    if (!r) return JS_EXCEPTION;
    return webr_consume_body_promise(ctx, r->body, r->body_len, &r->body_used, magic);
}

static JSValue resp_clone(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_response_t *r = (webr_js_response_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_RESPONSE]);
    JSValue out;
    webr_js_response_t *nr;
    webr_js_headers_t *nh = NULL;
    (void)argc; (void)argv;
    if (!r) return JS_EXCEPTION;
    if (r->body_used) return JS_ThrowTypeError(ctx, "Response body has already been consumed");
    out = resp_create_native(jctx, r->status, r->status_text, r->url, r->type,
                             r->redirected, NULL, 0, r->body, r->body_len);
    if (JS_IsException(out)) return out;
    nr = (webr_js_response_t *)JS_GetOpaque(out, jctx->classes[WEBR_CLS_RESPONSE]);
    if (nr) {
        nh = (webr_js_headers_t *)JS_GetOpaque(nr->headers_obj, jctx->classes[WEBR_CLS_HEADERS]);
        if (nh) hdr_fill_from_js(ctx, nh, r->headers_obj);
    }
    return out;
}

static JSValue resp_static_json(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue jstr = JS_JSONStringify(ctx, argc >= 1 ? argv[0] : JS_UNDEFINED, JS_UNDEFINED, JS_UNDEFINED);
    JSValue out;
    webr_js_response_t *nr;
    webr_js_headers_t *h = NULL;
    size_t len = 0;
    const char *s;
    (void)this_val;
    if (JS_IsException(jstr)) return jstr;
    s = JS_ToCStringLen(ctx, &len, jstr);
    if (!s) { JS_FreeValue(ctx, jstr); return JS_ThrowTypeError(ctx, "Value is not JSON serializable"); }
    out = resp_create_native(jctx, 200, "OK", "", "default", false, NULL, 0, (const uint8_t *)s, len);
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, jstr);
    if (JS_IsException(out)) return out;
    nr = (webr_js_response_t *)JS_GetOpaque(out, jctx->classes[WEBR_CLS_RESPONSE]);
    if (nr) {
        h = (webr_js_headers_t *)JS_GetOpaque(nr->headers_obj, jctx->classes[WEBR_CLS_HEADERS]);
        if (argc >= 2 && JS_IsObject(argv[1])) {
            JSValue v = JS_GetProperty(ctx, argv[1], jctx->atoms.status);
            if (!JS_IsUndefined(v)) JS_ToInt32(ctx, &nr->status, v);
            JS_FreeValue(ctx, v);
            v = JS_GetProperty(ctx, argv[1], jctx->atoms.headers);
            if (!JS_IsUndefined(v) && h) hdr_fill_from_js(ctx, h, v);
            JS_FreeValue(ctx, v);
        }
        if (h && !hdr_has_raw(h, "content-type")) hdr_set_raw(h, "content-type", "application/json");
    }
    return out;
}

static JSValue resp_static_error(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    (void)this_val; (void)argc; (void)argv;
    return resp_create_native(jctx, 0, "", "", "error", false, NULL, 0, NULL, 0);
}

static JSValue resp_static_redirect(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    int32_t sc = 302;
    const char *loc;
    webr_http_header_t hdr;
    JSValue out;
    (void)this_val;
    if (argc < 1) return JS_ThrowTypeError(ctx, "Response.redirect requires url");
    loc = JS_ToCString(ctx, argv[0]);
    if (!loc) return JS_EXCEPTION;
    if (argc >= 2 && !JS_IsUndefined(argv[1])) JS_ToInt32(ctx, &sc, argv[1]);
    hdr.name = (char *)"location";
    hdr.value = (char *)loc;
    out = resp_create_native(jctx, sc, NULL, "", "default", false, &hdr, 1, NULL, 0);
    JS_FreeCString(ctx, loc);
    return out;
}

static const JSCFunctionListEntry k_resp_proto[] = {
    JS_CGETSET_MAGIC_DEF("ok", resp_prop_get, NULL, 0),
    JS_CGETSET_MAGIC_DEF("status", resp_prop_get, NULL, 1),
    JS_CGETSET_MAGIC_DEF("statusText", resp_prop_get, NULL, 2),
    JS_CGETSET_MAGIC_DEF("url", resp_prop_get, NULL, 3),
    JS_CGETSET_MAGIC_DEF("type", resp_prop_get, NULL, 4),
    JS_CGETSET_MAGIC_DEF("redirected", resp_prop_get, NULL, 5),
    JS_CGETSET_MAGIC_DEF("headers", resp_prop_get, NULL, 6),
    JS_CGETSET_MAGIC_DEF("bodyUsed", resp_prop_get, NULL, 7),
    JS_CFUNC_MAGIC_DEF("text", 0, resp_body_fn, 0),
    JS_CFUNC_MAGIC_DEF("json", 0, resp_body_fn, 1),
    JS_CFUNC_MAGIC_DEF("arrayBuffer", 0, resp_body_fn, 2),
    JS_CFUNC_MAGIC_DEF("bytes", 0, resp_body_fn, 3),
    JS_CFUNC_DEF("clone", 0, resp_clone),
};

static const JSCFunctionListEntry k_resp_static[] = {
    JS_CFUNC_DEF("json", 1, resp_static_json),
    JS_CFUNC_DEF("error", 0, resp_static_error),
    JS_CFUNC_DEF("redirect", 1, resp_static_redirect),
};

/* CORS validation helper for cross-origin fetch() & XHR */
static bool webr_check_cors(const webr_js_ctx_t *jctx, const webr_http_resp_t *resp,
                            bool include_creds) {
    const char *acao = webr_http_resp_header(resp, "Access-Control-Allow-Origin");
    webr_sbuf_t origin_sb;
    bool allowed = false;
    if (!acao || !acao[0]) return false;

    webr_sbuf_init(&origin_sb, NULL);
    if (!jctx->current_url || !webr_url_extract_origin(jctx->current_url, &origin_sb)) {
        webr_sbuf_append_str(&origin_sb, "null");
    }
    if (include_creds) {
        const char *acac = webr_http_resp_header(resp, "Access-Control-Allow-Credentials");
        if (strcmp(acao, "*") != 0 && strcasecmp(acao, origin_sb.data) == 0 &&
            acac && strcasecmp(acac, "true") == 0) {
            allowed = true;
        }
    } else {
        if (strcmp(acao, "*") == 0 || strcasecmp(acao, origin_sb.data) == 0) {
            allowed = true;
        }
    }
    webr_sbuf_free(&origin_sb);
    return allowed;
}

static void fetch_task_free(webr_js_ctx_t *jctx, webr_js_fetch_task_t *t) {
    JSContext *ctx = jctx->ctx;
    if (!JS_IsUndefined(t->signal_obj)) {
        webr_js_abort_signal_t *sig = (webr_js_abort_signal_t *)JS_GetOpaque(
            t->signal_obj, jctx->classes[WEBR_CLS_ABORT_SIGNAL]);
        if (sig) abort_signal_remove_native_cb(sig, t);
        JS_FreeValue(ctx, t->signal_obj);
    }
    JS_FreeValue(ctx, t->resolve_fn);
    JS_FreeValue(ctx, t->reject_fn);
    JS_FreeValue(ctx, t->owner_obj);
    free(t->req_url);
    free(t);
}

static void fetch_on_abort_native(void *ud) {
    webr_js_fetch_task_t *t = (webr_js_fetch_task_t *)ud;
    webr_js_ctx_t *jctx = t->jctx;
    JSContext *ctx = jctx->ctx;
    JSValue reason = JS_UNDEFINED;
    JSValue r;

    t->cancelled = true;
    webapi_task_unlink(jctx, t);
    if (t->areq) {
        webr_net_async_req_t *ar = t->areq;
        t->areq = NULL;
        webr_net_fetch_cancel(ar);
    }
    if (!JS_IsUndefined(t->signal_obj)) {
        webr_js_abort_signal_t *sig = (webr_js_abort_signal_t *)JS_GetOpaque(
            t->signal_obj, jctx->classes[WEBR_CLS_ABORT_SIGNAL]);
        if (sig) reason = JS_DupValue(ctx, sig->reason);
    }
    if (JS_IsUndefined(reason)) {
        reason = webr_make_error_obj(ctx, "AbortError", "The fetch operation was aborted.");
    }
    r = JS_Call(ctx, t->reject_fn, JS_UNDEFINED, 1, &reason);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, reason);
    fetch_task_free(jctx, t);
}

static void fetch_on_done(webr_status_t status, webr_http_resp_t *resp,
                          const char *err_msg, void *ud) {
    webr_js_fetch_task_t *t = (webr_js_fetch_task_t *)ud;
    webr_js_ctx_t *jctx = t->jctx;
    JSContext *ctx = jctx->ctx;
    JSValue res_obj, call_ret;

    if (t->cancelled) return;
    t->areq = NULL;
    webapi_task_unlink(jctx, t);

    if (status != WEBR_OK || !resp) {
        JSValue err = webr_make_error_obj(ctx, "TypeError",
            err_msg ? err_msg : "NetworkError when attempting to fetch resource.");
        call_ret = JS_Call(ctx, t->reject_fn, JS_UNDEFINED, 1, &err);
        JS_FreeValue(ctx, call_ret);
        JS_FreeValue(ctx, err);
        fetch_task_free(jctx, t);
        webr_js_drain_microtasks(jctx);
        return;
    }

    if (!t->same_origin) {
        if (t->no_cors) {
            res_obj = resp_create_native(jctx, 0, "", "", "opaque", false, NULL, 0, NULL, 0);
        } else if (!webr_check_cors(jctx, resp, t->include_creds)) {
            JSValue err = webr_make_error_obj(ctx, "TypeError",
                "CORS policy: Access-Control-Allow-Origin check failed.");
            call_ret = JS_Call(ctx, t->reject_fn, JS_UNDEFINED, 1, &err);
            JS_FreeValue(ctx, call_ret);
            JS_FreeValue(ctx, err);
            fetch_task_free(jctx, t);
            webr_js_drain_microtasks(jctx);
            return;
        } else {
            res_obj = resp_create_native(jctx, resp->status_code, NULL,
                                         resp->final_url ? resp->final_url : t->req_url,
                                         "cors", resp->redirect_count > 0u,
                                         resp->headers, resp->header_count,
                                         (const uint8_t *)resp->body, resp->body_len);
        }
    } else {
        res_obj = resp_create_native(jctx, resp->status_code, NULL,
                                     resp->final_url ? resp->final_url : t->req_url,
                                     "basic", resp->redirect_count > 0u,
                                     resp->headers, resp->header_count,
                                     (const uint8_t *)resp->body, resp->body_len);
    }

    call_ret = JS_Call(ctx, t->resolve_fn, JS_UNDEFINED, 1, &res_obj);
    JS_FreeValue(ctx, call_ret);
    JS_FreeValue(ctx, res_obj);
    fetch_task_free(jctx, t);
    webr_js_drain_microtasks(jctx);
}

static JSValue webr_js_fetch_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_request_t req_tmp;
    webr_js_headers_t *hdrs;
    webr_js_abort_signal_t *sig = NULL;
    JSValue resolving[2], prom;
    webr_js_fetch_task_t *task;
    webr_http_req_t hreq;
    webr_http_header_t *hdr_arr = NULL;
    size_t hdr_count = 0, i;
    webr_sbuf_t origin_sb;
    bool same_origin;
    (void)this_val;

    if (argc < 1) {
        return webr_make_rejected_promise(ctx,
            webr_make_error_obj(ctx, "TypeError", "fetch requires a resource argument"));
    }
    memset(&req_tmp, 0, sizeof(req_tmp));
    req_tmp.headers_obj = JS_UNDEFINED;
    req_tmp.signal_obj = JS_UNDEFINED;
    if (!req_init_from_args(ctx, &req_tmp, argv[0], argc >= 2 ? argv[1] : JS_UNDEFINED)) {
        JSValue ex = JS_GetException(ctx);
        JS_FreeValue(ctx, req_tmp.headers_obj);
        JS_FreeValue(ctx, req_tmp.signal_obj);
        free(req_tmp.url); free(req_tmp.method); free(req_tmp.mode);
        free(req_tmp.credentials); free(req_tmp.redirect); free(req_tmp.body);
        return webr_make_rejected_promise(ctx, ex);
    }

    if (!JS_IsUndefined(req_tmp.signal_obj)) {
        sig = (webr_js_abort_signal_t *)JS_GetOpaque(req_tmp.signal_obj,
                                                     jctx->classes[WEBR_CLS_ABORT_SIGNAL]);
        if (sig && sig->aborted) {
            JSValue reason = JS_DupValue(ctx, sig->reason);
            JS_FreeValue(ctx, req_tmp.headers_obj);
            JS_FreeValue(ctx, req_tmp.signal_obj);
            free(req_tmp.url); free(req_tmp.method); free(req_tmp.mode);
            free(req_tmp.credentials); free(req_tmp.redirect); free(req_tmp.body);
            return webr_make_rejected_promise(ctx, reason);
        }
    }

    if (!jctx->env.net) {
        JS_FreeValue(ctx, req_tmp.headers_obj);
        JS_FreeValue(ctx, req_tmp.signal_obj);
        free(req_tmp.url); free(req_tmp.method); free(req_tmp.mode);
        free(req_tmp.credentials); free(req_tmp.redirect); free(req_tmp.body);
        return webr_make_rejected_promise(ctx,
            webr_make_error_obj(ctx, "TypeError", "Network transport unavailable"));
    }

    same_origin = (jctx->current_url && req_tmp.url) ?
                  webr_url_same_origin(jctx->current_url, req_tmp.url) : true;
    if (strcmp(req_tmp.mode, "same-origin") == 0 && !same_origin) {
        JS_FreeValue(ctx, req_tmp.headers_obj);
        JS_FreeValue(ctx, req_tmp.signal_obj);
        free(req_tmp.url); free(req_tmp.method); free(req_tmp.mode);
        free(req_tmp.credentials); free(req_tmp.redirect); free(req_tmp.body);
        return webr_make_rejected_promise(ctx,
            webr_make_error_obj(ctx, "TypeError", "Request mode is same-origin but URL is cross-origin"));
    }

    prom = JS_NewPromiseCapability(ctx, resolving);
    if (JS_IsException(prom)) {
        JS_FreeValue(ctx, req_tmp.headers_obj);
        JS_FreeValue(ctx, req_tmp.signal_obj);
        free(req_tmp.url); free(req_tmp.method); free(req_tmp.mode);
        free(req_tmp.credentials); free(req_tmp.redirect); free(req_tmp.body);
        return prom;
    }

    task = (webr_js_fetch_task_t *)calloc(1, sizeof(*task));
    if (!task) {
        JS_FreeValue(ctx, resolving[0]); JS_FreeValue(ctx, resolving[1]); JS_FreeValue(ctx, prom);
        JS_FreeValue(ctx, req_tmp.headers_obj); JS_FreeValue(ctx, req_tmp.signal_obj);
        free(req_tmp.url); free(req_tmp.method); free(req_tmp.mode);
        free(req_tmp.credentials); free(req_tmp.redirect); free(req_tmp.body);
        return JS_ThrowOutOfMemory(ctx);
    }

    task->kind = WEBR_WT_FETCH;
    task->jctx = jctx;
    task->same_origin = same_origin;
    task->no_cors = (strcmp(req_tmp.mode, "no-cors") == 0);
    task->include_creds = (strcmp(req_tmp.credentials, "include") == 0);
    task->req_url = req_tmp.url;
    req_tmp.url = NULL;
    task->resolve_fn = resolving[0];
    task->reject_fn = resolving[1];
    task->owner_obj = JS_UNDEFINED;
    task->signal_obj = req_tmp.signal_obj;
    req_tmp.signal_obj = JS_UNDEFINED;

    hdrs = (webr_js_headers_t *)JS_GetOpaque(req_tmp.headers_obj, jctx->classes[WEBR_CLS_HEADERS]);
    webr_sbuf_init(&origin_sb, NULL);
    if (!same_origin && jctx->current_url && webr_url_extract_origin(jctx->current_url, &origin_sb)) {
        if (hdrs && !hdr_has_raw(hdrs, "origin")) hdr_set_raw(hdrs, "origin", origin_sb.data);
    }
    webr_sbuf_free(&origin_sb);

    if (hdrs && hdrs->count > 0u) {
        hdr_arr = (webr_http_header_t *)calloc(hdrs->count, sizeof(*hdr_arr));
        if (hdr_arr) {
            for (i = 0; i < hdrs->count; i++) {
                hdr_arr[i].name = hdrs->items[i].key;
                hdr_arr[i].value = hdrs->items[i].val;
            }
            hdr_count = hdrs->count;
        }
    }

    memset(&hreq, 0, sizeof(hreq));
    hreq.method = req_tmp.method;
    hreq.url = task->req_url;
    hreq.headers = hdr_arr;
    hreq.header_count = hdr_count;
    hreq.body = req_tmp.body;
    hreq.body_len = req_tmp.body_len;
    hreq.max_resp_bytes = WEBR_NET_MAX_API_BYTES;
    hreq.follow_redirects = (strcmp(req_tmp.redirect, "manual") != 0);
    hreq.is_top_level_nav = false;
    hreq.send_cookies = (strcmp(req_tmp.credentials, "include") == 0 ||
                         (strcmp(req_tmp.credentials, "same-origin") == 0 && same_origin));

    webapi_task_link(jctx, task);
    if (sig) abort_signal_add_native_cb(sig, fetch_on_abort_native, task);

    task->areq = webr_net_fetch_async(jctx->env.net, &hreq, fetch_on_done, task);
    free(hdr_arr);
    JS_FreeValue(ctx, req_tmp.headers_obj);
    free(req_tmp.method); free(req_tmp.mode);
    free(req_tmp.credentials); free(req_tmp.redirect); free(req_tmp.body);

    if (!task->areq) {
        JSValue err = webr_make_error_obj(ctx, "TypeError", "Failed to initiate fetch request");
        JSValue r = JS_Call(ctx, task->reject_fn, JS_UNDEFINED, 1, &err);
        JS_FreeValue(ctx, r);
        JS_FreeValue(ctx, err);
        webapi_task_unlink(jctx, task);
        fetch_task_free(jctx, task);
    }
    return prom;
}

/* ==========================================================================
 * 7. XMLHttpRequest (backed by webr_net_fetch_async / sync)
 * ========================================================================== */
struct webr_js_xhr {
    webr_js_ctx_t        *jctx;
    int32_t               ready_state;
    int32_t               status;
    char                 *status_text;
    char                 *method;
    char                 *url;
    char                 *response_url;
    char                 *response_type;
    bool                  async_flag;
    bool                  with_credentials;
    uint32_t              timeout_ms;
    webr_js_headers_t     req_hdrs;
    webr_js_headers_t     resp_hdrs;
    uint8_t              *resp_body;
    size_t                resp_len;
    JSValue               onreadystatechange;
    JSValue               onload;
    JSValue               onerror;
    JSValue               onabort;
    JSValue               onprogress;
    JSValue               onloadend;
    webr_event_listener_t *listeners;
    webr_js_fetch_task_t  *active_task;
};

static void xhr_clear_kv(webr_js_headers_t *h) {
    size_t i;
    for (i = 0; i < h->count; i++) {
        free(h->items[i].key);
        free(h->items[i].val);
    }
    h->count = 0;
}

static void xhr_fire_event(webr_js_xhr_t *x, JSValueConst xhr_obj, const char *type, JSValueConst handler) {
    JSValue ev = webr_js_new_event(x->jctx, type, false, false, false, true);
    if (!JS_IsException(ev)) {
        webr_local_dispatch_event(x->jctx, xhr_obj, &x->listeners, handler, ev);
        JS_FreeValue(x->jctx->ctx, ev);
    }
}

static void xhr_apply_response(webr_js_xhr_t *x, JSValueConst xhr_obj,
                               webr_status_t st, webr_http_resp_t *resp, bool same_origin) {
    size_t i;
    xhr_clear_kv(&x->resp_hdrs);
    free(x->resp_body); x->resp_body = NULL; x->resp_len = 0;
    free(x->status_text); x->status_text = NULL;
    free(x->response_url); x->response_url = NULL;

    if (st != WEBR_OK || !resp || (!same_origin && !webr_check_cors(x->jctx, resp, x->with_credentials))) {
        x->status = 0;
        x->status_text = webr_xstrdup("");
        x->ready_state = 4;
        xhr_fire_event(x, xhr_obj, "readystatechange", x->onreadystatechange);
        xhr_fire_event(x, xhr_obj, "error", x->onerror);
        xhr_fire_event(x, xhr_obj, "loadend", x->onloadend);
        return;
    }

    x->status = resp->status_code;
    x->status_text = webr_xstrdup(webr_http_reason_phrase(resp->status_code));
    x->response_url = webr_xstrdup(resp->final_url ? resp->final_url : (x->url ? x->url : ""));
    for (i = 0; i < resp->header_count; i++) {
        hdr_append_raw(&x->resp_hdrs, resp->headers[i].name, resp->headers[i].value);
    }
    if (resp->body && resp->body_len > 0u) {
        x->resp_body = (uint8_t *)malloc(resp->body_len);
        if (x->resp_body) {
            memcpy(x->resp_body, resp->body, resp->body_len);
            x->resp_len = resp->body_len;
        }
    }

    x->ready_state = 2;
    xhr_fire_event(x, xhr_obj, "readystatechange", x->onreadystatechange);
    x->ready_state = 3;
    xhr_fire_event(x, xhr_obj, "readystatechange", x->onreadystatechange);
    x->ready_state = 4;
    xhr_fire_event(x, xhr_obj, "readystatechange", x->onreadystatechange);
    xhr_fire_event(x, xhr_obj, "load", x->onload);
    xhr_fire_event(x, xhr_obj, "loadend", x->onloadend);
}

static void xhr_on_done(webr_status_t st, webr_http_resp_t *resp, const char *err_msg, void *ud) {
    webr_js_fetch_task_t *t = (webr_js_fetch_task_t *)ud;
    webr_js_ctx_t *jctx = t->jctx;
    JSValue xhr_obj = t->owner_obj;
    webr_js_xhr_t *x = t->xhr;
    bool same_origin = t->same_origin;
    (void)err_msg;

    if (t->cancelled) return;
    t->areq = NULL;
    t->owner_obj = JS_UNDEFINED;
    if (x && x->active_task == t) x->active_task = NULL;
    webapi_task_unlink(jctx, t);
    fetch_task_free(jctx, t);

    if (x) xhr_apply_response(x, xhr_obj, st, resp, same_origin);
    JS_FreeValue(jctx->ctx, xhr_obj);
    webr_js_drain_microtasks(jctx);
}

static void xhr_finalizer(JSRuntime *rt, JSValue val) {
    webr_js_xhr_t *x = (webr_js_xhr_t *)JS_GetOpaque(val, JS_GetClassID(val));
    if (!x) return;
    if (x->active_task) x->active_task->xhr = NULL;
    free(x->status_text);
    free(x->method);
    free(x->url);
    free(x->response_url);
    free(x->response_type);
    free(x->resp_body);
    xhr_clear_kv(&x->req_hdrs); free(x->req_hdrs.items);
    xhr_clear_kv(&x->resp_hdrs); free(x->resp_hdrs.items);
    JS_FreeValueRT(rt, x->onreadystatechange);
    JS_FreeValueRT(rt, x->onload);
    JS_FreeValueRT(rt, x->onerror);
    JS_FreeValueRT(rt, x->onabort);
    JS_FreeValueRT(rt, x->onprogress);
    JS_FreeValueRT(rt, x->onloadend);
    webr_local_free_listeners_rt(rt, &x->listeners);
    free(x);
}

static void xhr_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_xhr_t *x = (webr_js_xhr_t *)JS_GetOpaque(val, JS_GetClassID(val));
    if (!x) return;
    JS_MarkValue(rt, x->onreadystatechange, mark_func);
    JS_MarkValue(rt, x->onload, mark_func);
    JS_MarkValue(rt, x->onerror, mark_func);
    JS_MarkValue(rt, x->onabort, mark_func);
    JS_MarkValue(rt, x->onprogress, mark_func);
    JS_MarkValue(rt, x->onloadend, mark_func);
    webr_js_mark_listeners(rt, x->listeners, mark_func);
}

static webr_js_xhr_t *xhr_self(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    return (webr_js_xhr_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_XML_HTTP_REQUEST]);
}

static JSValue xhr_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    JSValue obj;
    webr_js_xhr_t *x;
    (void)argc; (void)argv;
    if (JS_IsException(proto) || !JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = JS_DupValue(ctx, jctx->protos[WEBR_CLS_XML_HTTP_REQUEST]);
    }
    obj = JS_NewObjectProtoClass(ctx, proto, jctx->classes[WEBR_CLS_XML_HTTP_REQUEST]);
    JS_FreeValue(ctx, proto);
    if (JS_IsException(obj)) return obj;
    x = (webr_js_xhr_t *)calloc(1, sizeof(*x));
    if (!x) { JS_FreeValue(ctx, obj); return JS_ThrowOutOfMemory(ctx); }
    x->jctx = jctx;
    x->async_flag = true;
    x->response_type = webr_xstrdup("");
    x->status_text = webr_xstrdup("");
    x->onreadystatechange = JS_NULL;
    x->onload = JS_NULL;
    x->onerror = JS_NULL;
    x->onabort = JS_NULL;
    x->onprogress = JS_NULL;
    x->onloadend = JS_NULL;
    JS_SetOpaque(obj, x);
    return obj;
}

static JSValue xhr_open(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_xhr_t *x = xhr_self(ctx, this_val);
    const char *m, *u;
    webr_parsed_url_t pu;
    if (!x) return JS_EXCEPTION;
    if (argc < 2) return JS_ThrowTypeError(ctx, "XMLHttpRequest.open requires method and url");
    m = JS_ToCString(ctx, argv[0]);
    u = JS_ToCString(ctx, argv[1]);
    if (!m || !u) { JS_FreeCString(ctx, m); JS_FreeCString(ctx, u); return JS_EXCEPTION; }

    free(x->method); x->method = webr_xstrdup(m); webr_ascii_upper(x->method);
    free(x->url);
    memset(&pu, 0, sizeof(pu));
    if (webr_url_parse(u, x->jctx->current_url, &pu)) {
        x->url = webr_xstrdup(pu.href);
        webr_url_free(&pu);
    } else {
        x->url = webr_xstrdup(u);
    }
    JS_FreeCString(ctx, m);
    JS_FreeCString(ctx, u);

    if (x->active_task) {
        webr_js_fetch_task_t *t = x->active_task;
        x->active_task = NULL;
        t->cancelled = true;
        webapi_task_unlink(x->jctx, t);
        if (t->areq) {
            webr_net_async_req_t *ar = t->areq;
            t->areq = NULL;
            webr_net_fetch_cancel(ar);
        }
        fetch_task_free(x->jctx, t);
    }
    x->async_flag = (argc >= 3 && !JS_IsUndefined(argv[2])) ? (JS_ToBool(ctx, argv[2]) > 0) : true;
    xhr_clear_kv(&x->req_hdrs);
    xhr_clear_kv(&x->resp_hdrs);
    free(x->resp_body); x->resp_body = NULL; x->resp_len = 0;
    x->status = 0;
    free(x->status_text); x->status_text = webr_xstrdup("");
    x->ready_state = 1;
    xhr_fire_event(x, this_val, "readystatechange", x->onreadystatechange);
    return JS_UNDEFINED;
}

static JSValue xhr_set_req_hdr(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_xhr_t *x = xhr_self(ctx, this_val);
    const char *k, *v;
    if (!x) return JS_EXCEPTION;
    if (x->ready_state != 1) return webr_throw_dom_exc(ctx, "InvalidStateError", "XHR is not in OPENED state");
    if (argc < 2) return JS_ThrowTypeError(ctx, "setRequestHeader requires 2 arguments");
    k = JS_ToCString(ctx, argv[0]);
    v = JS_ToCString(ctx, argv[1]);
    if (k && v) hdr_append_raw(&x->req_hdrs, k, v);
    JS_FreeCString(ctx, k);
    JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}

static JSValue xhr_send(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_xhr_t *x = xhr_self(ctx, this_val);
    webr_js_ctx_t *jctx;
    uint8_t *body = NULL;
    size_t body_len = 0, i;
    char *ct = NULL;
    webr_http_req_t hreq;
    webr_http_header_t *hdr_arr = NULL;
    size_t hdr_count = 0;
    bool same_origin;

    if (!x) return JS_EXCEPTION;
    jctx = x->jctx;
    if (x->ready_state != 1) return webr_throw_dom_exc(ctx, "InvalidStateError", "XHR is not in OPENED state");
    if (!jctx->env.net) {
        xhr_apply_response(x, this_val, WEBR_ERR_NETWORK, NULL, true);
        return JS_UNDEFINED;
    }

    if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        webr_extract_body(ctx, argv[0], &body, &body_len, &ct);
        if (ct && !hdr_has_raw(&x->req_hdrs, "content-type")) {
            hdr_set_raw(&x->req_hdrs, "content-type", ct);
        }
        free(ct);
    }

    same_origin = (jctx->current_url && x->url) ? webr_url_same_origin(jctx->current_url, x->url) : true;
    if (!same_origin && jctx->current_url) {
        webr_sbuf_t osb;
        webr_sbuf_init(&osb, NULL);
        if (webr_url_extract_origin(jctx->current_url, &osb) && !hdr_has_raw(&x->req_hdrs, "origin")) {
            hdr_set_raw(&x->req_hdrs, "origin", osb.data);
        }
        webr_sbuf_free(&osb);
    }

    if (x->req_hdrs.count > 0u) {
        hdr_arr = (webr_http_header_t *)calloc(x->req_hdrs.count, sizeof(*hdr_arr));
        if (hdr_arr) {
            for (i = 0; i < x->req_hdrs.count; i++) {
                hdr_arr[i].name = x->req_hdrs.items[i].key;
                hdr_arr[i].value = x->req_hdrs.items[i].val;
            }
            hdr_count = x->req_hdrs.count;
        }
    }

    memset(&hreq, 0, sizeof(hreq));
    hreq.method = x->method ? x->method : "GET";
    hreq.url = x->url;
    hreq.headers = hdr_arr;
    hreq.header_count = hdr_count;
    hreq.body = body;
    hreq.body_len = body_len;
    hreq.max_resp_bytes = WEBR_NET_MAX_API_BYTES;
    hreq.timeout_ms = x->timeout_ms;
    hreq.follow_redirects = true;
    hreq.is_top_level_nav = false;
    hreq.send_cookies = same_origin || x->with_credentials;

    if (!x->async_flag) {
        webr_http_resp_t resp;
        webr_status_t st;
        memset(&resp, 0, sizeof(resp));
        st = webr_net_fetch_sync(jctx->env.net, &hreq, NULL, NULL, NULL, &resp);
        free(hdr_arr);
        free(body);
        xhr_apply_response(x, this_val, st, &resp, same_origin);
        webr_http_resp_free(&resp);
        return JS_UNDEFINED;
    }

    {
        webr_js_fetch_task_t *task = (webr_js_fetch_task_t *)calloc(1, sizeof(*task));
        if (!task) { free(hdr_arr); free(body); return JS_ThrowOutOfMemory(ctx); }
        task->kind = WEBR_WT_XHR;
        task->jctx = jctx;
        task->same_origin = same_origin;
        task->include_creds = x->with_credentials;
        task->req_url = webr_xstrdup(x->url);
        task->resolve_fn = JS_UNDEFINED;
        task->reject_fn = JS_UNDEFINED;
        task->signal_obj = JS_UNDEFINED;
        task->owner_obj = JS_DupValue(ctx, this_val);
        task->xhr = x;
        x->active_task = task;
        webapi_task_link(jctx, task);

        task->areq = webr_net_fetch_async(jctx->env.net, &hreq, xhr_on_done, task);
        free(hdr_arr);
        free(body);
        if (!task->areq) {
            x->active_task = NULL;
            webapi_task_unlink(jctx, task);
            fetch_task_free(jctx, task);
            xhr_apply_response(x, this_val, WEBR_ERR_NETWORK, NULL, same_origin);
        }
    }
    return JS_UNDEFINED;
}

static JSValue xhr_abort(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_xhr_t *x = xhr_self(ctx, this_val);
    (void)argc; (void)argv;
    if (!x) return JS_EXCEPTION;
    if (x->active_task) {
        webr_js_fetch_task_t *t = x->active_task;
        x->active_task = NULL;
        t->cancelled = true;
        webapi_task_unlink(x->jctx, t);
        if (t->areq) {
            webr_net_async_req_t *ar = t->areq;
            t->areq = NULL;
            webr_net_fetch_cancel(ar);
        }
        fetch_task_free(x->jctx, t);
        x->status = 0;
        x->ready_state = 4;
        xhr_fire_event(x, this_val, "readystatechange", x->onreadystatechange);
        xhr_fire_event(x, this_val, "abort", x->onabort);
        xhr_fire_event(x, this_val, "loadend", x->onloadend);
    }
    x->ready_state = 0;
    return JS_UNDEFINED;
}

static JSValue xhr_get_resp_hdr(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_xhr_t *x = xhr_self(ctx, this_val);
    const char *k;
    char *v;
    JSValue out;
    if (!x) return JS_EXCEPTION;
    if (argc < 1) return JS_NULL;
    k = JS_ToCString(ctx, argv[0]);
    if (!k) return JS_EXCEPTION;
    v = hdr_get_joined(&x->resp_hdrs, k);
    JS_FreeCString(ctx, k);
    if (!v) return JS_NULL;
    out = JS_NewString(ctx, v);
    free(v);
    return out;
}

static JSValue xhr_get_all_resp_hdrs(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_xhr_t *x = xhr_self(ctx, this_val);
    webr_sbuf_t sb;
    size_t i;
    JSValue out;
    (void)argc; (void)argv;
    if (!x) return JS_EXCEPTION;
    webr_sbuf_init(&sb, NULL);
    for (i = 0; i < x->resp_hdrs.count; i++) {
        webr_sbuf_appendf(&sb, "%s: %s\r\n", x->resp_hdrs.items[i].key, x->resp_hdrs.items[i].val);
    }
    out = JS_NewStringLen(ctx, sb.data ? sb.data : "", sb.len);
    webr_sbuf_free(&sb);
    return out;
}

static JSValue xhr_override_mime(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_UNDEFINED;
}

static JSValue xhr_add_el(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_xhr_t *x = xhr_self(ctx, this_val);
    const char *type;
    if (!x) return JS_EXCEPTION;
    if (argc < 2) return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type) return JS_EXCEPTION;
    webr_local_add_listener(ctx, &x->listeners, type, argv[1], argc >= 3 ? argv[2] : JS_UNDEFINED);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}

static JSValue xhr_rem_el(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_xhr_t *x = xhr_self(ctx, this_val);
    const char *type;
    if (!x) return JS_EXCEPTION;
    if (argc < 2) return JS_UNDEFINED;
    type = JS_ToCString(ctx, argv[0]);
    if (!type) return JS_EXCEPTION;
    webr_local_remove_listener(ctx, &x->listeners, type, argv[1], argc >= 3 ? argv[2] : JS_UNDEFINED);
    JS_FreeCString(ctx, type);
    return JS_UNDEFINED;
}

static JSValue xhr_dispatch(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_xhr_t *x = xhr_self(ctx, this_val);
    if (!x || argc < 1) return JS_FALSE;
    return JS_NewBool(ctx, webr_local_dispatch_event(x->jctx, this_val, &x->listeners, JS_NULL, argv[0]));
}

static JSValue xhr_prop_get(JSContext *ctx, JSValueConst this_val, int magic) {
    webr_js_xhr_t *x = xhr_self(ctx, this_val);
    if (!x) return JS_EXCEPTION;
    switch (magic) {
        case 0: return JS_NewInt32(ctx, x->ready_state);
        case 1: return JS_NewInt32(ctx, x->status);
        case 2: return JS_NewString(ctx, x->status_text ? x->status_text : "");
        case 3: return JS_NewString(ctx, x->response_url ? x->response_url : "");
        case 4: return JS_NewStringLen(ctx, x->resp_body ? (const char *)x->resp_body : "", x->resp_len);
        case 5: /* response */
            if (x->response_type && strcmp(x->response_type, "json") == 0) {
                if (!x->resp_body || x->resp_len == 0u) return JS_NULL;
                JSValue p = JS_ParseJSON(ctx, (const char *)x->resp_body, x->resp_len, "<xhr.json>");
                if (JS_IsException(p)) { JSValue ex = JS_GetException(ctx); JS_FreeValue(ctx, ex); return JS_NULL; }
                return p;
            }
            if (x->response_type && strcmp(x->response_type, "arraybuffer") == 0) {
                return JS_NewArrayBufferCopy(ctx, x->resp_body ? x->resp_body : (const uint8_t *)"", x->resp_len);
            }
            return JS_NewStringLen(ctx, x->resp_body ? (const char *)x->resp_body : "", x->resp_len);
        case 6: return JS_NewString(ctx, x->response_type ? x->response_type : "");
        case 7: return JS_NewBool(ctx, x->with_credentials);
        case 8: return JS_NewUint32(ctx, x->timeout_ms);
        case 9:  return JS_DupValue(ctx, x->onreadystatechange);
        case 10: return JS_DupValue(ctx, x->onload);
        case 11: return JS_DupValue(ctx, x->onerror);
        case 12: return JS_DupValue(ctx, x->onabort);
        case 13: return JS_DupValue(ctx, x->onprogress);
        case 14: return JS_DupValue(ctx, x->onloadend);
        default: return JS_UNDEFINED;
    }
}

static JSValue xhr_prop_set(JSContext *ctx, JSValueConst this_val, JSValueConst val, int magic) {
    webr_js_xhr_t *x = xhr_self(ctx, this_val);
    JSValue *slot = NULL;
    if (!x) return JS_EXCEPTION;
    switch (magic) {
        case 6: {
            const char *s = JS_ToCString(ctx, val);
            if (s) { free(x->response_type); x->response_type = webr_xstrdup(s); JS_FreeCString(ctx, s); }
            return JS_UNDEFINED;
        }
        case 7:
            x->with_credentials = JS_ToBool(ctx, val) > 0;
            return JS_UNDEFINED;
        case 8: {
            uint32_t t = 0;
            if (JS_ToUint32(ctx, &t, val) == 0) x->timeout_ms = t;
            return JS_UNDEFINED;
        }
        case 9:  slot = &x->onreadystatechange; break;
        case 10: slot = &x->onload; break;
        case 11: slot = &x->onerror; break;
        case 12: slot = &x->onabort; break;
        case 13: slot = &x->onprogress; break;
        case 14: slot = &x->onloadend; break;
        default: return JS_UNDEFINED;
    }
    JS_FreeValue(ctx, *slot);
    *slot = JS_IsFunction(ctx, val) ? JS_DupValue(ctx, val) : JS_NULL;
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry k_xhr_proto[] = {
    JS_PROP_INT32_DEF("UNSENT", 0, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("OPENED", 1, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("HEADERS_RECEIVED", 2, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("LOADING", 3, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("DONE", 4, JS_PROP_ENUMERABLE),
    JS_CFUNC_DEF("open", 2, xhr_open),
    JS_CFUNC_DEF("setRequestHeader", 2, xhr_set_req_hdr),
    JS_CFUNC_DEF("send", 0, xhr_send),
    JS_CFUNC_DEF("abort", 0, xhr_abort),
    JS_CFUNC_DEF("getResponseHeader", 1, xhr_get_resp_hdr),
    JS_CFUNC_DEF("getAllResponseHeaders", 0, xhr_get_all_resp_hdrs),
    JS_CFUNC_DEF("overrideMimeType", 1, xhr_override_mime),
    JS_CFUNC_DEF("addEventListener", 2, xhr_add_el),
    JS_CFUNC_DEF("removeEventListener", 2, xhr_rem_el),
    JS_CFUNC_DEF("dispatchEvent", 1, xhr_dispatch),
    JS_CGETSET_MAGIC_DEF("readyState", xhr_prop_get, NULL, 0),
    JS_CGETSET_MAGIC_DEF("status", xhr_prop_get, NULL, 1),
    JS_CGETSET_MAGIC_DEF("statusText", xhr_prop_get, NULL, 2),
    JS_CGETSET_MAGIC_DEF("responseURL", xhr_prop_get, NULL, 3),
    JS_CGETSET_MAGIC_DEF("responseText", xhr_prop_get, NULL, 4),
    JS_CGETSET_MAGIC_DEF("response", xhr_prop_get, NULL, 5),
    JS_CGETSET_MAGIC_DEF("responseType", xhr_prop_get, xhr_prop_set, 6),
    JS_CGETSET_MAGIC_DEF("withCredentials", xhr_prop_get, xhr_prop_set, 7),
    JS_CGETSET_MAGIC_DEF("timeout", xhr_prop_get, xhr_prop_set, 8),
    JS_CGETSET_MAGIC_DEF("onreadystatechange", xhr_prop_get, xhr_prop_set, 9),
    JS_CGETSET_MAGIC_DEF("onload", xhr_prop_get, xhr_prop_set, 10),
    JS_CGETSET_MAGIC_DEF("onerror", xhr_prop_get, xhr_prop_set, 11),
    JS_CGETSET_MAGIC_DEF("onabort", xhr_prop_get, xhr_prop_set, 12),
    JS_CGETSET_MAGIC_DEF("onprogress", xhr_prop_get, xhr_prop_set, 13),
    JS_CGETSET_MAGIC_DEF("onloadend", xhr_prop_get, xhr_prop_set, 14),
};

static const JSCFunctionListEntry k_xhr_static[] = {
    JS_PROP_INT32_DEF("UNSENT", 0, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("OPENED", 1, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("HEADERS_RECEIVED", 2, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("LOADING", 3, JS_PROP_ENUMERABLE),
    JS_PROP_INT32_DEF("DONE", 4, JS_PROP_ENUMERABLE),
};

/* ==========================================================================
 * 8. DOMParser (parseFromString -> Lexbor HTML5 cloned into live doc pool)
 * ========================================================================== */
static lxb_dom_node_t *clone_lxb_into_doc(lxb_dom_document_t *dst_doc, lxb_dom_node_t *src) {
    lxb_dom_node_t *dst = NULL;
    lxb_dom_node_t *ch;

    if (!src) return NULL;
    if (src->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        lxb_dom_element_t *sel = lxb_dom_interface_element(src);
        size_t nlen = 0;
        const lxb_char_t *lname = lxb_dom_element_local_name(sel, &nlen);
        lxb_dom_element_t *del = lxb_dom_document_create_element(dst_doc, lname, nlen, NULL);
        lxb_dom_attr_t *attr;
        if (!del) return NULL;
        for (attr = lxb_dom_element_first_attribute(sel); attr;
             attr = lxb_dom_element_next_attribute(attr)) {
            size_t alen = 0, vlen = 0;
            const lxb_char_t *aname = lxb_dom_attr_local_name(attr, &alen);
            const lxb_char_t *aval = lxb_dom_attr_value(attr, &vlen);
            if (aname && alen > 0u) {
                lxb_dom_element_set_attribute(del, aname, alen,
                                              aval ? aval : (const lxb_char_t *)"", vlen);
            }
        }
        dst = lxb_dom_interface_node(del);
    } else if (src->type == LXB_DOM_NODE_TYPE_TEXT) {
        lxb_dom_character_data_t *cd = lxb_dom_interface_character_data(src);
        lxb_dom_text_t *tn = lxb_dom_document_create_text_node(
            dst_doc, cd->data.data ? cd->data.data : (const lxb_char_t *)"", cd->data.length);
        dst = tn ? lxb_dom_interface_node(tn) : NULL;
    } else if (src->type == LXB_DOM_NODE_TYPE_COMMENT) {
        lxb_dom_character_data_t *cd = lxb_dom_interface_character_data(src);
        lxb_dom_comment_t *cn = lxb_dom_document_create_comment(
            dst_doc, cd->data.data ? cd->data.data : (const lxb_char_t *)"", cd->data.length);
        dst = cn ? lxb_dom_interface_node(cn) : NULL;
    } else {
        return NULL;
    }

    if (!dst) return NULL;
    for (ch = src->first_child; ch; ch = ch->next) {
        lxb_dom_node_t *cclone = clone_lxb_into_doc(dst_doc, ch);
        if (cclone) lxb_dom_node_insert_child(dst, cclone);
    }
    return dst;
}

static lxb_dom_node_t *find_child_by_tag(lxb_dom_node_t *parent, lxb_tag_id_t tag) {
    lxb_dom_node_t *c;
    if (!parent) return NULL;
    for (c = parent->first_child; c; c = c->next) {
        if (c->type == LXB_DOM_NODE_TYPE_ELEMENT &&
            lxb_dom_element_tag_id(lxb_dom_interface_element(c)) == tag) {
            return c;
        }
    }
    return NULL;
}

static JSValue parsed_doc_qs(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    JSValue root_v = JS_GetPropertyStr(ctx, this_val, "documentElement");
    JSValue qs_fn = JS_GetPropertyStr(ctx, root_v, "querySelector");
    JSValue r = JS_IsFunction(ctx, qs_fn) ? JS_Call(ctx, qs_fn, root_v, argc, argv) : JS_NULL;
    JS_FreeValue(ctx, qs_fn);
    JS_FreeValue(ctx, root_v);
    return r;
}

static JSValue parsed_doc_qsa(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    JSValue root_v = JS_GetPropertyStr(ctx, this_val, "documentElement");
    JSValue qs_fn = JS_GetPropertyStr(ctx, root_v, "querySelectorAll");
    JSValue r = JS_IsFunction(ctx, qs_fn) ? JS_Call(ctx, qs_fn, root_v, argc, argv) : JS_NewArray(ctx);
    JS_FreeValue(ctx, qs_fn);
    JS_FreeValue(ctx, root_v);
    return r;
}

static JSValue parsed_doc_get_by_id(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue root_v = JS_GetPropertyStr(ctx, this_val, "documentElement");
    lxb_dom_node_t *root = webr_js_unwrap_node(ctx, root_v);
    const char *id_s;
    lxb_dom_node_t *cur;
    JSValue out = JS_NULL;

    JS_FreeValue(ctx, root_v);
    if (!root || argc < 1) return JS_NULL;
    id_s = JS_ToCString(ctx, argv[0]);
    if (!id_s) return JS_EXCEPTION;

    for (cur = root; cur; ) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            webr_str_view_t av = webr_dom_get_attr(lxb_dom_interface_element(cur), "id");
            if (av.ptr && av.len == strlen(id_s) && memcmp(av.ptr, id_s, av.len) == 0) {
                out = webr_js_wrap_node(jctx, cur);
                break;
            }
        }
        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur != root && !cur->next) cur = cur->parent;
            if (cur == root) break;
            cur = cur->next;
        }
    }
    JS_FreeCString(ctx, id_s);
    return out;
}

static JSValue dom_parser_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
    JSValue obj;
    (void)argc; (void)argv;
    if (JS_IsException(proto) || !JS_IsObject(proto)) {
        JS_FreeValue(ctx, proto);
        proto = JS_DupValue(ctx, jctx->protos[WEBR_CLS_DOM_PARSER]);
    }
    obj = JS_NewObjectProtoClass(ctx, proto, jctx->classes[WEBR_CLS_DOM_PARSER]);
    JS_FreeValue(ctx, proto);
    return obj;
}

static JSValue dom_parser_parse(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    const char *html, *mime;
    size_t html_len = 0;
    lxb_html_document_t *pdoc;
    lxb_dom_node_t *src_html, *cloned_html, *head_n, *body_n, *title_n;
    JSValue out;
    (void)this_val;

    if (argc < 2) return JS_ThrowTypeError(ctx, "DOMParser.parseFromString requires 2 arguments");
    html = JS_ToCStringLen(ctx, &html_len, argv[0]);
    if (!html) return JS_EXCEPTION;
    mime = JS_ToCString(ctx, argv[1]);
    if (!mime) { JS_FreeCString(ctx, html); return JS_EXCEPTION; }

    if (strcasecmp(mime, "text/html") != 0 && strcasecmp(mime, "application/xhtml+xml") != 0 &&
        strcasecmp(mime, "text/xml") != 0 && strcasecmp(mime, "application/xml") != 0 &&
        strcasecmp(mime, "image/svg+xml") != 0) {
        JS_FreeCString(ctx, html);
        JS_FreeCString(ctx, mime);
        return JS_ThrowTypeError(ctx, "Unsupported MIME type in DOMParser.parseFromString");
    }
    JS_FreeCString(ctx, mime);

    if (!jctx->env.doc || !jctx->env.doc->lxb_doc) {
        JS_FreeCString(ctx, html);
        return JS_ThrowInternalError(ctx, "Document unavailable");
    }

    pdoc = lxb_html_document_create();
    if (!pdoc) { JS_FreeCString(ctx, html); return JS_ThrowOutOfMemory(ctx); }
    lxb_html_document_parse(pdoc, (const lxb_char_t *)html, html_len);
    JS_FreeCString(ctx, html);

    src_html = lxb_dom_interface_node(pdoc->dom_document.element);
    cloned_html = clone_lxb_into_doc(&jctx->env.doc->lxb_doc->dom_document, src_html);
    lxb_html_document_destroy(pdoc);
    if (!cloned_html) return JS_ThrowOutOfMemory(ctx);

    webr_doc_index_subtree(jctx->env.doc, cloned_html, false);
    head_n = find_child_by_tag(cloned_html, LXB_TAG_HEAD);
    body_n = find_child_by_tag(cloned_html, LXB_TAG_BODY);
    title_n = find_child_by_tag(head_n, LXB_TAG_TITLE);

    out = JS_NewObject(ctx);
    JS_DefinePropertyValueStr(ctx, out, "nodeType", JS_NewInt32(ctx, 9), JS_PROP_ENUMERABLE | JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, out, "nodeName", JS_NewString(ctx, "#document"), JS_PROP_ENUMERABLE | JS_PROP_CONFIGURABLE);
    JS_DefinePropertyValueStr(ctx, out, "documentElement", webr_js_wrap_node(jctx, cloned_html), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, out, "head", head_n ? webr_js_wrap_node(jctx, head_n) : JS_NULL, JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, out, "body", body_n ? webr_js_wrap_node(jctx, body_n) : JS_NULL, JS_PROP_C_W_E);
    if (title_n) {
        size_t tlen = 0;
        lxb_char_t *tc = lxb_dom_node_text_content(title_n, &tlen);
        JS_DefinePropertyValueStr(ctx, out, "title",
                                  JS_NewStringLen(ctx, tc ? (const char *)tc : "", tlen),
                                  JS_PROP_C_W_E);
        if (tc) lxb_dom_document_destroy_text(title_n->owner_document, tc);
    } else {
        JS_DefinePropertyValueStr(ctx, out, "title", JS_NewString(ctx, ""), JS_PROP_C_W_E);
    }
    JS_DefinePropertyValueStr(ctx, out, "querySelector",
                              JS_NewCFunction(ctx, parsed_doc_qs, "querySelector", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, out, "querySelectorAll",
                              JS_NewCFunction(ctx, parsed_doc_qsa, "querySelectorAll", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, out, "getElementById",
                              JS_NewCFunction(ctx, parsed_doc_get_by_id, "getElementById", 1), JS_PROP_C_W_E);
    return out;
}

static const JSCFunctionListEntry k_dom_parser_proto[] = {
    JS_CFUNC_DEF("parseFromString", 2, dom_parser_parse),
};

/* ==========================================================================
 * 9. localStorage & sessionStorage (origin-partitioned via webr_storage_t)
 * ========================================================================== */
typedef struct webr_js_storage {
    webr_js_ctx_t *jctx;
    bool           is_session;
} webr_js_storage_t;

static void storage_finalizer(JSRuntime *rt, JSValue val) {
    webr_js_storage_t *st = (webr_js_storage_t *)JS_GetOpaque(val, JS_GetClassID(val));
    (void)rt;
    free(st);
}

static webr_storage_t *storage_resolve(JSContext *ctx, JSValueConst this_val, webr_sbuf_t *out_origin) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_js_storage_t *st = (webr_js_storage_t *)JS_GetOpaque2(
        ctx, this_val, jctx->classes[WEBR_CLS_STORAGE]);
    if (!st) return NULL;
    webr_sbuf_init(out_origin, NULL);
    if (!jctx->current_url || !webr_url_extract_origin(jctx->current_url, out_origin)) {
        webr_sbuf_append_str(out_origin, "null");
    }
    return st->is_session ? jctx->env.session_storage : jctx->env.local_storage;
}

static JSValue storage_get_item(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_sbuf_t origin;
    webr_storage_t *store = storage_resolve(ctx, this_val, &origin);
    const char *k;
    webr_str_view_t v;
    JSValue out = JS_NULL;
    if (!store) { webr_sbuf_free(&origin); return JS_NULL; }
    if (argc < 1) { webr_sbuf_free(&origin); return JS_NULL; }
    k = JS_ToCString(ctx, argv[0]);
    if (!k) { webr_sbuf_free(&origin); return JS_EXCEPTION; }
    if (webr_storage_get(store, origin.data, k, &v)) {
        out = JS_NewStringLen(ctx, v.ptr ? v.ptr : "", v.len);
    }
    JS_FreeCString(ctx, k);
    webr_sbuf_free(&origin);
    return out;
}

static JSValue storage_set_item(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_sbuf_t origin;
    webr_storage_t *store = storage_resolve(ctx, this_val, &origin);
    const char *k, *v;
    size_t vlen = 0;
    webr_status_t rc;
    if (!store) { webr_sbuf_free(&origin); return JS_UNDEFINED; }
    if (argc < 2) { webr_sbuf_free(&origin); return JS_ThrowTypeError(ctx, "setItem requires 2 arguments"); }
    k = JS_ToCString(ctx, argv[0]);
    v = JS_ToCStringLen(ctx, &vlen, argv[1]);
    if (!k || !v) {
        JS_FreeCString(ctx, k); JS_FreeCString(ctx, v);
        webr_sbuf_free(&origin);
        return JS_EXCEPTION;
    }
    rc = webr_storage_set(store, origin.data, k, v, vlen);
    JS_FreeCString(ctx, k);
    JS_FreeCString(ctx, v);
    webr_sbuf_free(&origin);
    if (rc == WEBR_ERR_RESOURCE_LIMIT || rc == WEBR_ERR_OOM) {
        return webr_throw_dom_exc(ctx, "QuotaExceededError", "Storage quota exceeded");
    }
    return JS_UNDEFINED;
}

static JSValue storage_remove_item(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_sbuf_t origin;
    webr_storage_t *store = storage_resolve(ctx, this_val, &origin);
    const char *k;
    if (!store || argc < 1) { webr_sbuf_free(&origin); return JS_UNDEFINED; }
    k = JS_ToCString(ctx, argv[0]);
    if (!k) { webr_sbuf_free(&origin); return JS_EXCEPTION; }
    webr_storage_remove(store, origin.data, k);
    JS_FreeCString(ctx, k);
    webr_sbuf_free(&origin);
    return JS_UNDEFINED;
}

static JSValue storage_clear(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_sbuf_t origin;
    webr_storage_t *store = storage_resolve(ctx, this_val, &origin);
    (void)argc; (void)argv;
    if (store) webr_storage_clear_origin(store, origin.data);
    webr_sbuf_free(&origin);
    return JS_UNDEFINED;
}

static JSValue storage_key(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_sbuf_t origin;
    webr_storage_t *store = storage_resolve(ctx, this_val, &origin);
    uint32_t idx = 0;
    webr_buf_t json_buf = { NULL, 0 };
    JSValue parsed, out = JS_NULL;

    if (!store || argc < 1 || JS_ToUint32(ctx, &idx, argv[0]) < 0) {
        webr_sbuf_free(&origin);
        return JS_NULL;
    }
    if (webr_storage_export_json(store, &json_buf) == WEBR_OK && json_buf.data) {
        parsed = JS_ParseJSON(ctx, json_buf.data, json_buf.len, "<storage>");
        if (!JS_IsException(parsed) && JS_IsObject(parsed)) {
            JSValue bucket = JS_GetPropertyStr(ctx, parsed, origin.data);
            if (JS_IsObject(bucket)) {
                JSPropertyEnum *tab = NULL;
                uint32_t count = 0;
                if (JS_GetOwnPropertyNames(ctx, &tab, &count, bucket,
                                           JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                    if (idx < count) out = JS_AtomToString(ctx, tab[idx].atom);
                    JS_FreePropertyEnum(ctx, tab, count);
                }
            }
            JS_FreeValue(ctx, bucket);
        }
        JS_FreeValue(ctx, parsed);
        webr_buf_free(&json_buf);
    }
    webr_sbuf_free(&origin);
    return out;
}

static JSValue storage_length_get(JSContext *ctx, JSValueConst this_val) {
    webr_sbuf_t origin;
    webr_storage_t *store = storage_resolve(ctx, this_val, &origin);
    size_t cnt = store ? webr_storage_origin_count(store, origin.data) : 0u;
    webr_sbuf_free(&origin);
    return JS_NewUint32(ctx, (uint32_t)cnt);
}

static JSValue storage_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    (void)new_target; (void)argc; (void)argv;
    return JS_ThrowTypeError(ctx, "Illegal constructor");
}

static const JSCFunctionListEntry k_storage_proto[] = {
    JS_CFUNC_DEF("getItem", 1, storage_get_item),
    JS_CFUNC_DEF("setItem", 2, storage_set_item),
    JS_CFUNC_DEF("removeItem", 1, storage_remove_item),
    JS_CFUNC_DEF("clear", 0, storage_clear),
    JS_CFUNC_DEF("key", 1, storage_key),
    JS_CGETSET_DEF("length", storage_length_get, NULL),
};

/* ==========================================================================
 * 10. document.cookie (strictly hides & protects HttpOnly)
 * ========================================================================== */
static JSValue doc_cookie_get(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_sbuf_t sb;
    JSValue out;
    (void)this_val; (void)argc; (void)argv;
    if (!jctx || !jctx->env.cookies || !jctx->current_url) return JS_NewString(ctx, "");
    webr_sbuf_init(&sb, NULL);
    webr_cookie_jar_build_header(jctx->env.cookies, jctx->current_url,
                                 true /* for_js: hides HttpOnly */,
                                 true /* is_same_site */,
                                 true /* is_top_level_nav */, &sb);
    out = JS_NewStringLen(ctx, sb.data ? sb.data : "", sb.len);
    webr_sbuf_free(&sb);
    return out;
}

static JSValue doc_cookie_set(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    size_t len = 0;
    const char *s;
    (void)this_val;
    if (!jctx || !jctx->env.cookies || !jctx->current_url || argc < 1) return JS_UNDEFINED;
    s = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!s) return JS_EXCEPTION;
    webr_cookie_jar_set(jctx->env.cookies, jctx->current_url, s, len, true /* from_js */);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

/* ==========================================================================
 * 11. Location & History (nav_intent, HashChangeEvent, PopStateEvent)
 * ========================================================================== */
static void loc_dispatch_hashchange(webr_js_ctx_t *jctx, const char *old_url, const char *new_url) {
    JSContext *ctx = jctx->ctx;
    JSValue ev = webr_js_new_event(jctx, "hashchange", false, false, false, true);
    if (JS_IsException(ev)) return;
    JS_DefinePropertyValueStr(ctx, ev, "oldURL", JS_NewString(ctx, old_url ? old_url : ""), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, ev, "newURL", JS_NewString(ctx, new_url ? new_url : ""), JS_PROP_C_W_E);
    webr_js_dispatch_event_on_window(jctx, ev, NULL);
    JS_FreeValue(ctx, ev);
}

static void loc_navigate(webr_js_ctx_t *jctx, const char *raw_url, bool replace) {
    webr_parsed_url_t cur_u, new_u;
    bool cur_ok, new_ok;
    const char *target_href;

    if (!raw_url) return;
    memset(&cur_u, 0, sizeof(cur_u));
    memset(&new_u, 0, sizeof(new_u));
    cur_ok = jctx->current_url && webr_url_parse(jctx->current_url, NULL, &cur_u);
    new_ok = webr_url_parse(raw_url, jctx->current_url, &new_u);
    target_href = new_ok ? new_u.href : raw_url;

    /* Same-document hash-only navigation? */
    if (cur_ok && new_ok &&
        strcmp(cur_u.scheme, new_u.scheme) == 0 &&
        strcmp(cur_u.host, new_u.host) == 0 &&
        cur_u.port == new_u.port &&
        strcmp(cur_u.path ? cur_u.path : "/", new_u.path ? new_u.path : "/") == 0 &&
        strcmp(cur_u.query ? cur_u.query : "", new_u.query ? new_u.query : "") == 0) {
        const char *old_f = cur_u.fragment ? cur_u.fragment : "";
        const char *new_f = new_u.fragment ? new_u.fragment : "";
        if (strcmp(old_f, new_f) != 0) {
            char *old_url = webr_xstrdup(jctx->current_url);
            free(jctx->current_url);
            jctx->current_url = webr_xstrdup(new_u.href);
            webr_js_notify_url_change(jctx, jctx->current_url);
            loc_dispatch_hashchange(jctx, old_url, jctx->current_url);
            free(old_url);
        }
        webr_url_free(&cur_u);
        webr_url_free(&new_u);
        return;
    }

    webr_js_nav_intent_free(&jctx->nav_intent);
    jctx->nav_intent.pending = true;
    jctx->nav_intent.replace = replace;
    jctx->nav_intent.url = webr_xstrdup(target_href);
    jctx->nav_intent.method = webr_xstrdup("GET");

    webr_url_free(&cur_u);
    webr_url_free(&new_u);
}

static JSValue loc_prop_get(JSContext *ctx, JSValueConst this_val, int magic) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_parsed_url_t u;
    webr_sbuf_t sb;
    JSValue out;
    bool ok;
    (void)this_val;

    if (!jctx->current_url) return JS_NewString(ctx, magic == URL_PROP_HREF ? "about:blank" : "");
    if (magic == URL_PROP_HREF) return JS_NewString(ctx, jctx->current_url);

    memset(&u, 0, sizeof(u));
    ok = webr_url_parse(jctx->current_url, NULL, &u);
    if (!ok) return JS_NewString(ctx, "");

    webr_sbuf_init(&sb, NULL);
    switch (magic) {
        case URL_PROP_ORIGIN:
            if (!webr_url_extract_origin(u.href, &sb)) webr_sbuf_append_str(&sb, "null");
            break;
        case URL_PROP_PROTOCOL:
            webr_sbuf_appendf(&sb, "%s:", u.scheme);
            break;
        case URL_PROP_HOST:
            webr_sbuf_append_str(&sb, u.host);
            if (u.has_explicit_port) webr_sbuf_appendf(&sb, ":%u", (unsigned int)u.port);
            break;
        case URL_PROP_HOSTNAME:
            webr_sbuf_append_str(&sb, u.host);
            break;
        case URL_PROP_PORT:
            if (u.has_explicit_port) webr_sbuf_appendf(&sb, "%u", (unsigned int)u.port);
            break;
        case URL_PROP_PATHNAME:
            webr_sbuf_append_str(&sb, u.path ? u.path : "/");
            break;
        case URL_PROP_SEARCH:
            if (u.query && u.query[0]) webr_sbuf_appendf(&sb, "?%s", u.query);
            break;
        case URL_PROP_HASH:
            if (u.fragment && u.fragment[0]) webr_sbuf_appendf(&sb, "#%s", u.fragment);
            break;
        default:
            break;
    }
    out = JS_NewStringLen(ctx, sb.data ? sb.data : "", sb.len);
    webr_sbuf_free(&sb);
    webr_url_free(&u);
    return out;
}

static JSValue loc_prop_set(JSContext *ctx, JSValueConst this_val, JSValueConst val, int magic) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    const char *s = JS_ToCString(ctx, val);
    webr_js_url_t tmp;
    (void)this_val;
    if (!s) return JS_EXCEPTION;

    if (magic == URL_PROP_HREF) {
        loc_navigate(jctx, s, false);
        JS_FreeCString(ctx, s);
        return JS_UNDEFINED;
    }

    memset(&tmp, 0, sizeof(tmp));
    tmp.search_params = JS_UNDEFINED;
    if (!jctx->current_url || !webr_url_parse(jctx->current_url, NULL, &tmp.parsed)) {
        JS_FreeCString(ctx, s);
        return JS_UNDEFINED;
    }

    if (magic == URL_PROP_HASH) {
        const char *f = (s[0] == '#') ? (s + 1) : s;
        const char *old_f = tmp.parsed.fragment ? tmp.parsed.fragment : "";
        if (strcmp(old_f, f) != 0) {
            char *old_url = webr_xstrdup(jctx->current_url);
            free(tmp.parsed.fragment);
            tmp.parsed.fragment = f[0] ? webr_xstrdup(f) : NULL;
            url_rebuild_href(&tmp);
            free(jctx->current_url);
            jctx->current_url = webr_xstrdup(tmp.parsed.href);
            webr_js_notify_url_change(jctx, jctx->current_url);
            loc_dispatch_hashchange(jctx, old_url, jctx->current_url);
            free(old_url);
        }
        webr_url_free(&tmp.parsed);
        JS_FreeCString(ctx, s);
        return JS_UNDEFINED;
    }

    /* Mutate component and trigger navigation intent */
    if (magic == URL_PROP_PROTOCOL) {
        size_t len = strlen(s);
        if (len > 0u && s[len - 1u] == ':') len--;
        if (len > 0u && len < sizeof(tmp.parsed.scheme)) {
            memcpy(tmp.parsed.scheme, s, len);
            tmp.parsed.scheme[len] = '\0';
            webr_ascii_lower(tmp.parsed.scheme);
        }
    } else if (magic == URL_PROP_HOST) {
        const char *colon = strrchr(s, ':');
        if (colon && colon[1]) {
            size_t hlen = (size_t)(colon - s);
            long p = strtol(colon + 1, NULL, 10);
            if (hlen < sizeof(tmp.parsed.host) && p > 0 && p <= 65535) {
                memcpy(tmp.parsed.host, s, hlen);
                tmp.parsed.host[hlen] = '\0';
                tmp.parsed.port = (uint16_t)p;
                tmp.parsed.has_explicit_port = true;
            }
        } else if (strlen(s) < sizeof(tmp.parsed.host)) {
            strcpy(tmp.parsed.host, s);
            tmp.parsed.has_explicit_port = false;
        }
    } else if (magic == URL_PROP_HOSTNAME) {
        if (strlen(s) < sizeof(tmp.parsed.host)) strcpy(tmp.parsed.host, s);
    } else if (magic == URL_PROP_PORT) {
        if (!s[0]) {
            tmp.parsed.has_explicit_port = false;
        } else {
            long p = strtol(s, NULL, 10);
            if (p > 0 && p <= 65535) { tmp.parsed.port = (uint16_t)p; tmp.parsed.has_explicit_port = true; }
        }
    } else if (magic == URL_PROP_PATHNAME) {
        free(tmp.parsed.path);
        tmp.parsed.path = (s[0] == '/') ? webr_xstrdup(s) : NULL;
        if (!tmp.parsed.path) {
            webr_sbuf_t sb;
            webr_sbuf_init(&sb, NULL);
            webr_sbuf_appendf(&sb, "/%s", s);
            tmp.parsed.path = webr_xstrndup(sb.data ? sb.data : "/", sb.len);
            webr_sbuf_free(&sb);
        }
    } else if (magic == URL_PROP_SEARCH) {
        const char *q = (s[0] == '?') ? (s + 1) : s;
        free(tmp.parsed.query);
        tmp.parsed.query = q[0] ? webr_xstrdup(q) : NULL;
    }

    url_rebuild_href(&tmp);
    loc_navigate(jctx, tmp.parsed.href, false);
    webr_url_free(&tmp.parsed);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

static JSValue loc_assign(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    const char *s;
    (void)this_val;
    if (argc < 1) return JS_ThrowTypeError(ctx, "location.assign requires a URL");
    s = JS_ToCString(ctx, argv[0]);
    if (!s) return JS_EXCEPTION;
    loc_navigate(jctx, s, false);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

static JSValue loc_replace(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    const char *s;
    (void)this_val;
    if (argc < 1) return JS_ThrowTypeError(ctx, "location.replace requires a URL");
    s = JS_ToCString(ctx, argv[0]);
    if (!s) return JS_EXCEPTION;
    loc_navigate(jctx, s, true);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

static JSValue loc_reload(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    (void)this_val; (void)argc; (void)argv;
    if (jctx->current_url) {
        webr_js_nav_intent_free(&jctx->nav_intent);
        jctx->nav_intent.pending = true;
        jctx->nav_intent.replace = true;
        jctx->nav_intent.url = webr_xstrdup(jctx->current_url);
        jctx->nav_intent.method = webr_xstrdup("GET");
    }
    return JS_UNDEFINED;
}

static JSValue loc_to_string(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    return loc_prop_get(ctx, this_val, URL_PROP_HREF);
}

static JSValue global_location_get(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    (void)this_val; (void)argc; (void)argv;
    return JS_DupValue(ctx, jctx->location_obj);
}

static JSValue global_location_set(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    const char *s;
    (void)this_val;
    if (argc < 1) return JS_UNDEFINED;
    s = JS_ToCString(ctx, argv[0]);
    if (!s) return JS_EXCEPTION;
    loc_navigate(jctx, s, false);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry k_loc_proto[] = {
    JS_CGETSET_MAGIC_DEF("href", loc_prop_get, loc_prop_set, URL_PROP_HREF),
    JS_CGETSET_MAGIC_DEF("origin", loc_prop_get, NULL, URL_PROP_ORIGIN),
    JS_CGETSET_MAGIC_DEF("protocol", loc_prop_get, loc_prop_set, URL_PROP_PROTOCOL),
    JS_CGETSET_MAGIC_DEF("host", loc_prop_get, loc_prop_set, URL_PROP_HOST),
    JS_CGETSET_MAGIC_DEF("hostname", loc_prop_get, loc_prop_set, URL_PROP_HOSTNAME),
    JS_CGETSET_MAGIC_DEF("port", loc_prop_get, loc_prop_set, URL_PROP_PORT),
    JS_CGETSET_MAGIC_DEF("pathname", loc_prop_get, loc_prop_set, URL_PROP_PATHNAME),
    JS_CGETSET_MAGIC_DEF("search", loc_prop_get, loc_prop_set, URL_PROP_SEARCH),
    JS_CGETSET_MAGIC_DEF("hash", loc_prop_get, loc_prop_set, URL_PROP_HASH),
    JS_CFUNC_DEF("assign", 1, loc_assign),
    JS_CFUNC_DEF("replace", 1, loc_replace),
    JS_CFUNC_DEF("reload", 0, loc_reload),
    JS_CFUNC_DEF("toString", 0, loc_to_string),
};

/* History */
typedef struct webr_hist_entry {
    char   *url;
    JSValue state;
} webr_hist_entry_t;

typedef struct webr_js_history {
    webr_js_ctx_t    *jctx;
    webr_hist_entry_t *entries;
    size_t            count;
    size_t            cap;
    size_t            cur_idx;
    char             *scroll_restoration;
} webr_js_history_t;

static void hist_finalizer(JSRuntime *rt, JSValue val) {
    webr_js_history_t *h = (webr_js_history_t *)JS_GetOpaque(val, JS_GetClassID(val));
    size_t i;
    if (!h) return;
    for (i = 0; i < h->count; i++) {
        free(h->entries[i].url);
        JS_FreeValueRT(rt, h->entries[i].state);
    }
    free(h->entries);
    free(h->scroll_restoration);
    free(h);
}

static void hist_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_history_t *h = (webr_js_history_t *)JS_GetOpaque(val, JS_GetClassID(val));
    size_t i;
    if (!h) return;
    for (i = 0; i < h->count; i++) {
        JS_MarkValue(rt, h->entries[i].state, mark_func);
    }
}

static webr_js_history_t *hist_self(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    return (webr_js_history_t *)JS_GetOpaque2(ctx, this_val, jctx->classes[WEBR_CLS_HISTORY]);
}

static JSValue hist_length_get(JSContext *ctx, JSValueConst this_val) {
    webr_js_history_t *h = hist_self(ctx, this_val);
    if (!h) return JS_EXCEPTION;
    return JS_NewInt32(ctx, h->jctx->history_len);
}

static JSValue hist_state_get(JSContext *ctx, JSValueConst this_val) {
    webr_js_history_t *h = hist_self(ctx, this_val);
    if (!h) return JS_EXCEPTION;
    return JS_DupValue(ctx, h->jctx->history_state);
}

static JSValue hist_sr_get(JSContext *ctx, JSValueConst this_val) {
    webr_js_history_t *h = hist_self(ctx, this_val);
    if (!h) return JS_EXCEPTION;
    return JS_NewString(ctx, h->scroll_restoration ? h->scroll_restoration : "auto");
}

static JSValue hist_sr_set(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_history_t *h = hist_self(ctx, this_val);
    const char *s;
    if (!h) return JS_EXCEPTION;
    s = JS_ToCString(ctx, val);
    if (s) {
        if (strcmp(s, "auto") == 0 || strcmp(s, "manual") == 0) {
            free(h->scroll_restoration);
            h->scroll_restoration = webr_xstrdup(s);
        }
        JS_FreeCString(ctx, s);
    }
    return JS_UNDEFINED;
}

static JSValue hist_mutate_state(JSContext *ctx, JSValueConst this_val,
                                 int argc, JSValueConst *argv, bool is_push) {
    webr_js_history_t *h = hist_self(ctx, this_val);
    webr_js_ctx_t *jctx;
    char *new_url = NULL;
    JSValue new_state;

    if (!h) return JS_EXCEPTION;
    jctx = h->jctx;
    new_state = (argc >= 1 && !JS_IsUndefined(argv[0])) ? JS_DupValue(ctx, argv[0]) : JS_NULL;

    if (argc >= 3 && !JS_IsUndefined(argv[2]) && !JS_IsNull(argv[2])) {
        const char *u_s = JS_ToCString(ctx, argv[2]);
        webr_parsed_url_t pu;
        if (!u_s) { JS_FreeValue(ctx, new_state); return JS_EXCEPTION; }
        memset(&pu, 0, sizeof(pu));
        if (webr_url_parse(u_s, jctx->current_url, &pu)) {
            if (jctx->current_url && !webr_url_same_origin(jctx->current_url, pu.href)) {
                webr_url_free(&pu);
                JS_FreeCString(ctx, u_s);
                JS_FreeValue(ctx, new_state);
                return webr_throw_dom_exc(ctx, "SecurityError",
                    "history state URL must be same-origin");
            }
            new_url = webr_xstrdup(pu.href);
            webr_url_free(&pu);
        } else {
            new_url = webr_xstrdup(u_s);
        }
        JS_FreeCString(ctx, u_s);
    } else {
        new_url = webr_xstrdup(jctx->current_url ? jctx->current_url : "about:blank");
    }

    if (is_push) {
        size_t i;
        for (i = h->cur_idx + 1u; i < h->count; i++) {
            free(h->entries[i].url);
            JS_FreeValue(ctx, h->entries[i].state);
        }
        h->count = (h->count > 0u) ? (h->cur_idx + 1u) : 0u;
        if (h->count == h->cap) {
            size_t nc = h->cap ? h->cap * 2u : 8u;
            webr_hist_entry_t *nb = (webr_hist_entry_t *)realloc(h->entries, nc * sizeof(*nb));
            if (!nb) { free(new_url); JS_FreeValue(ctx, new_state); return JS_ThrowOutOfMemory(ctx); }
            h->entries = nb;
            h->cap = nc;
        }
        h->entries[h->count].url = webr_xstrdup(new_url);
        h->entries[h->count].state = JS_DupValue(ctx, new_state);
        h->cur_idx = h->count;
        h->count++;
    } else if (h->count > 0u) {
        free(h->entries[h->cur_idx].url);
        JS_FreeValue(ctx, h->entries[h->cur_idx].state);
        h->entries[h->cur_idx].url = webr_xstrdup(new_url);
        h->entries[h->cur_idx].state = JS_DupValue(ctx, new_state);
    }

    free(jctx->current_url);
    jctx->current_url = new_url;
    JS_FreeValue(ctx, jctx->history_state);
    jctx->history_state = new_state;
    jctx->history_len = (int32_t)h->count;
    webr_js_notify_url_change(jctx, jctx->current_url);
    return JS_UNDEFINED;
}

static JSValue hist_push_state(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    return hist_mutate_state(ctx, this_val, argc, argv, true);
}

static JSValue hist_replace_state(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    return hist_mutate_state(ctx, this_val, argc, argv, false);
}

static JSValue hist_go_delta(JSContext *ctx, webr_js_history_t *h, int32_t delta) {
    webr_js_ctx_t *jctx = h->jctx;
    int64_t target;
    JSValue ev;

    if (delta == 0) {
        return loc_reload(ctx, JS_UNDEFINED, 0, NULL);
    }
    target = (int64_t)h->cur_idx + (int64_t)delta;
    if (target < 0 || (size_t)target >= h->count) return JS_UNDEFINED;

    h->cur_idx = (size_t)target;
    free(jctx->current_url);
    jctx->current_url = webr_xstrdup(h->entries[h->cur_idx].url);
    JS_FreeValue(ctx, jctx->history_state);
    jctx->history_state = JS_DupValue(ctx, h->entries[h->cur_idx].state);
    webr_js_notify_url_change(jctx, jctx->current_url);

    ev = webr_js_new_event(jctx, "popstate", false, false, false, true);
    if (!JS_IsException(ev)) {
        JS_DefinePropertyValueStr(ctx, ev, "state", JS_DupValue(ctx, jctx->history_state), JS_PROP_C_W_E);
        webr_js_dispatch_event_on_window(jctx, ev, NULL);
        JS_FreeValue(ctx, ev);
    }
    return JS_UNDEFINED;
}

static JSValue hist_go(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_history_t *h = hist_self(ctx, this_val);
    int32_t d = 0;
    if (!h) return JS_EXCEPTION;
    if (argc >= 1 && !JS_IsUndefined(argv[0])) JS_ToInt32(ctx, &d, argv[0]);
    return hist_go_delta(ctx, h, d);
}

static JSValue hist_back(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_history_t *h = hist_self(ctx, this_val);
    (void)argc; (void)argv;
    return h ? hist_go_delta(ctx, h, -1) : JS_EXCEPTION;
}

static JSValue hist_forward(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_history_t *h = hist_self(ctx, this_val);
    (void)argc; (void)argv;
    return h ? hist_go_delta(ctx, h, 1) : JS_EXCEPTION;
}

static const JSCFunctionListEntry k_hist_proto[] = {
    JS_CGETSET_DEF("length", hist_length_get, NULL),
    JS_CGETSET_DEF("state", hist_state_get, NULL),
    JS_CGETSET_DEF("scrollRestoration", hist_sr_get, hist_sr_set),
    JS_CFUNC_DEF("pushState", 2, hist_push_state),
    JS_CFUNC_DEF("replaceState", 2, hist_replace_state),
    JS_CFUNC_DEF("go", 0, hist_go),
    JS_CFUNC_DEF("back", 0, hist_back),
    JS_CFUNC_DEF("forward", 0, hist_forward),
};

/* ==========================================================================
 * 12. W3C WebMCP (document.modelContext & navigator.modelContext)
 * ========================================================================== */
struct webr_js_webmcp_tool {
    char                       *name;
    char                       *description;
    char                       *input_schema_json;
    char                       *output_schema_json;
    bool                        read_only_hint;
    bool                        untrusted_content_hint;
    bool                        consequential_hint;
    JSValue                     execute_fn;
    struct webr_js_webmcp_tool *next;
};

static void webmcp_tool_free(JSContext *ctx, webr_js_webmcp_tool_t *t) {
    if (!t) return;
    free(t->name);
    free(t->description);
    free(t->input_schema_json);
    free(t->output_schema_json);
    if (ctx) JS_FreeValue(ctx, t->execute_fn);
    free(t);
}

static void webmcp_clear_all(webr_js_ctx_t *jctx) {
    webr_js_webmcp_tool_t *cur = jctx->webmcp_tools;
    jctx->webmcp_tools = NULL;
    while (cur) {
        webr_js_webmcp_tool_t *nxt = cur->next;
        webmcp_tool_free(jctx->ctx, cur);
        cur = nxt;
    }
}

static void mc_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetOpaque(val, JS_GetClassID(val));
    webr_js_webmcp_tool_t *cur;
    if (!jctx) return;
    for (cur = jctx->webmcp_tools; cur; cur = cur->next) {
        JS_MarkValue(rt, cur->execute_fn, mark_func);
    }
}

static char *js_val_to_json_cstr(JSContext *ctx, JSValueConst v) {
    JSValue s;
    const char *cs;
    char *out;
    if (JS_IsUndefined(v) || JS_IsNull(v)) return NULL;
    s = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
    if (JS_IsException(s)) {
        JSValue ex = JS_GetException(ctx);
        JS_FreeValue(ctx, ex);
        return NULL;
    }
    cs = JS_ToCString(ctx, s);
    out = cs ? webr_xstrdup(cs) : NULL;
    JS_FreeCString(ctx, cs);
    JS_FreeValue(ctx, s);
    return out;
}

static bool webmcp_register_one(webr_js_ctx_t *jctx, JSValueConst def) {
    JSContext *ctx = jctx->ctx;
    JSValue nv, dv, isv, osv, ann, exv;
    const char *ns;
    webr_js_webmcp_tool_t *tool, **pp;

    if (!JS_IsObject(def)) {
        JS_ThrowTypeError(ctx, "WebMCP tool definition must be an object");
        return false;
    }
    nv = JS_GetProperty(ctx, def, jctx->atoms.name);
    exv = JS_GetProperty(ctx, def, jctx->atoms.execute);
    ns = JS_ToCString(ctx, nv);
    if (!ns || !ns[0] || !JS_IsFunction(ctx, exv)) {
        JS_FreeCString(ctx, ns);
        JS_FreeValue(ctx, nv);
        JS_FreeValue(ctx, exv);
        JS_ThrowTypeError(ctx, "WebMCP tool requires non-empty 'name' and callable 'execute'");
        return false;
    }

    tool = (webr_js_webmcp_tool_t *)calloc(1, sizeof(*tool));
    if (!tool) {
        JS_FreeCString(ctx, ns);
        JS_FreeValue(ctx, nv);
        JS_FreeValue(ctx, exv);
        JS_ThrowOutOfMemory(ctx);
        return false;
    }
    tool->name = webr_xstrdup(ns);
    tool->execute_fn = exv; /* transfers owned ref */
    JS_FreeCString(ctx, ns);
    JS_FreeValue(ctx, nv);

    dv = JS_GetProperty(ctx, def, jctx->atoms.description);
    if (!JS_IsUndefined(dv) && !JS_IsNull(dv)) {
        const char *ds = JS_ToCString(ctx, dv);
        tool->description = ds ? webr_xstrdup(ds) : webr_xstrdup("");
        JS_FreeCString(ctx, ds);
    } else {
        tool->description = webr_xstrdup("");
    }
    JS_FreeValue(ctx, dv);

    isv = JS_GetProperty(ctx, def, jctx->atoms.inputSchema);
    tool->input_schema_json = js_val_to_json_cstr(ctx, isv);
    if (!tool->input_schema_json) tool->input_schema_json = webr_xstrdup("{\"type\":\"object\"}");
    JS_FreeValue(ctx, isv);

    osv = JS_GetProperty(ctx, def, jctx->atoms.outputSchema);
    tool->output_schema_json = js_val_to_json_cstr(ctx, osv);
    JS_FreeValue(ctx, osv);

    ann = JS_GetProperty(ctx, def, jctx->atoms.annotations);
    {
        JSValueConst src = JS_IsObject(ann) ? ann : def;
        JSValue bv;
        bv = JS_GetProperty(ctx, src, jctx->atoms.readOnlyHint);
        tool->read_only_hint = JS_ToBool(ctx, bv) > 0;
        JS_FreeValue(ctx, bv);
        bv = JS_GetProperty(ctx, src, jctx->atoms.untrustedContentHint);
        tool->untrusted_content_hint = JS_ToBool(ctx, bv) > 0;
        JS_FreeValue(ctx, bv);
        bv = JS_GetProperty(ctx, src, jctx->atoms.consequentialHint);
        tool->consequential_hint = JS_ToBool(ctx, bv) > 0;
        JS_FreeValue(ctx, bv);
    }
    JS_FreeValue(ctx, ann);

    /* Replace any existing tool with the same name */
    pp = &jctx->webmcp_tools;
    while (*pp) {
        if (strcmp((*pp)->name, tool->name) == 0) {
            webr_js_webmcp_tool_t *old = *pp;
            tool->next = old->next;
            *pp = tool;
            webmcp_tool_free(ctx, old);
            return true;
        }
        pp = &(*pp)->next;
    }
    *pp = tool;
    return true;
}

static JSValue mc_register_tool(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    (void)this_val;
    if (argc < 1) return JS_ThrowTypeError(ctx, "registerTool requires a tool definition");
    return webmcp_register_one(jctx, argv[0]) ? JS_UNDEFINED : JS_EXCEPTION;
}

static JSValue mc_unregister_tool(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    const char *name;
    webr_js_webmcp_tool_t **pp;
    (void)this_val;
    if (argc < 1) return JS_FALSE;
    name = JS_ToCString(ctx, argv[0]);
    if (!name) return JS_EXCEPTION;
    pp = &jctx->webmcp_tools;
    while (*pp) {
        if (strcmp((*pp)->name, name) == 0) {
            webr_js_webmcp_tool_t *rm = *pp;
            *pp = rm->next;
            webmcp_tool_free(ctx, rm);
            JS_FreeCString(ctx, name);
            return JS_TRUE;
        }
        pp = &(*pp)->next;
    }
    JS_FreeCString(ctx, name);
    return JS_FALSE;
}

static JSValue mc_clear_context(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    (void)this_val; (void)argc; (void)argv;
    webmcp_clear_all(jctx);
    return JS_UNDEFINED;
}

static JSValue mc_provide_context(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    (void)this_val;
    webmcp_clear_all(jctx);
    if (argc >= 1 && JS_IsObject(argv[0])) {
        JSValue tools = JS_GetPropertyStr(ctx, argv[0], "tools");
        if (JS_IsArray(tools)) {
            JSValue lv = JS_GetPropertyStr(ctx, tools, "length");
            uint32_t len = 0, i;
            JS_ToUint32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            for (i = 0; i < len; i++) {
                JSValue item = JS_GetPropertyUint32(ctx, tools, i);
                bool ok = webmcp_register_one(jctx, item);
                JS_FreeValue(ctx, item);
                if (!ok) { JS_FreeValue(ctx, tools); return JS_EXCEPTION; }
            }
        }
        JS_FreeValue(ctx, tools);
    }
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry k_mc_proto[] = {
    JS_CFUNC_DEF("registerTool", 1, mc_register_tool),
    JS_CFUNC_DEF("unregisterTool", 1, mc_unregister_tool),
    JS_CFUNC_DEF("provideContext", 0, mc_provide_context),
    JS_CFUNC_DEF("clearContext", 0, mc_clear_context),
};

const char *webr_js_webmcp_tools_json(webr_js_ctx_t *jctx, webr_arena_t *arena) {
    webr_sbuf_t sb;
    webr_js_webmcp_tool_t *cur;
    bool first = true;
    const char *out;

    if (!jctx || !arena) return "[]";
    webr_sbuf_init(&sb, NULL);
    webr_sbuf_append_char(&sb, '[');
    for (cur = jctx->webmcp_tools; cur; cur = cur->next) {
        if (!first) webr_sbuf_append_char(&sb, ',');
        first = false;
        webr_sbuf_append_str(&sb, "{\"name\":");
        webr_json_append_cstr(&sb, cur->name);
        webr_sbuf_append_str(&sb, ",\"description\":");
        webr_json_append_cstr(&sb, cur->description ? cur->description : "");
        webr_sbuf_append_str(&sb, ",\"inputSchema\":");
        webr_sbuf_append_str(&sb, cur->input_schema_json ? cur->input_schema_json : "{}");
        if (cur->output_schema_json) {
            webr_sbuf_append_str(&sb, ",\"outputSchema\":");
            webr_sbuf_append_str(&sb, cur->output_schema_json);
        }
        webr_sbuf_appendf(&sb,
            ",\"annotations\":{\"readOnlyHint\":%s,\"untrustedContentHint\":%s,\"consequentialHint\":%s}}",
            cur->read_only_hint ? "true" : "false",
            cur->untrusted_content_hint ? "true" : "false",
            cur->consequential_hint ? "true" : "false");
    }
    webr_sbuf_append_char(&sb, ']');
    out = webr_arena_strndup(arena, sb.data ? sb.data : "[]", sb.len);
    webr_sbuf_free(&sb);
    return out ? out : "[]";
}

typedef struct webr_promise_wait {
    webr_js_ctx_t *jctx;
    JSValue        prom;
} webr_promise_wait_t;

static bool webmcp_promise_done_pred(void *ud) {
    webr_promise_wait_t *pw = (webr_promise_wait_t *)ud;
    webr_js_drain_microtasks(pw->jctx);
    return JS_PromiseState(pw->jctx->ctx, pw->prom) != JS_PROMISE_PENDING;
}

webr_status_t webr_js_webmcp_call_tool(webr_js_ctx_t *jctx, const char *tool_name,
                                       const char *args_json, size_t args_len,
                                       bool allow_consequential, uint32_t timeout_ms,
                                       webr_buf_t *out_result_json) {
    webr_js_webmcp_tool_t *tool;
    JSContext *ctx;
    JSValue args_val, ret, jstr;
    JSPromiseStateEnum pstate;
    uint32_t eff_timeout;
    const char *raw_res = "null";
    size_t raw_len = 4u;
    webr_sbuf_t sb;

    if (!jctx || !tool_name || !out_result_json) return WEBR_ERR_INVALID_ARG;
    out_result_json->data = NULL;
    out_result_json->len = 0;

    for (tool = jctx->webmcp_tools; tool; tool = tool->next) {
        if (strcmp(tool->name, tool_name) == 0) break;
    }
    if (!tool) {
        webr_err_setf(jctx->err, WEBR_ERR_NOT_FOUND, "WebMCP tool not found: %s", tool_name);
        return WEBR_ERR_NOT_FOUND;
    }

    if (tool->consequential_hint && !allow_consequential) {
        bool confirmed = false;
        if (jctx->env.host_hooks && jctx->env.host_hooks->confirm_action) {
            webr_sbuf_t sum;
            webr_sbuf_init(&sum, NULL);
            webr_sbuf_append_str(&sum, "{\"tool\":");
            webr_json_append_cstr(&sum, tool->name);
            webr_sbuf_append_str(&sum, ",\"description\":");
            webr_json_append_cstr(&sum, tool->description ? tool->description : "");
            webr_sbuf_append_str(&sum, ",\"consequential\":true,\"args\":");
            if (args_json && args_len > 0u) {
                webr_sbuf_append(&sum, args_json, args_len);
            } else {
                webr_sbuf_append_str(&sum, "{}");
            }
            webr_sbuf_append_char(&sum, '}');
            confirmed = jctx->env.host_hooks->confirm_action(
                jctx->env.host_hooks->user_data,
                jctx->current_url ? jctx->current_url : "",
                sum.data ? sum.data : "{}", sum.len);
            webr_sbuf_free(&sum);
        }
        if (!confirmed) {
            webr_err_setf(jctx->err, WEBR_STATUS_CONFIRMATION_REQ,
                          "WebMCP tool '%s' requires confirmation (consequentialHint=true)", tool_name);
            return WEBR_STATUS_CONFIRMATION_REQ;
        }
    }

    ctx = jctx->ctx;
    if (args_json && args_len > 0u) {
        args_val = JS_ParseJSON(ctx, args_json, args_len, "<webmcp-args>");
        if (JS_IsException(args_val)) {
            JSValue ex = JS_GetException(ctx);
            JS_FreeValue(ctx, ex);
            webr_err_set(jctx->err, WEBR_ERR_INVALID_ARG, "Invalid JSON arguments for WebMCP tool");
            return WEBR_ERR_INVALID_ARG;
        }
    } else {
        args_val = JS_NewObject(ctx);
    }

    eff_timeout = timeout_ms ? timeout_ms : (jctx->env.exec_timeout_ms ? jctx->env.exec_timeout_ms : 5000u);
    webr_js_set_deadline(jctx, eff_timeout);
    webr_js_activate_user(jctx);

    ret = JS_Call(ctx, tool->execute_fn, jctx->model_context_obj, 1, &args_val);
    JS_FreeValue(ctx, args_val);
    webr_js_drain_microtasks(jctx);

    if (JS_IsException(ret)) {
        webr_js_record_exception(jctx, "webmcp_call_tool");
        return jctx->timed_out ? WEBR_ERR_TIMEOUT : WEBR_ERR_JS_EXCEPTION;
    }

    pstate = JS_PromiseState(ctx, ret);
    if (pstate == JS_PROMISE_PENDING && jctx->env.loop) {
        webr_promise_wait_t pw;
        pw.jctx = jctx;
        pw.prom = ret;
        webr_loop_run_until(jctx->env.loop, webmcp_promise_done_pred, &pw,
                            webr_now_ms() + (uint64_t)eff_timeout);
        pstate = JS_PromiseState(ctx, ret);
    }
    if (pstate == JS_PROMISE_PENDING) {
        JS_FreeValue(ctx, ret);
        webr_err_setf(jctx->err, WEBR_ERR_TIMEOUT, "WebMCP tool '%s' Promise timed out", tool_name);
        return WEBR_ERR_TIMEOUT;
    } else if (pstate == JS_PROMISE_FULFILLED) {
        JSValue res = JS_PromiseResult(ctx, ret);
        JS_FreeValue(ctx, ret);
        ret = res;
    } else if (pstate == JS_PROMISE_REJECTED) {
        JSValue rej = JS_PromiseResult(ctx, ret);
        JS_FreeValue(ctx, ret);
        JS_Throw(ctx, rej);
        webr_js_record_exception(jctx, "webmcp_call_tool");
        return WEBR_ERR_JS_EXCEPTION;
    }

    jstr = JS_JSONStringify(ctx, ret, JS_UNDEFINED, JS_UNDEFINED);
    JS_FreeValue(ctx, ret);
    if (JS_IsException(jstr)) {
        webr_js_record_exception(jctx, "webmcp_stringify");
        return WEBR_ERR_JS_EXCEPTION;
    }

    const char *cs = NULL;
    if (!JS_IsUndefined(jstr)) {
        cs = JS_ToCStringLen(ctx, &raw_len, jstr);
        if (cs) raw_res = cs;
    }

    webr_sbuf_init(&sb, NULL);
    if (tool->untrusted_content_hint) {
        webr_sbuf_t origin_sb;
        webr_sbuf_init(&origin_sb, NULL);
        if (!jctx->current_url || !webr_url_extract_origin(jctx->current_url, &origin_sb)) {
            webr_sbuf_append_str(&origin_sb, "null");
        }
        webr_sbuf_append_str(&sb, "{\"untrusted\":true,\"source\":\"webmcp\",\"tool\":");
        webr_json_append_cstr(&sb, tool->name);
        webr_sbuf_append_str(&sb, ",\"origin\":");
        webr_json_append_str(&sb, origin_sb.data, origin_sb.len);
        webr_sbuf_append_str(&sb, ",\"content\":");
        webr_sbuf_append(&sb, raw_res, raw_len);
        webr_sbuf_append_char(&sb, '}');
        webr_sbuf_free(&origin_sb);
    } else {
        webr_sbuf_append(&sb, raw_res, raw_len);
    }

    if (cs) JS_FreeCString(ctx, cs);
    JS_FreeValue(ctx, jstr);

    if (!webr_sbuf_detach(&sb, out_result_json)) {
        webr_sbuf_free(&sb);
        return WEBR_ERR_OOM;
    }
    return WEBR_OK;
}

/* ==========================================================================
 * 13. API Gap Telemetry Stubs & Diagnostics JSON
 * ========================================================================== */
static const char *const k_gap_apis[] = {
    "indexedDB",
    "caches",
    "Notification",
    "navigator.serviceWorker",
    "navigator.credentials"
};

static JSValue gap_reject_fn(JSContext *ctx, JSValueConst this_val,
                             int argc, JSValueConst *argv, int magic) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    const char *api = (magic >= 0 && magic < WEBR_ARRAY_LEN(k_gap_apis)) ? k_gap_apis[magic] : "unknown";
    (void)this_val; (void)argc; (void)argv;
    webr_js_record_missing_api(jctx, api);
    return webr_make_rejected_promise(ctx,
        webr_make_error_obj(ctx, "NotSupportedError", "API not supported in renderless Tier-1 runtime"));
}

static JSValue gap_idb_open(JSContext *ctx, JSValueConst this_val,
                            int argc, JSValueConst *argv, int magic) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue req;
    (void)this_val; (void)argc; (void)argv; (void)magic;
    webr_js_record_missing_api(jctx, "indexedDB");
    req = JS_NewObject(ctx);
    JS_DefinePropertyValueStr(ctx, req, "readyState", JS_NewString(ctx, "done"), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, req, "error",
        webr_make_error_obj(ctx, "NotSupportedError", "IndexedDB is not supported"), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, req, "onerror", JS_NULL, JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, req, "onsuccess", JS_NULL, JS_PROP_C_W_E);
    return req;
}

static JSValue gap_notif_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    (void)new_target; (void)argc; (void)argv;
    webr_js_record_missing_api(jctx, "Notification");
    return webr_throw_dom_exc(ctx, "NotSupportedError", "Notification is not supported");
}

static JSValue gap_notif_req_perm(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    (void)this_val; (void)argc; (void)argv;
    webr_js_record_missing_api(jctx, "Notification");
    return webr_make_resolved_promise(ctx, JS_NewString(ctx, "denied"));
}

static JSValue gap_sw_ready_get(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    (void)this_val; (void)argc; (void)argv;
    webr_js_record_missing_api(jctx, "navigator.serviceWorker");
    return webr_make_rejected_promise(ctx,
        webr_make_error_obj(ctx, "NotSupportedError", "ServiceWorker is not supported"));
}

static void install_api_gap_stubs(webr_js_ctx_t *jctx, JSValue global, JSValue navigator_obj) {
    JSContext *ctx = jctx->ctx;
    JSValue idb, caches_obj, notif_ctor, sw_obj, creds_obj;

    idb = JS_NewObject(ctx);
    JS_DefinePropertyValueStr(ctx, idb, "open",
        JS_NewCFunctionMagic(ctx, gap_idb_open, "open", 1, JS_CFUNC_generic_magic, 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, idb, "deleteDatabase",
        JS_NewCFunctionMagic(ctx, gap_idb_open, "deleteDatabase", 1, JS_CFUNC_generic_magic, 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, idb, "databases",
        JS_NewCFunctionMagic(ctx, gap_reject_fn, "databases", 0, JS_CFUNC_generic_magic, 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, global, "indexedDB", idb, JS_PROP_C_W_E);

    caches_obj = JS_NewObject(ctx);
    JS_DefinePropertyValueStr(ctx, caches_obj, "open",
        JS_NewCFunctionMagic(ctx, gap_reject_fn, "open", 1, JS_CFUNC_generic_magic, 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, caches_obj, "match",
        JS_NewCFunctionMagic(ctx, gap_reject_fn, "match", 1, JS_CFUNC_generic_magic, 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, caches_obj, "has",
        JS_NewCFunctionMagic(ctx, gap_reject_fn, "has", 1, JS_CFUNC_generic_magic, 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, caches_obj, "delete",
        JS_NewCFunctionMagic(ctx, gap_reject_fn, "delete", 1, JS_CFUNC_generic_magic, 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, caches_obj, "keys",
        JS_NewCFunctionMagic(ctx, gap_reject_fn, "keys", 0, JS_CFUNC_generic_magic, 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, global, "caches", caches_obj, JS_PROP_C_W_E);

    notif_ctor = JS_NewCFunction2(ctx, gap_notif_ctor, "Notification", 1, JS_CFUNC_constructor, 0);
    JS_DefinePropertyValueStr(ctx, notif_ctor, "permission", JS_NewString(ctx, "denied"), JS_PROP_ENUMERABLE);
    JS_DefinePropertyValueStr(ctx, notif_ctor, "requestPermission",
        JS_NewCFunction(ctx, gap_notif_req_perm, "requestPermission", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, global, "Notification", notif_ctor, JS_PROP_C_W_E);

    sw_obj = JS_NewObject(ctx);
    JS_DefinePropertyValueStr(ctx, sw_obj, "controller", JS_NULL, JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, sw_obj, "register",
        JS_NewCFunctionMagic(ctx, gap_reject_fn, "register", 1, JS_CFUNC_generic_magic, 3), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, sw_obj, "getRegistration",
        JS_NewCFunctionMagic(ctx, gap_reject_fn, "getRegistration", 0, JS_CFUNC_generic_magic, 3), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, sw_obj, "getRegistrations",
        JS_NewCFunctionMagic(ctx, gap_reject_fn, "getRegistrations", 0, JS_CFUNC_generic_magic, 3), JS_PROP_C_W_E);
    {
        JSAtom ready_atom = JS_NewAtom(ctx, "ready");
        JS_DefinePropertyGetSet(ctx, sw_obj, ready_atom,
            JS_NewCFunction(ctx, gap_sw_ready_get, "get ready", 0),
            JS_UNDEFINED, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        JS_FreeAtom(ctx, ready_atom);
    }
    JS_DefinePropertyValueStr(ctx, navigator_obj, "serviceWorker", sw_obj, JS_PROP_C_W_E);

    creds_obj = JS_NewObject(ctx);
    JS_DefinePropertyValueStr(ctx, creds_obj, "get",
        JS_NewCFunctionMagic(ctx, gap_reject_fn, "get", 0, JS_CFUNC_generic_magic, 4), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, creds_obj, "create",
        JS_NewCFunctionMagic(ctx, gap_reject_fn, "create", 0, JS_CFUNC_generic_magic, 4), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, creds_obj, "store",
        JS_NewCFunctionMagic(ctx, gap_reject_fn, "store", 1, JS_CFUNC_generic_magic, 4), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, creds_obj, "preventSilentAccess",
        JS_NewCFunctionMagic(ctx, gap_reject_fn, "preventSilentAccess", 0, JS_CFUNC_generic_magic, 4), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, navigator_obj, "credentials", creds_obj, JS_PROP_C_W_E);
}

const char *webr_js_diagnostics_json(webr_js_ctx_t *jctx, webr_arena_t *arena) {
    webr_sbuf_t sb;
    size_t i, tool_cnt = 0;
    webr_js_webmcp_tool_t *t;
    webr_map_iter_t it;
    webr_str_view_t mk;
    void *mv;
    bool first;
    const char *out;

    if (!jctx || !arena) return "{}";
    for (t = jctx->webmcp_tools; t; t = t->next) tool_cnt++;

    webr_sbuf_init(&sb, NULL);
    webr_sbuf_append_str(&sb, "{\"url\":");
    webr_json_append_cstr(&sb, jctx->current_url);
    webr_sbuf_appendf(&sb,
        ",\"inflightFetches\":%zu,\"timedOut\":%s,\"oomHit\":%s,\"escalationReason\":%d,\"escalationDetail\":",
        jctx->inflight_fetches,
        jctx->timed_out ? "true" : "false",
        jctx->oom_hit ? "true" : "false",
        (int)jctx->esc_reason);
    webr_json_append_cstr(&sb, jctx->esc_detail);

    webr_sbuf_append_str(&sb, ",\"errors\":[");
    for (i = 0; i < jctx->js_error_count; i++) {
        if (i > 0u) webr_sbuf_append_char(&sb, ',');
        webr_json_append_cstr(&sb, jctx->js_errors[i]);
    }
    webr_sbuf_append_str(&sb, "],\"missingApis\":{");
    webr_map_iter_init(&it, &jctx->missing_api_hits);
    first = true;
    while (webr_map_iter_next(&it, &mk, &mv)) {
        if (!first) webr_sbuf_append_char(&sb, ',');
        first = false;
        webr_json_append_str(&sb, mk.ptr, mk.len);
        webr_sbuf_appendf(&sb, ":%lu", (unsigned long)(uintptr_t)mv);
    }
    webr_sbuf_appendf(&sb, "},\"webmcpToolCount\":%zu}", tool_cnt);

    out = webr_arena_strndup(arena, sb.data ? sb.data : "{}", sb.len);
    webr_sbuf_free(&sb);
    return out ? out : "{}";
}

/* ==========================================================================
 * 14. Sub-module Init & Cleanup
 * ========================================================================== */
bool webr_js_init_webapi(webr_js_ctx_t *jctx) {
    JSContext *ctx;
    JSValue global, et_proto, nav_obj;
    JSValue ls_obj, ss_obj, te_proto, te_ctor_fn, td_proto, td_ctor_fn;
    webr_js_storage_t *ls_st, *ss_st;
    webr_js_history_t *hist;

    if (!jctx || !jctx->ctx) return false;
    ctx = jctx->ctx;
    global = JS_GetGlobalObject(ctx);
    et_proto = jctx->protos[WEBR_CLS_EVENT_TARGET];

    /* 1. URLSearchParams & URL */
    webr_register_class(jctx, WEBR_CLS_URL_SEARCH_PARAMS, "URLSearchParams",
                        usp_finalizer, NULL,
                        k_usp_proto, WEBR_ARRAY_LEN(k_usp_proto), JS_UNDEFINED,
                        usp_ctor, "URLSearchParams", 0, NULL, 0);
    webr_attach_sym_iter(ctx, jctx->protos[WEBR_CLS_URL_SEARCH_PARAMS], usp_entries);

    webr_register_class(jctx, WEBR_CLS_URL, "URL",
                        url_finalizer, url_gc_mark,
                        k_url_proto, WEBR_ARRAY_LEN(k_url_proto), JS_UNDEFINED,
                        url_ctor, "URL", 1, k_url_static, WEBR_ARRAY_LEN(k_url_static));

    /* 2. TextEncoder & TextDecoder */
    te_proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, te_proto, k_te_proto, WEBR_ARRAY_LEN(k_te_proto));
    te_ctor_fn = JS_NewCFunction2(ctx, te_ctor, "TextEncoder", 0, JS_CFUNC_constructor, 0);
    JS_SetConstructor(ctx, te_ctor_fn, te_proto);
    JS_FreeValue(ctx, te_proto);
    JS_DefinePropertyValueStr(ctx, global, "TextEncoder", te_ctor_fn, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

    td_proto = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, td_proto, k_td_proto, WEBR_ARRAY_LEN(k_td_proto));
    td_ctor_fn = JS_NewCFunction2(ctx, td_ctor, "TextDecoder", 0, JS_CFUNC_constructor, 0);
    JS_SetConstructor(ctx, td_ctor_fn, td_proto);
    JS_FreeValue(ctx, td_proto);
    JS_DefinePropertyValueStr(ctx, global, "TextDecoder", td_ctor_fn, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

    /* 3. AbortSignal & AbortController */
    webr_register_class(jctx, WEBR_CLS_ABORT_SIGNAL, "AbortSignal",
                        abort_signal_finalizer, abort_signal_gc_mark,
                        k_abort_signal_proto, WEBR_ARRAY_LEN(k_abort_signal_proto), et_proto,
                        abort_signal_ctor, "AbortSignal", 0,
                        k_abort_signal_static, WEBR_ARRAY_LEN(k_abort_signal_static));

    webr_register_class(jctx, WEBR_CLS_ABORT_CONTROLLER, "AbortController",
                        abort_ctrl_finalizer, abort_ctrl_gc_mark,
                        k_abort_ctrl_proto, WEBR_ARRAY_LEN(k_abort_ctrl_proto), JS_UNDEFINED,
                        abort_ctrl_ctor, "AbortController", 0, NULL, 0);

    /* 4. FormData */
    webr_register_class(jctx, WEBR_CLS_FORM_DATA, "FormData",
                        fd_finalizer, NULL,
                        k_fd_proto, WEBR_ARRAY_LEN(k_fd_proto), JS_UNDEFINED,
                        fd_ctor, "FormData", 0, NULL, 0);
    webr_attach_sym_iter(ctx, jctx->protos[WEBR_CLS_FORM_DATA], fd_entries);

    /* 5. Headers, Request, Response, fetch */
    webr_register_class(jctx, WEBR_CLS_HEADERS, "Headers",
                        hdr_finalizer, NULL,
                        k_hdr_proto, WEBR_ARRAY_LEN(k_hdr_proto), JS_UNDEFINED,
                        hdr_ctor, "Headers", 0, NULL, 0);
    webr_attach_sym_iter(ctx, jctx->protos[WEBR_CLS_HEADERS], hdr_entries);

    webr_register_class(jctx, WEBR_CLS_REQUEST, "Request",
                        req_finalizer, req_gc_mark,
                        k_req_proto, WEBR_ARRAY_LEN(k_req_proto), JS_UNDEFINED,
                        req_ctor, "Request", 1, NULL, 0);

    webr_register_class(jctx, WEBR_CLS_RESPONSE, "Response",
                        resp_finalizer, resp_gc_mark,
                        k_resp_proto, WEBR_ARRAY_LEN(k_resp_proto), JS_UNDEFINED,
                        resp_ctor, "Response", 0, k_resp_static, WEBR_ARRAY_LEN(k_resp_static));

    JS_DefinePropertyValueStr(ctx, global, "fetch",
        JS_NewCFunction(ctx, webr_js_fetch_fn, "fetch", 1),
        JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);

    /* 6. XMLHttpRequest */
    webr_register_class(jctx, WEBR_CLS_XML_HTTP_REQUEST, "XMLHttpRequest",
                        xhr_finalizer, xhr_gc_mark,
                        k_xhr_proto, WEBR_ARRAY_LEN(k_xhr_proto), et_proto,
                        xhr_ctor, "XMLHttpRequest", 0,
                        k_xhr_static, WEBR_ARRAY_LEN(k_xhr_static));

    /* 7. DOMParser */
    webr_register_class(jctx, WEBR_CLS_DOM_PARSER, "DOMParser",
                        NULL, NULL,
                        k_dom_parser_proto, WEBR_ARRAY_LEN(k_dom_parser_proto), JS_UNDEFINED,
                        dom_parser_ctor, "DOMParser", 0, NULL, 0);

    /* 8. localStorage & sessionStorage */
    webr_register_class(jctx, WEBR_CLS_STORAGE, "Storage",
                        storage_finalizer, NULL,
                        k_storage_proto, WEBR_ARRAY_LEN(k_storage_proto), JS_UNDEFINED,
                        storage_ctor, "Storage", 0, NULL, 0);

    ls_obj = JS_NewObjectProtoClass(ctx, jctx->protos[WEBR_CLS_STORAGE], jctx->classes[WEBR_CLS_STORAGE]);
    ls_st = (webr_js_storage_t *)calloc(1, sizeof(*ls_st));
    if (ls_st) { ls_st->jctx = jctx; ls_st->is_session = false; JS_SetOpaque(ls_obj, ls_st); }
    JS_DefinePropertyValueStr(ctx, global, "localStorage", ls_obj, JS_PROP_C_W_E);

    ss_obj = JS_NewObjectProtoClass(ctx, jctx->protos[WEBR_CLS_STORAGE], jctx->classes[WEBR_CLS_STORAGE]);
    ss_st = (webr_js_storage_t *)calloc(1, sizeof(*ss_st));
    if (ss_st) { ss_st->jctx = jctx; ss_st->is_session = true; JS_SetOpaque(ss_obj, ss_st); }
    JS_DefinePropertyValueStr(ctx, global, "sessionStorage", ss_obj, JS_PROP_C_W_E);

    /* 9. document.cookie */
    {
        JSAtom cookie_atom = JS_NewAtom(ctx, "cookie");
        JSValue getter = JS_NewCFunction(ctx, doc_cookie_get, "get cookie", 0);
        JSValue setter = JS_NewCFunction(ctx, doc_cookie_set, "set cookie", 1);
        if (!JS_IsUndefined(jctx->protos[WEBR_CLS_DOCUMENT])) {
            JS_DefinePropertyGetSet(ctx, jctx->protos[WEBR_CLS_DOCUMENT], cookie_atom,
                                    JS_DupValue(ctx, getter), JS_DupValue(ctx, setter),
                                    JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        }
        if (JS_IsObject(jctx->document_obj)) {
            JS_DefinePropertyGetSet(ctx, jctx->document_obj, cookie_atom,
                                    getter, setter, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        } else {
            JS_FreeValue(ctx, getter);
            JS_FreeValue(ctx, setter);
        }
        JS_FreeAtom(ctx, cookie_atom);
    }

    /* 10. Location */
    webr_register_class(jctx, WEBR_CLS_LOCATION, "Location",
                        NULL, NULL,
                        k_loc_proto, WEBR_ARRAY_LEN(k_loc_proto), JS_UNDEFINED,
                        NULL, NULL, 0, NULL, 0);
    if (!JS_IsUndefined(jctx->location_obj)) JS_FreeValue(ctx, jctx->location_obj);
    jctx->location_obj = JS_NewObjectProtoClass(ctx, jctx->protos[WEBR_CLS_LOCATION],
                                                jctx->classes[WEBR_CLS_LOCATION]);
    {
        JSAtom loc_atom = JS_NewAtom(ctx, "location");
        JSValue g = JS_NewCFunction(ctx, global_location_get, "get location", 0);
        JSValue s = JS_NewCFunction(ctx, global_location_set, "set location", 1);
        JS_DefinePropertyGetSet(ctx, global, loc_atom, JS_DupValue(ctx, g), JS_DupValue(ctx, s),
                                JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        if (JS_IsObject(jctx->document_obj)) {
            JS_DefinePropertyGetSet(ctx, jctx->document_obj, loc_atom, g, s,
                                    JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
        } else {
            JS_FreeValue(ctx, g);
            JS_FreeValue(ctx, s);
        }
        JS_FreeAtom(ctx, loc_atom);
    }

    /* 11. History */
    webr_register_class(jctx, WEBR_CLS_HISTORY, "History",
                        hist_finalizer, hist_gc_mark,
                        k_hist_proto, WEBR_ARRAY_LEN(k_hist_proto), JS_UNDEFINED,
                        NULL, NULL, 0, NULL, 0);
    if (!JS_IsUndefined(jctx->history_obj)) JS_FreeValue(ctx, jctx->history_obj);
    jctx->history_obj = JS_NewObjectProtoClass(ctx, jctx->protos[WEBR_CLS_HISTORY],
                                               jctx->classes[WEBR_CLS_HISTORY]);
    hist = (webr_js_history_t *)calloc(1, sizeof(*hist));
    if (hist) {
        hist->jctx = jctx;
        hist->scroll_restoration = webr_xstrdup("auto");
        hist->entries = (webr_hist_entry_t *)calloc(4, sizeof(*hist->entries));
        if (hist->entries) {
            hist->cap = 4u;
            hist->count = 1u;
            hist->cur_idx = 0u;
            hist->entries[0].url = webr_xstrdup(jctx->current_url ? jctx->current_url : "about:blank");
            hist->entries[0].state = JS_NULL;
        }
        JS_SetOpaque(jctx->history_obj, hist);
    }
    JS_FreeValue(ctx, jctx->history_state);
    jctx->history_state = JS_NULL;
    jctx->history_len = 1;
    JS_DefinePropertyValueStr(ctx, global, "history", JS_DupValue(ctx, jctx->history_obj), JS_PROP_C_W_E);

    /* 12. W3C WebMCP (document.modelContext & navigator.modelContext) */
    webr_register_class(jctx, WEBR_CLS_MODEL_CONTEXT, "ModelContext",
                        NULL, mc_gc_mark,
                        k_mc_proto, WEBR_ARRAY_LEN(k_mc_proto), JS_UNDEFINED,
                        NULL, NULL, 0, NULL, 0);
    if (!JS_IsUndefined(jctx->model_context_obj)) JS_FreeValue(ctx, jctx->model_context_obj);
    jctx->model_context_obj = JS_NewObjectProtoClass(ctx, jctx->protos[WEBR_CLS_MODEL_CONTEXT],
                                                     jctx->classes[WEBR_CLS_MODEL_CONTEXT]);
    JS_SetOpaque(jctx->model_context_obj, jctx);

    if (JS_IsObject(jctx->document_obj)) {
        JS_DefinePropertyValueStr(ctx, jctx->document_obj, "modelContext",
                                  JS_DupValue(ctx, jctx->model_context_obj), JS_PROP_C_W_E);
    }
    nav_obj = JS_GetPropertyStr(ctx, global, "navigator");
    if (!JS_IsObject(nav_obj)) {
        JS_FreeValue(ctx, nav_obj);
        nav_obj = JS_NewObject(ctx);
        JS_DefinePropertyValueStr(ctx, global, "navigator", JS_DupValue(ctx, nav_obj), JS_PROP_C_W_E);
    }
    JS_DefinePropertyValueStr(ctx, nav_obj, "modelContext",
                              JS_DupValue(ctx, jctx->model_context_obj), JS_PROP_C_W_E);

    /* 13. API Gap Telemetry Stubs */
    install_api_gap_stubs(jctx, global, nav_obj);

    JS_FreeValue(ctx, nav_obj);
    JS_FreeValue(ctx, global);
    return true;
}

void webr_js_cleanup_webapi(webr_js_ctx_t *jctx) {
    webr_js_fetch_task_t *cur;
    JSContext *ctx;

    if (!jctx) return;
    ctx = jctx->ctx;

    /* Cancel all in-flight fetch(), XHR, and AbortSignal.timeout tasks */
    while ((cur = jctx->fetch_tasks) != NULL) {
        jctx->fetch_tasks = cur->next;
        cur->next = NULL;
        cur->cancelled = true;
        if (cur->kind == WEBR_WT_ABORT_TIMEOUT) {
            if (jctx->env.loop && cur->timer_id) {
                webr_loop_timer_cancel(jctx->env.loop, cur->timer_id);
            }
        } else {
            if (cur->areq) {
                webr_net_async_req_t *ar = cur->areq;
                cur->areq = NULL;
                webr_net_fetch_cancel(ar);
            }
            if (cur->xhr && cur->xhr->active_task == cur) {
                cur->xhr->active_task = NULL;
            }
        }
        fetch_task_free(jctx, cur);
    }
    jctx->inflight_fetches = 0;

    /* Clear WebMCP registered tools */
    webmcp_clear_all(jctx);

    if (ctx) {
        if (JS_IsObject(jctx->model_context_obj)) {
            JS_SetOpaque(jctx->model_context_obj, NULL);
        }
        JS_FreeValue(ctx, jctx->location_obj);
        jctx->location_obj = JS_UNDEFINED;
        JS_FreeValue(ctx, jctx->history_obj);
        jctx->history_obj = JS_UNDEFINED;
        JS_FreeValue(ctx, jctx->model_context_obj);
        jctx->model_context_obj = JS_UNDEFINED;
        JS_FreeValue(ctx, jctx->history_state);
        jctx->history_state = JS_UNDEFINED;
    }
}
