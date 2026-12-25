#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "js/webr_js_internal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lexbor/dom/interfaces/attr.h>
#include <lexbor/dom/interfaces/character_data.h>
#include <lexbor/dom/interfaces/comment.h>
#include <lexbor/dom/interfaces/document.h>
#include <lexbor/dom/interfaces/document_fragment.h>
#include <lexbor/dom/interfaces/element.h>
#include <lexbor/dom/interfaces/node.h>
#include <lexbor/dom/interfaces/text.h>
#include <lexbor/html/interfaces/template_element.h>

/* ==========================================================================
 * Helpers: Class selection, slot/node conversion & string utilities
 * ========================================================================== */

static bool is_tag(const lxb_dom_node_t *node, const char *tag) {
    if (!node || node->type != LXB_DOM_NODE_TYPE_ELEMENT) {
        return false;
    }
    const lxb_dom_element_t *el = (const lxb_dom_element_t *)node;
    size_t len = 0;
    const lxb_char_t *name = lxb_dom_element_local_name((lxb_dom_element_t *)el, &len);
    return name && len == strlen(tag) && strncasecmp((const char *)name, tag, len) == 0;
}

static uint32_t class_index_for_node(const lxb_dom_node_t *node) {
    if (!node) {
        return WEBR_CLS_NODE;
    }
    switch (node->type) {
    case LXB_DOM_NODE_TYPE_DOCUMENT:
        return WEBR_CLS_DOCUMENT;
    case LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT:
        return WEBR_CLS_DOC_FRAGMENT;
    case LXB_DOM_NODE_TYPE_TEXT:
    case LXB_DOM_NODE_TYPE_CDATA_SECTION:
        return WEBR_CLS_TEXT;
    case LXB_DOM_NODE_TYPE_COMMENT:
        return WEBR_CLS_COMMENT;
    case LXB_DOM_NODE_TYPE_ELEMENT:
        if (is_tag(node, "input"))    return WEBR_CLS_HTML_INPUT;
        if (is_tag(node, "textarea")) return WEBR_CLS_HTML_TEXTAREA;
        if (is_tag(node, "select"))   return WEBR_CLS_HTML_SELECT;
        if (is_tag(node, "option"))   return WEBR_CLS_HTML_OPTION;
        if (is_tag(node, "form"))     return WEBR_CLS_HTML_FORM;
        if (is_tag(node, "button"))   return WEBR_CLS_HTML_BUTTON;
        if (is_tag(node, "a"))        return WEBR_CLS_HTML_ANCHOR;
        if (is_tag(node, "template")) return WEBR_CLS_HTML_TEMPLATE;
        return WEBR_CLS_HTML_ELEMENT;
    default:
        return WEBR_CLS_NODE;
    }
}

static bool is_node_class_id(const webr_js_ctx_t *jctx, JSClassID cid) {
    if (!jctx || cid == JS_INVALID_CLASS_ID) {
        return false;
    }
    for (int i = WEBR_CLS_NODE; i <= WEBR_CLS_HTML_TEMPLATE; i++) {
        if (jctx->classes[i] == cid) {
            return true;
        }
    }
    return false;
}

static lxb_dom_node_t *node_from_slot_idx(webr_js_ctx_t *jctx, uint32_t slot_idx) {
    if (!jctx || !jctx->env.doc || slot_idx == 0) {
        return NULL;
    }
    webr_node_slot_t *slot = webr_slab_get_slot(&jctx->env.doc->node_slab, slot_idx);
    return slot ? slot->lxb_node : NULL;
}

webr_node_slot_t *webr_js_unwrap_slot(JSContext *ctx, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.doc || !JS_IsObject(val)) {
        return NULL;
    }
    JSClassID cid = JS_GetClassID(val);
    if (!is_node_class_id(jctx, cid)) {
        return NULL;
    }
    void *op = JS_GetOpaque(val, cid);
    uint32_t slot_idx = (uint32_t)(uintptr_t)op;
    if (slot_idx == 0) {
        return NULL;
    }
    return webr_slab_get_slot(&jctx->env.doc->node_slab, slot_idx);
}

lxb_dom_node_t *webr_js_unwrap_node(JSContext *ctx, JSValueConst val) {
    webr_node_slot_t *slot = webr_js_unwrap_slot(ctx, val);
    return slot ? slot->lxb_node : NULL;
}

static lxb_dom_element_t *unwrap_element(JSContext *ctx, JSValueConst val) {
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, val);
    return (n && n->type == LXB_DOM_NODE_TYPE_ELEMENT) ? (lxb_dom_element_t *)n : NULL;
}

static webr_node_slot_t *unwrap_element_slot(JSContext *ctx, JSValueConst val) {
    webr_node_slot_t *s = webr_js_unwrap_slot(ctx, val);
    return (s && s->lxb_node && s->lxb_node->type == LXB_DOM_NODE_TYPE_ELEMENT) ? s : NULL;
}

static JSValue str_or_empty(JSContext *ctx, const char *s, size_t len) {
    return JS_NewStringLen(ctx, s ? s : "", s ? len : 0);
}

static JSValue view_to_js(JSContext *ctx, webr_str_view_t v) {
    return JS_NewStringLen(ctx, v.ptr ? v.ptr : "", v.ptr ? v.len : 0);
}

static lxb_dom_node_t *get_doc_root(webr_js_ctx_t *jctx) {
    if (!jctx || !jctx->env.doc || !jctx->env.doc->lxb_doc) {
        return NULL;
    }
    return lxb_dom_interface_node(jctx->env.doc->lxb_doc);
}

static lxb_dom_element_t *get_body_el(webr_js_ctx_t *jctx) {
    if (!jctx || !jctx->env.doc || !jctx->env.doc->lxb_doc) {
        return NULL;
    }
    lxb_html_body_element_t *body = lxb_html_document_body_element(jctx->env.doc->lxb_doc);
    return body ? lxb_dom_interface_element(body) : NULL;
}

static lxb_dom_element_t *get_head_el(webr_js_ctx_t *jctx) {
    if (!jctx || !jctx->env.doc || !jctx->env.doc->lxb_doc) {
        return NULL;
    }
    lxb_html_head_element_t *head = lxb_html_document_head_element(jctx->env.doc->lxb_doc);
    return head ? lxb_dom_interface_element(head) : NULL;
}

static lxb_dom_element_t *get_html_el(webr_js_ctx_t *jctx) {
    lxb_dom_node_t *doc_node = get_doc_root(jctx);
    if (!doc_node) {
        return NULL;
    }
    for (lxb_dom_node_t *c = doc_node->first_child; c; c = c->next) {
        if (c->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            return (lxb_dom_element_t *)c;
        }
    }
    return NULL;
}

static bool has_ancestor_tag(lxb_dom_node_t *node, const char *tag, lxb_dom_element_t **out_el) {
    for (lxb_dom_node_t *p = node; p; p = p->parent) {
        if (is_tag(p, tag)) {
            if (out_el) *out_el = (lxb_dom_element_t *)p;
            return true;
        }
    }
    return false;
}

/* ==========================================================================
 * Two-State GC Ownership (RFC-0002 §4.1)
 * ========================================================================== */

static void node_finalizer(JSRuntime *rt, JSValue val) {
    (void)rt;
    JSClassID cid = JS_GetClassID(val);
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetRuntimeOpaque(rt);
    if (!jctx || !jctx->env.doc) {
        return;
    }
    uint32_t slot_idx = (uint32_t)(uintptr_t)JS_GetOpaque(val, cid);
    if (slot_idx == 0) {
        return;
    }
    webr_node_slot_t *slot = webr_slab_get_slot(&jctx->env.doc->node_slab, slot_idx);
    if (!slot) {
        return;
    }
    if (slot->js_wrapper == JS_VALUE_GET_PTR(val)) {
        slot->js_wrapper = NULL;
    }
    if (slot->listeners) {
        webr_js_free_listeners(jctx->ctx, &slot->listeners);
    }
    /* Detached root nodes are owned by QuickJS GC — free only when not in-tree
     * and not attached to a parent, and never free the Document node itself. */
    if (slot->lxb_node &&
        slot->lxb_node->type != LXB_DOM_NODE_TYPE_DOCUMENT &&
        !(slot->flags & WEBR_NF_IN_TREE) &&
        slot->lxb_node->parent == NULL) {
        lxb_dom_node_t *n = slot->lxb_node;
        /* Detach all descendant slab pointers before destroying Lexbor subtree */
        lxb_dom_node_t *cur = n;
        for (;;) {
            webr_node_slot_t *cs = NULL;
            if (cur->user) {
                uint32_t ci = (uint32_t)(uintptr_t)cur->user;
                cs = webr_slab_get_slot(&jctx->env.doc->node_slab, ci);
            }
            if (cs) {
                cs->lxb_node = NULL;
                cs->js_wrapper = NULL;
                if (cs->dirty_value) {
                    free(cs->dirty_value);
                    cs->dirty_value = NULL;
                    cs->dirty_val_len = 0;
                }
                cur->user = NULL;
                webr_slab_free_slot(&jctx->env.doc->node_slab, cs->slot_idx);
            }
            if (cur->first_child) {
                cur = cur->first_child;
                continue;
            }
            while (cur != n && !cur->next) {
                cur = cur->parent;
            }
            if (cur == n) {
                break;
            }
            cur = cur->next;
        }
        lxb_dom_node_destroy_deep(n);
    }
}

static void node_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    JSClassID cid = JS_GetClassID(val);
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetRuntimeOpaque(rt);
    if (!jctx || !jctx->env.doc) {
        return;
    }
    uint32_t slot_idx = (uint32_t)(uintptr_t)JS_GetOpaque(val, cid);
    if (slot_idx == 0) {
        return;
    }
    webr_node_slot_t *slot = webr_slab_get_slot(&jctx->env.doc->node_slab, slot_idx);
    if (slot && slot->listeners) {
        webr_js_mark_listeners(rt, slot->listeners, mark_func);
    }
}

void webr_js_mark_pinned_nodes(JSRuntime *rt, webr_js_ctx_t *jctx, JS_MarkFunc *mark_func) {
    if (!jctx || !jctx->env.doc || !jctx->pinned_nodes) {
        return;
    }
    size_t write = 0;
    for (size_t i = 0; i < jctx->pinned_count; i++) {
        webr_node_id_t id = jctx->pinned_nodes[i];
        webr_node_slot_t *slot = webr_doc_resolve_id(jctx->env.doc, id);
        if (!slot || !slot->lxb_node || !slot->js_wrapper) {
            continue;
        }
        if (!(slot->flags & WEBR_NF_IN_TREE) && slot->lxb_node->type != LXB_DOM_NODE_TYPE_DOCUMENT) {
            continue;
        }
        JS_MarkValue(rt, JS_MKPTR(JS_TAG_OBJECT, slot->js_wrapper), mark_func);
        jctx->pinned_nodes[write++] = id;
    }
    jctx->pinned_count = write;
}

static void document_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)JS_GetRuntimeOpaque(rt);
    if (!jctx) {
        return;
    }
    node_gc_mark(rt, val, mark_func);
    webr_js_mark_pinned_nodes(rt, jctx, mark_func);
}

JSValue webr_js_wrap_node(webr_js_ctx_t *jctx, lxb_dom_node_t *node) {
    if (!jctx || !jctx->env.doc || !node) {
        return JS_NULL;
    }
    if (node->type == LXB_DOM_NODE_TYPE_DOCUMENT && !JS_IsUndefined(jctx->document_obj)) {
        return JS_DupValue(jctx->ctx, jctx->document_obj);
    }
    webr_node_slot_t *slot = webr_doc_slot_for_lxb(jctx->env.doc, node);
    if (!slot) {
        if (webr_doc_index_subtree(jctx->env.doc, node, false) != WEBR_OK) {
            return JS_NULL;
        }
        slot = webr_doc_slot_for_lxb(jctx->env.doc, node);
        if (!slot) {
            return JS_NULL;
        }
    }
    if (slot->js_wrapper) {
        return JS_DupValue(jctx->ctx, JS_MKPTR(JS_TAG_OBJECT, slot->js_wrapper));
    }
    uint32_t ci = class_index_for_node(node);
    JSValue obj = JS_NewObjectClass(jctx->ctx, jctx->classes[ci]);
    if (JS_IsException(obj)) {
        return obj;
    }
    JS_SetOpaque(obj, (void *)(uintptr_t)slot->slot_idx);
    slot->js_wrapper = JS_VALUE_GET_PTR(obj);
    if (slot->flags & WEBR_NF_IN_TREE) {
        webr_node_id_t nid = webr_node_id_make(jctx->env.doc->doc_seq, slot->gen, slot->slot_idx);
        webr_js_pin_node(jctx, nid);
    }
    return obj;
}

/* ==========================================================================
 * classList Helper Object
 * ========================================================================== */

static uint32_t class_list_slot_idx(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx) return 0;
    return (uint32_t)(uintptr_t)JS_GetOpaque(this_val, jctx->classes[WEBR_CLS_CLASS_LIST]);
}

static bool has_class_token(const char *cls, size_t cls_len, const char *tok, size_t tok_len) {
    size_t i = 0;
    while (i < cls_len) {
        while (i < cls_len && isspace((unsigned char)cls[i])) i++;
        size_t start = i;
        while (i < cls_len && !isspace((unsigned char)cls[i])) i++;
        if (i - start == tok_len && tok_len > 0 && memcmp(cls + start, tok, tok_len) == 0) {
            return true;
        }
    }
    return false;
}

static void append_class_token(webr_js_ctx_t *jctx, webr_node_slot_t *slot, const char *tok, size_t tok_len) {
    if (!slot || !tok || tok_len == 0) return;
    lxb_dom_element_t *el = (lxb_dom_element_t *)slot->lxb_node;
    webr_str_view_t cur = webr_dom_get_attr(el, "class");
    if (has_class_token(cur.ptr, cur.len, tok, tok_len)) return;
    webr_sbuf_t sb;
    webr_sbuf_init(&sb, NULL);
    if (cur.len > 0) {
        webr_sbuf_append(&sb, cur.ptr, cur.len);
        webr_sbuf_append_char(&sb, ' ');
    }
    webr_sbuf_append(&sb, tok, tok_len);
    webr_dom_set_attr(jctx->env.doc, slot, "class", 5, sb.data ? sb.data : "", sb.len);
    webr_sbuf_free(&sb);
}

static void remove_class_token(webr_js_ctx_t *jctx, webr_node_slot_t *slot, const char *tok, size_t tok_len) {
    if (!slot || !tok || tok_len == 0) return;
    lxb_dom_element_t *el = (lxb_dom_element_t *)slot->lxb_node;
    webr_str_view_t cur = webr_dom_get_attr(el, "class");
    if (cur.len == 0 || !has_class_token(cur.ptr, cur.len, tok, tok_len)) return;
    webr_sbuf_t sb;
    webr_sbuf_init(&sb, NULL);
    size_t i = 0;
    while (i < cur.len) {
        while (i < cur.len && isspace((unsigned char)cur.ptr[i])) i++;
        size_t start = i;
        while (i < cur.len && !isspace((unsigned char)cur.ptr[i])) i++;
        size_t tl = i - start;
        if (tl == 0 || (tl == tok_len && memcmp(cur.ptr + start, tok, tok_len) == 0)) continue;
        if (sb.len > 0) webr_sbuf_append_char(&sb, ' ');
        webr_sbuf_append(&sb, cur.ptr + start, tl);
    }
    webr_dom_set_attr(jctx->env.doc, slot, "class", 5, sb.data ? sb.data : "", sb.len);
    webr_sbuf_free(&sb);
}

static JSValue js_cl_contains(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = node_from_slot_idx(jctx, class_list_slot_idx(ctx, this_val));
    if (!n || argc < 1) return JS_FALSE;
    size_t len = 0;
    const char *tok = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!tok) return JS_EXCEPTION;
    webr_str_view_t cur = webr_dom_get_attr((lxb_dom_element_t *)n, "class");
    bool found = has_class_token(cur.ptr, cur.len, tok, len);
    JS_FreeCString(ctx, tok);
    return JS_NewBool(ctx, found);
}

static JSValue js_cl_add(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    uint32_t si = class_list_slot_idx(ctx, this_val);
    webr_node_slot_t *slot = jctx ? webr_slab_get_slot(&jctx->env.doc->node_slab, si) : NULL;
    if (!slot || !slot->lxb_node) return JS_UNDEFINED;
    for (int i = 0; i < argc; i++) {
        size_t len = 0;
        const char *tok = JS_ToCStringLen(ctx, &len, argv[i]);
        if (!tok) return JS_EXCEPTION;
        append_class_token(jctx, slot, tok, len);
        JS_FreeCString(ctx, tok);
    }
    return JS_UNDEFINED;
}

static JSValue js_cl_remove(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    uint32_t si = class_list_slot_idx(ctx, this_val);
    webr_node_slot_t *slot = jctx ? webr_slab_get_slot(&jctx->env.doc->node_slab, si) : NULL;
    if (!slot || !slot->lxb_node) return JS_UNDEFINED;
    for (int i = 0; i < argc; i++) {
        size_t len = 0;
        const char *tok = JS_ToCStringLen(ctx, &len, argv[i]);
        if (!tok) return JS_EXCEPTION;
        remove_class_token(jctx, slot, tok, len);
        JS_FreeCString(ctx, tok);
    }
    return JS_UNDEFINED;
}

static JSValue js_cl_toggle(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    uint32_t si = class_list_slot_idx(ctx, this_val);
    webr_node_slot_t *slot = jctx ? webr_slab_get_slot(&jctx->env.doc->node_slab, si) : NULL;
    if (!slot || !slot->lxb_node || argc < 1) return JS_FALSE;
    size_t len = 0;
    const char *tok = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!tok) return JS_EXCEPTION;
    webr_str_view_t cur = webr_dom_get_attr((lxb_dom_element_t *)slot->lxb_node, "class");
    bool has = has_class_token(cur.ptr, cur.len, tok, len);
    bool add_it = (argc >= 2 && !JS_IsUndefined(argv[1])) ? (JS_ToBool(ctx, argv[1]) > 0) : !has;
    if (add_it) append_class_token(jctx, slot, tok, len);
    else remove_class_token(jctx, slot, tok, len);
    JS_FreeCString(ctx, tok);
    return JS_NewBool(ctx, add_it);
}

static JSValue js_cl_replace(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    uint32_t si = class_list_slot_idx(ctx, this_val);
    webr_node_slot_t *slot = jctx ? webr_slab_get_slot(&jctx->env.doc->node_slab, si) : NULL;
    if (!slot || !slot->lxb_node || argc < 2) return JS_FALSE;
    size_t olen = 0, nlen = 0;
    const char *ot = JS_ToCStringLen(ctx, &olen, argv[0]);
    if (!ot) return JS_EXCEPTION;
    const char *nt = JS_ToCStringLen(ctx, &nlen, argv[1]);
    if (!nt) { JS_FreeCString(ctx, ot); return JS_EXCEPTION; }
    webr_str_view_t cur = webr_dom_get_attr((lxb_dom_element_t *)slot->lxb_node, "class");
    bool had = has_class_token(cur.ptr, cur.len, ot, olen);
    if (had) {
        remove_class_token(jctx, slot, ot, olen);
        append_class_token(jctx, slot, nt, nlen);
    }
    JS_FreeCString(ctx, ot);
    JS_FreeCString(ctx, nt);
    return JS_NewBool(ctx, had);
}

static JSValue js_cl_length(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = node_from_slot_idx(jctx, class_list_slot_idx(ctx, this_val));
    if (!n) return JS_NewInt32(ctx, 0);
    webr_str_view_t cur = webr_dom_get_attr((lxb_dom_element_t *)n, "class");
    int32_t count = 0;
    size_t i = 0;
    while (i < cur.len) {
        while (i < cur.len && isspace((unsigned char)cur.ptr[i])) i++;
        if (i < cur.len) {
            count++;
            while (i < cur.len && !isspace((unsigned char)cur.ptr[i])) i++;
        }
    }
    return JS_NewInt32(ctx, count);
}

static JSValue js_cl_to_string(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = node_from_slot_idx(jctx, class_list_slot_idx(ctx, this_val));
    if (!n) return JS_NewString(ctx, "");
    return view_to_js(ctx, webr_dom_get_attr((lxb_dom_element_t *)n, "class"));
}

static const JSCFunctionListEntry js_class_list_funcs[] = {
    JS_CFUNC_DEF("contains", 1, js_cl_contains),
    JS_CFUNC_DEF("add",      1, js_cl_add),
    JS_CFUNC_DEF("remove",   1, js_cl_remove),
    JS_CFUNC_DEF("toggle",   1, js_cl_toggle),
    JS_CFUNC_DEF("replace",  2, js_cl_replace),
    JS_CFUNC_DEF("toString", 0, js_cl_to_string),
    JS_CGETSET_DEF("length", js_cl_length, NULL),
    JS_CGETSET_DEF("value",  js_cl_length, NULL),
};

/* ==========================================================================
 * CSSStyleDeclaration Helper (inline style="..." + getComputedStyle)
 * ========================================================================== */

static void camel_to_kebab(const char *in, char *out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; in[i] && j + 2 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (isupper(c)) {
            if (j > 0) out[j++] = '-';
            out[j++] = (char)tolower(c);
        } else {
            out[j++] = (char)c;
        }
    }
    out[j] = '\0';
}

static bool style_attr_get(const char *style_str, size_t style_len, const char *prop_kebab, webr_sbuf_t *out) {
    size_t plen = strlen(prop_kebab);
    size_t i = 0;
    bool found = false;
    while (i < style_len) {
        while (i < style_len && (isspace((unsigned char)style_str[i]) || style_str[i] == ';')) i++;
        size_t ns = i;
        while (i < style_len && style_str[i] != ':' && style_str[i] != ';') i++;
        if (i >= style_len || style_str[i] != ':') continue;
        size_t ne = i;
        while (ne > ns && isspace((unsigned char)style_str[ne - 1])) ne--;
        i++; /* skip ':' */
        while (i < style_len && isspace((unsigned char)style_str[i])) i++;
        size_t vs = i;
        while (i < style_len && style_str[i] != ';') i++;
        size_t ve = i;
        while (ve > vs && isspace((unsigned char)style_str[ve - 1])) ve--;
        if (ne - ns == plen && strncasecmp(style_str + ns, prop_kebab, plen) == 0) {
            webr_sbuf_clear(out);
            webr_sbuf_append(out, style_str + vs, ve - vs);
            found = true;
        }
    }
    return found;
}

static void style_attr_set(webr_js_ctx_t *jctx, webr_node_slot_t *slot,
                           const char *prop_kebab, const char *val, size_t val_len) {
    webr_str_view_t cur = webr_dom_get_attr((lxb_dom_element_t *)slot->lxb_node, "style");
    size_t plen = strlen(prop_kebab);
    webr_sbuf_t sb;
    webr_sbuf_init(&sb, NULL);
    size_t i = 0;
    while (i < cur.len) {
        while (i < cur.len && (isspace((unsigned char)cur.ptr[i]) || cur.ptr[i] == ';')) i++;
        size_t ds = i;
        while (i < cur.len && cur.ptr[i] != ':' && cur.ptr[i] != ';') i++;
        if (i >= cur.len || cur.ptr[i] != ':') continue;
        size_t ne = i;
        while (ne > ds && isspace((unsigned char)cur.ptr[ne - 1])) ne--;
        while (i < cur.len && cur.ptr[i] != ';') i++;
        size_t de = i;
        if (ne - ds == plen && strncasecmp(cur.ptr + ds, prop_kebab, plen) == 0) {
            continue;
        }
        if (sb.len > 0) webr_sbuf_append_str(&sb, "; ");
        webr_sbuf_append(&sb, cur.ptr + ds, de - ds);
    }
    if (val && val_len > 0) {
        if (sb.len > 0) webr_sbuf_append_str(&sb, "; ");
        webr_sbuf_append(&sb, prop_kebab, plen);
        webr_sbuf_append_str(&sb, ": ");
        webr_sbuf_append(&sb, val, val_len);
    }
    webr_dom_set_attr(jctx->env.doc, slot, "style", 5, sb.data ? sb.data : "", sb.len);
    webr_sbuf_free(&sb);
}

static JSValue js_style_get_prop_val(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || argc < 1) return JS_NewString(ctx, "");
    uint32_t si = (uint32_t)(uintptr_t)JS_GetOpaque(this_val, jctx->classes[WEBR_CLS_STYLE_DECL]);
    lxb_dom_node_t *n = node_from_slot_idx(jctx, si);
    if (!n || n->type != LXB_DOM_NODE_TYPE_ELEMENT) return JS_NewString(ctx, "");
    const char *p = JS_ToCString(ctx, argv[0]);
    if (!p) return JS_EXCEPTION;
    char kebab[128];
    camel_to_kebab(p, kebab, sizeof(kebab));
    JS_FreeCString(ctx, p);
    webr_str_view_t cur = webr_dom_get_attr((lxb_dom_element_t *)n, "style");
    webr_sbuf_t out;
    webr_sbuf_init(&out, NULL);
    JSValue res = style_attr_get(cur.ptr, cur.len, kebab, &out)
        ? str_or_empty(ctx, out.data, out.len)
        : JS_NewString(ctx, "");
    webr_sbuf_free(&out);
    return res;
}

static JSValue js_style_set_prop_val(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || argc < 2) return JS_UNDEFINED;
    uint32_t si = (uint32_t)(uintptr_t)JS_GetOpaque(this_val, jctx->classes[WEBR_CLS_STYLE_DECL]);
    webr_node_slot_t *slot = webr_slab_get_slot(&jctx->env.doc->node_slab, si);
    if (!slot || !slot->lxb_node) return JS_UNDEFINED;
    const char *p = JS_ToCString(ctx, argv[0]);
    if (!p) return JS_EXCEPTION;
    size_t vlen = 0;
    const char *v = JS_ToCStringLen(ctx, &vlen, argv[1]);
    if (!v) { JS_FreeCString(ctx, p); return JS_EXCEPTION; }
    char kebab[128];
    camel_to_kebab(p, kebab, sizeof(kebab));
    style_attr_set(jctx, slot, kebab, v, vlen);
    JS_FreeCString(ctx, p);
    JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}

static JSValue js_style_remove_prop(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || argc < 1) return JS_NewString(ctx, "");
    uint32_t si = (uint32_t)(uintptr_t)JS_GetOpaque(this_val, jctx->classes[WEBR_CLS_STYLE_DECL]);
    webr_node_slot_t *slot = webr_slab_get_slot(&jctx->env.doc->node_slab, si);
    if (!slot || !slot->lxb_node) return JS_NewString(ctx, "");
    const char *p = JS_ToCString(ctx, argv[0]);
    if (!p) return JS_EXCEPTION;
    char kebab[128];
    camel_to_kebab(p, kebab, sizeof(kebab));
    JS_FreeCString(ctx, p);
    style_attr_set(jctx, slot, kebab, "", 0);
    return JS_NewString(ctx, "");
}

static JSValue js_style_get_csstext(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    uint32_t si = jctx ? (uint32_t)(uintptr_t)JS_GetOpaque(this_val, jctx->classes[WEBR_CLS_STYLE_DECL]) : 0;
    lxb_dom_node_t *n = node_from_slot_idx(jctx, si);
    if (!n) return JS_NewString(ctx, "");
    return view_to_js(ctx, webr_dom_get_attr((lxb_dom_element_t *)n, "style"));
}

static JSValue js_style_set_csstext(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    uint32_t si = jctx ? (uint32_t)(uintptr_t)JS_GetOpaque(this_val, jctx->classes[WEBR_CLS_STYLE_DECL]) : 0;
    webr_node_slot_t *slot = jctx ? webr_slab_get_slot(&jctx->env.doc->node_slab, si) : NULL;
    if (!slot || !slot->lxb_node) return JS_UNDEFINED;
    size_t len = 0;
    const char *s = JS_ToCStringLen(ctx, &len, val);
    if (!s) return JS_EXCEPTION;
    webr_dom_set_attr(jctx->env.doc, slot, "style", 5, s, len);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry js_style_decl_funcs[] = {
    JS_CFUNC_DEF("getPropertyValue", 1, js_style_get_prop_val),
    JS_CFUNC_DEF("setProperty",      2, js_style_set_prop_val),
    JS_CFUNC_DEF("removeProperty",   1, js_style_remove_prop),
    JS_CGETSET_DEF("cssText", js_style_get_csstext, js_style_set_csstext),
};

/* Proxy trap helpers so el.style.display = 'none' works seamlessly */
static JSValue js_style_proxy_get(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 2) return JS_UNDEFINED;
    JSValueConst target = argv[0];
    JSValueConst prop = argv[1];
    JSAtom atom = JS_ValueToAtom(ctx, prop);
    if (atom == JS_ATOM_NULL) return JS_UNDEFINED;
    if (JS_HasProperty(ctx, target, atom)) {
        JSValue v = JS_GetProperty(ctx, target, atom);
        JS_FreeAtom(ctx, atom);
        return v;
    }
    const char *pname = JS_AtomToCString(ctx, atom);
    JS_FreeAtom(ctx, atom);
    if (!pname) return JS_UNDEFINED;
    JSValue pv = JS_NewString(ctx, pname);
    JS_FreeCString(ctx, pname);
    JSValue res = js_style_get_prop_val(ctx, target, 1, &pv);
    JS_FreeValue(ctx, pv);
    return res;
}

static JSValue js_style_proxy_set(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 3) return JS_FALSE;
    JSValueConst target = argv[0];
    JSAtom atom = JS_ValueToAtom(ctx, argv[1]);
    if (atom == JS_ATOM_NULL) return JS_FALSE;
    const char *pname = JS_AtomToCString(ctx, atom);
    JS_FreeAtom(ctx, atom);
    if (!pname) return JS_FALSE;
    if (strcmp(pname, "cssText") == 0) {
        JS_FreeCString(ctx, pname);
        JSValue r = js_style_set_csstext(ctx, target, argv[2]);
        if (JS_IsException(r)) return r;
        JS_FreeValue(ctx, r);
        return JS_TRUE;
    }
    JSValue args[2] = { JS_NewString(ctx, pname), argv[2] };
    JS_FreeCString(ctx, pname);
    JSValue r = js_style_set_prop_val(ctx, target, 2, args);
    JS_FreeValue(ctx, args[0]);
    if (JS_IsException(r)) return r;
    JS_FreeValue(ctx, r);
    return JS_TRUE;
}

static JSValue make_style_proxy(webr_js_ctx_t *jctx, uint32_t slot_idx) {
    JSValue target = JS_NewObjectClass(jctx->ctx, jctx->classes[WEBR_CLS_STYLE_DECL]);
    if (JS_IsException(target)) return target;
    JS_SetOpaque(target, (void *)(uintptr_t)slot_idx);
    JSValue handler = JS_NewObject(jctx->ctx);
    JS_SetPropertyStr(jctx->ctx, handler, "get",
                      JS_NewCFunction(jctx->ctx, js_style_proxy_get, "get", 3));
    JS_SetPropertyStr(jctx->ctx, handler, "set",
                      JS_NewCFunction(jctx->ctx, js_style_proxy_set, "set", 4));
    JSValue global = JS_GetGlobalObject(jctx->ctx);
    JSValue proxy_ctor = JS_GetPropertyStr(jctx->ctx, global, "Proxy");
    JS_FreeValue(jctx->ctx, global);
    JSValue pargs[2] = { target, handler };
    JSValue proxy = JS_CallConstructor(jctx->ctx, proxy_ctor, 2, pargs);
    JS_FreeValue(jctx->ctx, proxy_ctor);
    JS_FreeValue(jctx->ctx, target);
    JS_FreeValue(jctx->ctx, handler);
    return proxy;
}

/* ==========================================================================
 * Node.prototype properties & methods
 * ========================================================================== */

static JSValue js_node_type(JSContext *ctx, JSValueConst this_val) {
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    return JS_NewInt32(ctx, n ? (int32_t)n->type : 0);
}

static JSValue js_node_name(JSContext *ctx, JSValueConst this_val) {
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    if (!n) return JS_NewString(ctx, "");
    if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        size_t len = 0;
        const lxb_char_t *name = lxb_dom_element_qualified_name((lxb_dom_element_t *)n, &len);
        char buf[128];
        size_t nlen = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
        for (size_t i = 0; i < nlen; i++) buf[i] = (char)toupper((unsigned char)name[i]);
        return JS_NewStringLen(ctx, buf, nlen);
    }
    if (n->type == LXB_DOM_NODE_TYPE_TEXT) return JS_NewString(ctx, "#text");
    if (n->type == LXB_DOM_NODE_TYPE_COMMENT) return JS_NewString(ctx, "#comment");
    if (n->type == LXB_DOM_NODE_TYPE_DOCUMENT) return JS_NewString(ctx, "#document");
    if (n->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) return JS_NewString(ctx, "#document-fragment");
    return JS_NewString(ctx, "");
}

static JSValue js_node_get_value(JSContext *ctx, JSValueConst this_val) {
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    if (!n) return JS_NULL;
    if (n->type == LXB_DOM_NODE_TYPE_TEXT || n->type == LXB_DOM_NODE_TYPE_COMMENT ||
        n->type == LXB_DOM_NODE_TYPE_CDATA_SECTION) {
        size_t len = 0;
        const lxb_char_t *s = lxb_dom_node_text_content(n, &len);
        return str_or_empty(ctx, (const char *)s, len);
    }
    return JS_NULL;
}

static JSValue js_node_set_value(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *slot = webr_js_unwrap_slot(ctx, this_val);
    if (!jctx || !slot || !slot->lxb_node) return JS_UNDEFINED;
    if (slot->lxb_node->type != LXB_DOM_NODE_TYPE_TEXT &&
        slot->lxb_node->type != LXB_DOM_NODE_TYPE_COMMENT &&
        slot->lxb_node->type != LXB_DOM_NODE_TYPE_CDATA_SECTION) {
        return JS_UNDEFINED;
    }
    size_t len = 0;
    const char *s = JS_ToCStringLen(ctx, &len, val);
    if (!s) return JS_EXCEPTION;
    webr_dom_set_text(jctx->env.doc, slot, s, len);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

static JSValue js_node_get_text_content(JSContext *ctx, JSValueConst this_val) {
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    if (!n || n->type == LXB_DOM_NODE_TYPE_DOCUMENT) return JS_NULL;
    size_t len = 0;
    lxb_char_t *s = lxb_dom_node_text_content(n, &len);
    JSValue res = str_or_empty(ctx, (const char *)s, len);
    if (s) {
        lxb_dom_document_destroy_text(n->owner_document, s);
    }
    return res;
}

static JSValue js_node_set_text_content(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *slot = webr_js_unwrap_slot(ctx, this_val);
    if (!jctx || !slot || !slot->lxb_node ||
        slot->lxb_node->type == LXB_DOM_NODE_TYPE_DOCUMENT) {
        return JS_UNDEFINED;
    }
    size_t len = 0;
    const char *s = JS_IsNull(val) ? "" : JS_ToCStringLen(ctx, &len, val);
    if (!s) return JS_EXCEPTION;
    webr_dom_set_text(jctx->env.doc, slot, s, len);
    if (!JS_IsNull(val)) JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

static JSValue js_node_parent_node(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    return (n && n->parent) ? webr_js_wrap_node(jctx, n->parent) : JS_NULL;
}

static JSValue js_node_parent_element(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    return (n && n->parent && n->parent->type == LXB_DOM_NODE_TYPE_ELEMENT)
        ? webr_js_wrap_node(jctx, n->parent) : JS_NULL;
}

static JSValue js_node_first_child(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    return (n && n->first_child) ? webr_js_wrap_node(jctx, n->first_child) : JS_NULL;
}

static JSValue js_node_last_child(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    return (n && n->last_child) ? webr_js_wrap_node(jctx, n->last_child) : JS_NULL;
}

static JSValue js_node_next_sibling(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    return (n && n->next) ? webr_js_wrap_node(jctx, n->next) : JS_NULL;
}

static JSValue js_node_prev_sibling(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    return (n && n->prev) ? webr_js_wrap_node(jctx, n->prev) : JS_NULL;
}

static JSValue js_node_owner_doc(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    if (!jctx || !n || n->type == LXB_DOM_NODE_TYPE_DOCUMENT) return JS_NULL;
    return JS_DupValue(ctx, jctx->document_obj);
}

static JSValue js_node_is_connected(JSContext *ctx, JSValueConst this_val) {
    webr_node_slot_t *s = webr_js_unwrap_slot(ctx, this_val);
    return JS_NewBool(ctx, s && (s->flags & WEBR_NF_IN_TREE) != 0);
}

static JSValue js_node_child_nodes(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    JSValue arr = JS_NewArray(ctx);
    if (!jctx || !n) return arr;
    uint32_t idx = 0;
    for (lxb_dom_node_t *c = n->first_child; c; c = c->next) {
        JS_SetPropertyUint32(ctx, arr, idx++, webr_js_wrap_node(jctx, c));
    }
    return arr;
}

static JSValue js_node_append_child(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *parent = webr_js_unwrap_node(ctx, this_val);
    lxb_dom_node_t *child = (argc >= 1) ? webr_js_unwrap_node(ctx, argv[0]) : NULL;
    if (!jctx || !parent || !child) return JS_ThrowTypeError(ctx, "appendChild requires Node");
    webr_status_t st = webr_dom_append_child(jctx->env.doc, parent, child);
    if (st != WEBR_OK) return JS_ThrowInternalError(ctx, "appendChild failed (%d)", (int)st);
    return JS_DupValue(ctx, argv[0]);
}

static JSValue js_node_insert_before(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *parent = webr_js_unwrap_node(ctx, this_val);
    lxb_dom_node_t *new_child = (argc >= 1) ? webr_js_unwrap_node(ctx, argv[0]) : NULL;
    lxb_dom_node_t *ref_child = (argc >= 2 && !JS_IsNull(argv[1]) && !JS_IsUndefined(argv[1]))
        ? webr_js_unwrap_node(ctx, argv[1]) : NULL;
    if (!jctx || !parent || !new_child) return JS_ThrowTypeError(ctx, "insertBefore requires Node");
    webr_status_t st = webr_dom_insert_before(jctx->env.doc, parent, new_child, ref_child);
    if (st != WEBR_OK) return JS_ThrowInternalError(ctx, "insertBefore failed (%d)", (int)st);
    return JS_DupValue(ctx, argv[0]);
}

static JSValue js_node_remove_child(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *parent = webr_js_unwrap_node(ctx, this_val);
    lxb_dom_node_t *child = (argc >= 1) ? webr_js_unwrap_node(ctx, argv[0]) : NULL;
    if (!jctx || !parent || !child) return JS_ThrowTypeError(ctx, "removeChild requires Node");
    webr_status_t st = webr_dom_remove_child(jctx->env.doc, parent, child);
    if (st != WEBR_OK) return JS_ThrowInternalError(ctx, "removeChild failed (%d)", (int)st);
    return JS_DupValue(ctx, argv[0]);
}

static JSValue js_node_replace_child(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *parent = webr_js_unwrap_node(ctx, this_val);
    lxb_dom_node_t *new_child = (argc >= 1) ? webr_js_unwrap_node(ctx, argv[0]) : NULL;
    lxb_dom_node_t *old_child = (argc >= 2) ? webr_js_unwrap_node(ctx, argv[1]) : NULL;
    if (!jctx || !parent || !new_child || !old_child) return JS_ThrowTypeError(ctx, "replaceChild requires Nodes");
    webr_status_t st = webr_dom_replace_child(jctx->env.doc, parent, new_child, old_child);
    if (st != WEBR_OK) return JS_ThrowInternalError(ctx, "replaceChild failed (%d)", (int)st);
    return JS_DupValue(ctx, argv[1]);
}

static JSValue js_node_clone(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    if (!jctx || !n) return JS_NULL;
    bool deep = (argc >= 1 && JS_ToBool(ctx, argv[0]) > 0);
    lxb_dom_node_t *copy = lxb_dom_node_clone(n, deep);
    if (!copy) return JS_NULL;
    return webr_js_wrap_node(jctx, copy);
}

static JSValue js_node_contains(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    lxb_dom_node_t *self = webr_js_unwrap_node(ctx, this_val);
    lxb_dom_node_t *other = (argc >= 1) ? webr_js_unwrap_node(ctx, argv[0]) : NULL;
    if (!self || !other) return JS_FALSE;
    for (lxb_dom_node_t *p = other; p; p = p->parent) {
        if (p == self) return JS_TRUE;
    }
    return JS_FALSE;
}

static JSValue js_node_has_children(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    return JS_NewBool(ctx, n && n->first_child != NULL);
}

static JSValue js_node_remove(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    if (jctx && n && n->parent) {
        webr_dom_remove_child(jctx->env.doc, n->parent, n);
    }
    return JS_UNDEFINED;
}

static lxb_dom_node_t *coerce_node_arg(webr_js_ctx_t *jctx, JSValueConst v) {
    lxb_dom_node_t *n = webr_js_unwrap_node(jctx->ctx, v);
    if (n) return n;
    size_t len = 0;
    const char *s = JS_ToCStringLen(jctx->ctx, &len, v);
    if (!s) return NULL;
    lxb_dom_text_t *t = lxb_dom_document_create_text_node(
        lxb_dom_interface_document(jctx->env.doc->lxb_doc), (const lxb_char_t *)s, len);
    JS_FreeCString(jctx->ctx, s);
    return t ? lxb_dom_interface_node(t) : NULL;
}

static JSValue js_node_append(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *parent = webr_js_unwrap_node(ctx, this_val);
    if (!jctx || !parent) return JS_UNDEFINED;
    for (int i = 0; i < argc; i++) {
        lxb_dom_node_t *c = coerce_node_arg(jctx, argv[i]);
        if (c) webr_dom_append_child(jctx->env.doc, parent, c);
    }
    return JS_UNDEFINED;
}

static JSValue js_node_prepend(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *parent = webr_js_unwrap_node(ctx, this_val);
    if (!jctx || !parent) return JS_UNDEFINED;
    lxb_dom_node_t *ref = parent->first_child;
    for (int i = 0; i < argc; i++) {
        lxb_dom_node_t *c = coerce_node_arg(jctx, argv[i]);
        if (c) webr_dom_insert_before(jctx->env.doc, parent, c, ref);
    }
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry js_node_proto_funcs[] = {
    JS_PROP_INT32_DEF("ELEMENT_NODE",                1, JS_PROP_C_W_E),
    JS_PROP_INT32_DEF("TEXT_NODE",                   3, JS_PROP_C_W_E),
    JS_PROP_INT32_DEF("COMMENT_NODE",                8, JS_PROP_C_W_E),
    JS_PROP_INT32_DEF("DOCUMENT_NODE",               9, JS_PROP_C_W_E),
    JS_PROP_INT32_DEF("DOCUMENT_FRAGMENT_NODE",     11, JS_PROP_C_W_E),
    JS_CGETSET_DEF("nodeType",        js_node_type, NULL),
    JS_CGETSET_DEF("nodeName",        js_node_name, NULL),
    JS_CGETSET_DEF("nodeValue",       js_node_get_value, js_node_set_value),
    JS_CGETSET_DEF("textContent",     js_node_get_text_content, js_node_set_text_content),
    JS_CGETSET_DEF("parentNode",      js_node_parent_node, NULL),
    JS_CGETSET_DEF("parentElement",   js_node_parent_element, NULL),
    JS_CGETSET_DEF("firstChild",      js_node_first_child, NULL),
    JS_CGETSET_DEF("lastChild",       js_node_last_child, NULL),
    JS_CGETSET_DEF("nextSibling",     js_node_next_sibling, NULL),
    JS_CGETSET_DEF("previousSibling", js_node_prev_sibling, NULL),
    JS_CGETSET_DEF("ownerDocument",   js_node_owner_doc, NULL),
    JS_CGETSET_DEF("isConnected",     js_node_is_connected, NULL),
    JS_CGETSET_DEF("childNodes",      js_node_child_nodes, NULL),
    JS_CFUNC_DEF("appendChild",   1, js_node_append_child),
    JS_CFUNC_DEF("insertBefore",  2, js_node_insert_before),
    JS_CFUNC_DEF("removeChild",   1, js_node_remove_child),
    JS_CFUNC_DEF("replaceChild",  2, js_node_replace_child),
    JS_CFUNC_DEF("cloneNode",     1, js_node_clone),
    JS_CFUNC_DEF("contains",      1, js_node_contains),
    JS_CFUNC_DEF("hasChildNodes", 0, js_node_has_children),
    JS_CFUNC_DEF("remove",        0, js_node_remove),
    JS_CFUNC_DEF("append",        1, js_node_append),
    JS_CFUNC_DEF("prepend",       1, js_node_prepend),
};

/* ==========================================================================
 * Element.prototype & HTMLElement.prototype + Virtual Geometry
 * ========================================================================== */

static JSValue js_el_tag_name(JSContext *ctx, JSValueConst this_val) {
    return js_node_name(ctx, this_val);
}

static JSValue js_el_get_id(JSContext *ctx, JSValueConst this_val) {
    lxb_dom_element_t *el = unwrap_element(ctx, this_val);
    return el ? view_to_js(ctx, webr_dom_get_attr(el, "id")) : JS_NewString(ctx, "");
}

static JSValue js_el_set_id(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (!jctx || !s) return JS_UNDEFINED;
    size_t len = 0;
    const char *v = JS_ToCStringLen(ctx, &len, val);
    if (!v) return JS_EXCEPTION;
    webr_dom_set_attr(jctx->env.doc, s, "id", 2, v, len);
    JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}

static JSValue js_el_get_class_name(JSContext *ctx, JSValueConst this_val) {
    lxb_dom_element_t *el = unwrap_element(ctx, this_val);
    return el ? view_to_js(ctx, webr_dom_get_attr(el, "class")) : JS_NewString(ctx, "");
}

static JSValue js_el_set_class_name(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (!jctx || !s) return JS_UNDEFINED;
    size_t len = 0;
    const char *v = JS_ToCStringLen(ctx, &len, val);
    if (!v) return JS_EXCEPTION;
    webr_dom_set_attr(jctx->env.doc, s, "class", 5, v, len);
    JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}

static JSValue js_el_class_list(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (!jctx || !s) return JS_UNDEFINED;
    JSValue cl = JS_NewObjectClass(ctx, jctx->classes[WEBR_CLS_CLASS_LIST]);
    if (!JS_IsException(cl)) {
        JS_SetOpaque(cl, (void *)(uintptr_t)s->slot_idx);
    }
    return cl;
}

static JSValue js_el_style(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (!jctx || !s) return JS_UNDEFINED;
    return make_style_proxy(jctx, s->slot_idx);
}

static JSValue js_el_get_attr(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    lxb_dom_element_t *el = unwrap_element(ctx, this_val);
    if (!el || argc < 1) return JS_NULL;
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name) return JS_EXCEPTION;
    bool has = webr_dom_has_attr(el, name);
    JSValue res = has ? view_to_js(ctx, webr_dom_get_attr(el, name)) : JS_NULL;
    JS_FreeCString(ctx, name);
    return res;
}

static JSValue js_el_set_attr(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (!jctx || !s || argc < 2) return JS_UNDEFINED;
    size_t nlen = 0, vlen = 0;
    const char *name = JS_ToCStringLen(ctx, &nlen, argv[0]);
    if (!name) return JS_EXCEPTION;
    const char *val = JS_ToCStringLen(ctx, &vlen, argv[1]);
    if (!val) { JS_FreeCString(ctx, name); return JS_EXCEPTION; }
    webr_dom_set_attr(jctx->env.doc, s, name, nlen, val, vlen);
    JS_FreeCString(ctx, name);
    JS_FreeCString(ctx, val);
    return JS_UNDEFINED;
}

static JSValue js_el_remove_attr(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (!jctx || !s || argc < 1) return JS_UNDEFINED;
    size_t nlen = 0;
    const char *name = JS_ToCStringLen(ctx, &nlen, argv[0]);
    if (!name) return JS_EXCEPTION;
    webr_dom_remove_attr(jctx->env.doc, s, name, nlen);
    JS_FreeCString(ctx, name);
    return JS_UNDEFINED;
}

static JSValue js_el_has_attr(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    lxb_dom_element_t *el = unwrap_element(ctx, this_val);
    if (!el || argc < 1) return JS_FALSE;
    const char *name = JS_ToCString(ctx, argv[0]);
    if (!name) return JS_EXCEPTION;
    bool has = webr_dom_has_attr(el, name);
    JS_FreeCString(ctx, name);
    return JS_NewBool(ctx, has);
}

static JSValue js_el_get_inner_html(JSContext *ctx, JSValueConst this_val) {
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    if (!n) return JS_NewString(ctx, "");
    webr_sbuf_t sb;
    webr_sbuf_init(&sb, NULL);
    webr_dom_serialize_html(n, false, &sb);
    JSValue res = str_or_empty(ctx, sb.data, sb.len);
    webr_sbuf_free(&sb);
    return res;
}

static JSValue js_el_set_inner_html(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_element_t *el = unwrap_element(ctx, this_val);
    if (!jctx || !el) return JS_UNDEFINED;
    size_t len = 0;
    const char *html = JS_IsNull(val) ? "" : JS_ToCStringLen(ctx, &len, val);
    if (!html) return JS_EXCEPTION;
    webr_dom_set_inner_html(jctx->env.doc, el, html, len);
    if (!JS_IsNull(val)) JS_FreeCString(ctx, html);
    return JS_UNDEFINED;
}

static JSValue js_el_get_outer_html(JSContext *ctx, JSValueConst this_val) {
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    if (!n) return JS_NewString(ctx, "");
    webr_sbuf_t sb;
    webr_sbuf_init(&sb, NULL);
    webr_dom_serialize_html(n, true, &sb);
    JSValue res = str_or_empty(ctx, sb.data, sb.len);
    webr_sbuf_free(&sb);
    return res;
}

static JSValue js_el_children(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    JSValue arr = JS_NewArray(ctx);
    if (!jctx || !n) return arr;
    uint32_t idx = 0;
    for (lxb_dom_node_t *c = n->first_child; c; c = c->next) {
        if (c->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            JS_SetPropertyUint32(ctx, arr, idx++, webr_js_wrap_node(jctx, c));
        }
    }
    return arr;
}

static JSValue js_el_first_el_child(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    if (!jctx || !n) return JS_NULL;
    for (lxb_dom_node_t *c = n->first_child; c; c = c->next) {
        if (c->type == LXB_DOM_NODE_TYPE_ELEMENT) return webr_js_wrap_node(jctx, c);
    }
    return JS_NULL;
}

static JSValue js_el_next_el_sibling(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    if (!jctx || !n) return JS_NULL;
    for (lxb_dom_node_t *c = n->next; c; c = c->next) {
        if (c->type == LXB_DOM_NODE_TYPE_ELEMENT) return webr_js_wrap_node(jctx, c);
    }
    return JS_NULL;
}

static JSValue js_el_query_selector(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *scope = webr_js_unwrap_node(ctx, this_val);
    if (!jctx || !scope || argc < 1) return JS_NULL;
    size_t len = 0;
    const char *sel = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!sel) return JS_EXCEPTION;
    webr_node_id_t id = WEBR_NODE_ID_NULL;
    webr_status_t st = webr_dom_query_selector(jctx->env.doc, scope, sel, len, &id);
    JS_FreeCString(ctx, sel);
    if (st != WEBR_OK || id == WEBR_NODE_ID_NULL) return JS_NULL;
    webr_node_slot_t *slot = webr_doc_resolve_id(jctx->env.doc, id);
    return (slot && slot->lxb_node) ? webr_js_wrap_node(jctx, slot->lxb_node) : JS_NULL;
}

static JSValue js_el_query_selector_all(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *scope = webr_js_unwrap_node(ctx, this_val);
    if (!jctx || !scope || argc < 1) return JS_NewArray(ctx);
    size_t len = 0;
    const char *sel = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!sel) return JS_EXCEPTION;
    webr_node_id_t *ids = NULL;
    size_t count = 0;
    webr_status_t st = webr_dom_query_selector_all(jctx->env.doc, scope, sel, len, &ids, &count, 4096);
    JS_FreeCString(ctx, sel);
    JSValue arr = JS_NewArray(ctx);
    if (st == WEBR_OK && ids) {
        uint32_t out_i = 0;
        for (size_t i = 0; i < count; i++) {
            webr_node_slot_t *slot = webr_doc_resolve_id(jctx->env.doc, ids[i]);
            if (slot && slot->lxb_node) {
                JS_SetPropertyUint32(ctx, arr, out_i++, webr_js_wrap_node(jctx, slot->lxb_node));
            }
        }
    }
    free(ids);
    return arr;
}

static JSValue js_el_matches(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *slot = unwrap_element_slot(ctx, this_val);
    if (!jctx || !slot || !slot->lxb_node || argc < 1) return JS_FALSE;
    lxb_dom_node_t *scope = slot->lxb_node->parent ? slot->lxb_node->parent : get_doc_root(jctx);
    if (!scope) return JS_FALSE;
    size_t len = 0;
    const char *sel = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!sel) return JS_EXCEPTION;
    webr_node_id_t self_id = webr_node_id_make(jctx->env.doc->doc_seq, slot->gen, slot->slot_idx);
    webr_node_id_t *ids = NULL;
    size_t count = 0;
    bool matched = false;
    if (webr_dom_query_selector_all(jctx->env.doc, scope, sel, len, &ids, &count, 4096) == WEBR_OK) {
        for (size_t i = 0; i < count; i++) {
            if (ids[i] == self_id) { matched = true; break; }
        }
    }
    free(ids);
    JS_FreeCString(ctx, sel);
    return JS_NewBool(ctx, matched);
}

static JSValue js_el_closest(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *cur = webr_js_unwrap_node(ctx, this_val);
    if (!jctx || !cur || argc < 1) return JS_NULL;
    while (cur && cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        JSValue w = webr_js_wrap_node(jctx, cur);
        JSValue m = js_el_matches(ctx, w, argc, argv);
        bool hit = JS_ToBool(ctx, m) > 0;
        JS_FreeValue(ctx, m);
        if (hit) return w;
        JS_FreeValue(ctx, w);
        cur = cur->parent;
    }
    return JS_NULL;
}

static JSValue js_el_get_hidden(JSContext *ctx, JSValueConst this_val) {
    lxb_dom_element_t *el = unwrap_element(ctx, this_val);
    return JS_NewBool(ctx, el && webr_dom_has_attr(el, "hidden"));
}

static JSValue js_el_set_hidden(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (!jctx || !s) return JS_UNDEFINED;
    if (JS_ToBool(ctx, val) > 0) webr_dom_set_attr(jctx->env.doc, s, "hidden", 6, "", 0);
    else webr_dom_remove_attr(jctx->env.doc, s, "hidden", 6);
    return JS_UNDEFINED;
}

static JSValue js_el_focus(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (jctx && s) {
        webr_node_id_t id = webr_node_id_make(jctx->env.doc->doc_seq, s->gen, s->slot_idx);
        webr_js_dispatch_focus(jctx, id);
    }
    return JS_UNDEFINED;
}

static JSValue js_el_blur(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (jctx && s) {
        webr_node_id_t id = webr_node_id_make(jctx->env.doc->doc_seq, s->gen, s->slot_idx);
        if (jctx->env.doc->active_node_id == id) {
            webr_js_dispatch_focus(jctx, WEBR_NODE_ID_NULL);
        }
    }
    return JS_UNDEFINED;
}

static JSValue js_el_click(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (jctx && s) {
        webr_node_id_t id = webr_node_id_make(jctx->env.doc->doc_seq, s->gen, s->slot_idx);
        bool prevented = false;
        webr_js_dispatch_click(jctx, id, &prevented);
    }
    return JS_UNDEFINED;
}

/* Deterministic Virtual Geometry Stubs (RFC-0002 §3.2) */
static void compute_virtual_rect(webr_js_ctx_t *jctx, webr_node_slot_t *s,
                                 double *x, double *y, double *w, double *h) {
    *x = *y = *w = *h = 0.0;
    if (!jctx || !s || !s->lxb_node || !(s->flags & WEBR_NF_IN_TREE)) {
        return;
    }
    uint16_t st = webr_style_eval_slot(jctx->env.doc, s);
    if (WEBR_STYLE_DISPLAY(st) == WEBR_DISPLAY_NONE || (st & WEBR_STYLE_SUBTREE_PRUNED)) {
        return;
    }
    *x = 0.0;
    *y = (double)(s->slot_idx % 20u) * 32.0;
    if (is_tag(s->lxb_node, "button") || is_tag(s->lxb_node, "input") ||
        is_tag(s->lxb_node, "select") || is_tag(s->lxb_node, "textarea")) {
        *w = 120.0;
        *h = 32.0;
    } else if (is_tag(s->lxb_node, "span") || is_tag(s->lxb_node, "a")) {
        *w = 80.0;
        *h = 20.0;
    } else {
        *w = 1000.0;
        *h = 40.0;
    }
}

static JSValue make_dom_rect(JSContext *ctx, double x, double y, double w, double h) {
    JSValue r = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, r, "x", JS_NewFloat64(ctx, x));
    JS_SetPropertyStr(ctx, r, "y", JS_NewFloat64(ctx, y));
    JS_SetPropertyStr(ctx, r, "width", JS_NewFloat64(ctx, w));
    JS_SetPropertyStr(ctx, r, "height", JS_NewFloat64(ctx, h));
    JS_SetPropertyStr(ctx, r, "top", JS_NewFloat64(ctx, y));
    JS_SetPropertyStr(ctx, r, "left", JS_NewFloat64(ctx, x));
    JS_SetPropertyStr(ctx, r, "right", JS_NewFloat64(ctx, x + w));
    JS_SetPropertyStr(ctx, r, "bottom", JS_NewFloat64(ctx, y + h));
    return r;
}

static JSValue js_el_get_rect(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    double x, y, w, h;
    compute_virtual_rect(jctx, s, &x, &y, &w, &h);
    return make_dom_rect(ctx, x, y, w, h);
}

static JSValue js_el_offset_w(JSContext *ctx, JSValueConst this_val) {
    double x, y, w, h;
    compute_virtual_rect(webr_js_from_ctx(ctx), unwrap_element_slot(ctx, this_val), &x, &y, &w, &h);
    return JS_NewInt32(ctx, (int32_t)w);
}

static JSValue js_el_offset_h(JSContext *ctx, JSValueConst this_val) {
    double x, y, w, h;
    compute_virtual_rect(webr_js_from_ctx(ctx), unwrap_element_slot(ctx, this_val), &x, &y, &w, &h);
    return JS_NewInt32(ctx, (int32_t)h);
}

static JSValue js_el_offset_parent(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (!jctx || !s || !s->lxb_node || !(s->flags & WEBR_NF_IN_TREE)) return JS_NULL;
    uint16_t st = webr_style_eval_slot(jctx->env.doc, s);
    if (WEBR_STYLE_DISPLAY(st) == WEBR_DISPLAY_NONE || is_tag(s->lxb_node, "body")) {
        return JS_NULL;
    }
    lxb_dom_element_t *body = get_body_el(jctx);
    return body ? webr_js_wrap_node(jctx, lxb_dom_interface_node(body)) : JS_NULL;
}

static JSValue js_zero_int(JSContext *ctx, JSValueConst this_val) {
    (void)this_val;
    return JS_NewInt32(ctx, 0);
}

static const JSCFunctionListEntry js_el_proto_funcs[] = {
    JS_CGETSET_DEF("tagName",            js_el_tag_name, NULL),
    JS_CGETSET_DEF("localName",          js_el_tag_name, NULL),
    JS_CGETSET_DEF("id",                 js_el_get_id, js_el_set_id),
    JS_CGETSET_DEF("className",          js_el_get_class_name, js_el_set_class_name),
    JS_CGETSET_DEF("classList",          js_el_class_list, NULL),
    JS_CGETSET_DEF("style",              js_el_style, NULL),
    JS_CGETSET_DEF("innerHTML",          js_el_get_inner_html, js_el_set_inner_html),
    JS_CGETSET_DEF("outerHTML",          js_el_get_outer_html, NULL),
    JS_CGETSET_DEF("innerText",          js_node_get_text_content, js_node_set_text_content),
    JS_CGETSET_DEF("children",           js_el_children, NULL),
    JS_CGETSET_DEF("firstElementChild",  js_el_first_el_child, NULL),
    JS_CGETSET_DEF("nextElementSibling", js_el_next_el_sibling, NULL),
    JS_CGETSET_DEF("hidden",             js_el_get_hidden, js_el_set_hidden),
    JS_CGETSET_DEF("offsetWidth",        js_el_offset_w, NULL),
    JS_CGETSET_DEF("offsetHeight",       js_el_offset_h, NULL),
    JS_CGETSET_DEF("clientWidth",        js_el_offset_w, NULL),
    JS_CGETSET_DEF("clientHeight",       js_el_offset_h, NULL),
    JS_CGETSET_DEF("scrollWidth",        js_el_offset_w, NULL),
    JS_CGETSET_DEF("scrollHeight",       js_el_offset_h, NULL),
    JS_CGETSET_DEF("offsetTop",          js_zero_int, NULL),
    JS_CGETSET_DEF("offsetLeft",         js_zero_int, NULL),
    JS_CGETSET_DEF("scrollTop",          js_zero_int, NULL),
    JS_CGETSET_DEF("scrollLeft",         js_zero_int, NULL),
    JS_CGETSET_DEF("offsetParent",       js_el_offset_parent, NULL),
    JS_CFUNC_DEF("getAttribute",          1, js_el_get_attr),
    JS_CFUNC_DEF("setAttribute",          2, js_el_set_attr),
    JS_CFUNC_DEF("removeAttribute",       1, js_el_remove_attr),
    JS_CFUNC_DEF("hasAttribute",          1, js_el_has_attr),
    JS_CFUNC_DEF("querySelector",         1, js_el_query_selector),
    JS_CFUNC_DEF("querySelectorAll",      1, js_el_query_selector_all),
    JS_CFUNC_DEF("matches",               1, js_el_matches),
    JS_CFUNC_DEF("closest",               1, js_el_closest),
    JS_CFUNC_DEF("focus",                 0, js_el_focus),
    JS_CFUNC_DEF("blur",                  0, js_el_blur),
    JS_CFUNC_DEF("click",                 0, js_el_click),
    JS_CFUNC_DEF("getBoundingClientRect", 0, js_el_get_rect),
};

/* ==========================================================================
 * Form Controls (HTMLInput/TextArea/Select/Option/Form/Anchor/Template)
 * ========================================================================== */

static JSValue js_input_get_value(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (!jctx || !s) return JS_NewString(ctx, "");
    return view_to_js(ctx, webr_dom_get_input_value(jctx->env.doc, s));
}

static JSValue js_input_set_value(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (!jctx || !s) return JS_UNDEFINED;
    size_t len = 0;
    const char *v = JS_ToCStringLen(ctx, &len, val);
    if (!v) return JS_EXCEPTION;
    webr_dom_set_dirty_value(jctx->env.doc, s, v, len);
    JS_FreeCString(ctx, v);
    return JS_UNDEFINED;
}

static JSValue js_input_get_checked(JSContext *ctx, JSValueConst this_val) {
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    return JS_NewBool(ctx, s && webr_dom_get_input_checked(s));
}

static JSValue js_input_set_checked(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (jctx && s) {
        webr_dom_set_checked(jctx->env.doc, s, JS_ToBool(ctx, val) > 0);
    }
    return JS_UNDEFINED;
}

static JSValue js_input_get_type(JSContext *ctx, JSValueConst this_val) {
    lxb_dom_element_t *el = unwrap_element(ctx, this_val);
    if (!el) return JS_NewString(ctx, "text");
    webr_str_view_t t = webr_dom_get_attr(el, "type");
    return (t.len > 0) ? view_to_js(ctx, t) : JS_NewString(ctx, "text");
}

static JSValue js_input_get_name(JSContext *ctx, JSValueConst this_val) {
    lxb_dom_element_t *el = unwrap_element(ctx, this_val);
    return el ? view_to_js(ctx, webr_dom_get_attr(el, "name")) : JS_NewString(ctx, "");
}

static JSValue js_input_get_disabled(JSContext *ctx, JSValueConst this_val) {
    lxb_dom_element_t *el = unwrap_element(ctx, this_val);
    return JS_NewBool(ctx, el && webr_dom_is_disabled(el));
}

static JSValue js_input_set_disabled(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (!jctx || !s) return JS_UNDEFINED;
    if (JS_ToBool(ctx, val) > 0) webr_dom_set_attr(jctx->env.doc, s, "disabled", 8, "", 0);
    else webr_dom_remove_attr(jctx->env.doc, s, "disabled", 8);
    return JS_UNDEFINED;
}

static JSValue js_input_get_form(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *n = webr_js_unwrap_node(ctx, this_val);
    lxb_dom_element_t *form = NULL;
    if (jctx && n && has_ancestor_tag(n, "form", &form)) {
        return webr_js_wrap_node(jctx, lxb_dom_interface_node(form));
    }
    return JS_NULL;
}

static const JSCFunctionListEntry js_input_proto_funcs[] = {
    JS_CGETSET_DEF("value",    js_input_get_value, js_input_set_value),
    JS_CGETSET_DEF("checked",  js_input_get_checked, js_input_set_checked),
    JS_CGETSET_DEF("type",     js_input_get_type, NULL),
    JS_CGETSET_DEF("name",     js_input_get_name, NULL),
    JS_CGETSET_DEF("disabled", js_input_get_disabled, js_input_set_disabled),
    JS_CGETSET_DEF("form",     js_input_get_form, NULL),
};

static JSValue js_option_get_selected(JSContext *ctx, JSValueConst this_val) {
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    return JS_NewBool(ctx, s && webr_dom_get_option_selected(s));
}

static JSValue js_option_set_selected(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    webr_node_slot_t *s = unwrap_element_slot(ctx, this_val);
    if (jctx && s) {
        webr_dom_set_selected(jctx->env.doc, s, JS_ToBool(ctx, val) > 0);
    }
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry js_option_proto_funcs[] = {
    JS_CGETSET_DEF("value",    js_input_get_value, js_input_set_value),
    JS_CGETSET_DEF("selected", js_option_get_selected, js_option_set_selected),
    JS_CGETSET_DEF("disabled", js_input_get_disabled, js_input_set_disabled),
};

static JSValue js_form_reset(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_element_t *el = unwrap_element(ctx, this_val);
    if (jctx && el) {
        webr_dom_reset_form(jctx->env.doc, el);
    }
    return JS_UNDEFINED;
}

static JSValue js_form_submit(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_element_t *el = unwrap_element(ctx, this_val);
    if (!jctx || !el) return JS_UNDEFINED;
    webr_str_view_t act = webr_dom_get_attr(el, "action");
    webr_str_view_t mth = webr_dom_get_attr(el, "method");
    webr_parsed_url_t pu;
    const char *raw = (act.len > 0) ? act.ptr : (jctx->current_url ? jctx->current_url : "");
    if (webr_url_parse(raw, jctx->current_url, &pu)) {
        webr_js_nav_intent_free(&jctx->nav_intent);
        jctx->nav_intent.pending = true;
        jctx->nav_intent.url = strdup(pu.href);
        jctx->nav_intent.method = strdup(mth.len > 0 ? mth.ptr : "GET");
        webr_url_free(&pu);
    }
    return JS_UNDEFINED;
}

static const JSCFunctionListEntry js_form_proto_funcs[] = {
    JS_CFUNC_DEF("reset",         0, js_form_reset),
    JS_CFUNC_DEF("submit",        0, js_form_submit),
    JS_CFUNC_DEF("requestSubmit", 0, js_form_submit),
};

static JSValue js_anchor_get_href(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_element_t *el = unwrap_element(ctx, this_val);
    if (!el) return JS_NewString(ctx, "");
    webr_str_view_t h = webr_dom_get_attr(el, "href");
    if (h.len == 0) return JS_NewString(ctx, "");
    char *raw = (char *)malloc(h.len + 1);
    if (!raw) return JS_NewString(ctx, "");
    memcpy(raw, h.ptr, h.len);
    raw[h.len] = '\0';
    webr_parsed_url_t pu;
    JSValue res = webr_url_parse(raw, jctx ? jctx->current_url : NULL, &pu)
        ? JS_NewString(ctx, pu.href)
        : JS_NewStringLen(ctx, raw, h.len);
    if (pu.href) webr_url_free(&pu);
    free(raw);
    return res;
}

static const JSCFunctionListEntry js_anchor_proto_funcs[] = {
    JS_CGETSET_DEF("href", js_anchor_get_href, NULL),
};

static JSValue js_template_content(JSContext *ctx, JSValueConst this_val) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_element_t *el = unwrap_element(ctx, this_val);
    if (!jctx || !el || !is_tag(lxb_dom_interface_node(el), "template")) {
        return JS_NULL;
    }
    lxb_html_template_element_t *tmpl = (lxb_html_template_element_t *)el;
    if (!tmpl->content) return JS_NULL;
    return webr_js_wrap_node(jctx, lxb_dom_interface_node(tmpl->content));
}

static const JSCFunctionListEntry js_template_proto_funcs[] = {
    JS_CGETSET_DEF("content", js_template_content, NULL),
};

/* ==========================================================================
 * Document.prototype
 * ========================================================================== */

static JSValue js_doc_element(JSContext *ctx, JSValueConst this_val) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_element_t *el = get_html_el(jctx);
    return el ? webr_js_wrap_node(jctx, lxb_dom_interface_node(el)) : JS_NULL;
}

static JSValue js_doc_head(JSContext *ctx, JSValueConst this_val) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_element_t *el = get_head_el(jctx);
    return el ? webr_js_wrap_node(jctx, lxb_dom_interface_node(el)) : JS_NULL;
}

static JSValue js_doc_body(JSContext *ctx, JSValueConst this_val) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_element_t *el = get_body_el(jctx);
    return el ? webr_js_wrap_node(jctx, lxb_dom_interface_node(el)) : JS_NULL;
}

static JSValue js_doc_default_view(JSContext *ctx, JSValueConst this_val) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    return jctx ? JS_DupValue(ctx, jctx->window_obj) : JS_NULL;
}

static JSValue js_doc_active_element(JSContext *ctx, JSValueConst this_val) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.doc) return JS_NULL;
    if (jctx->env.doc->active_node_id != WEBR_NODE_ID_NULL) {
        webr_node_slot_t *s = webr_doc_resolve_id(jctx->env.doc, jctx->env.doc->active_node_id);
        if (s && s->lxb_node && (s->flags & WEBR_NF_IN_TREE)) {
            return webr_js_wrap_node(jctx, s->lxb_node);
        }
    }
    lxb_dom_element_t *body = get_body_el(jctx);
    return body ? webr_js_wrap_node(jctx, lxb_dom_interface_node(body)) : JS_NULL;
}

static JSValue js_doc_get_title(JSContext *ctx, JSValueConst this_val) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.doc || !jctx->env.doc->lxb_doc) return JS_NewString(ctx, "");
    size_t len = 0;
    const lxb_char_t *t = lxb_html_document_title(jctx->env.doc->lxb_doc, &len);
    return str_or_empty(ctx, (const char *)t, len);
}

static JSValue js_doc_set_title(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.doc || !jctx->env.doc->lxb_doc) return JS_UNDEFINED;
    size_t len = 0;
    const char *s = JS_ToCStringLen(ctx, &len, val);
    if (!s) return JS_EXCEPTION;
    lxb_html_document_title_set(jctx->env.doc->lxb_doc, (const lxb_char_t *)s, len);
    JS_FreeCString(ctx, s);
    return JS_UNDEFINED;
}

static JSValue js_doc_url(JSContext *ctx, JSValueConst this_val) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    return JS_NewString(ctx, (jctx && jctx->current_url) ? jctx->current_url : "about:blank");
}

static JSValue js_doc_compat_mode(JSContext *ctx, JSValueConst this_val) {
    (void)this_val;
    return JS_NewString(ctx, "CSS1Compat");
}

static JSValue js_doc_create_element(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.doc || argc < 1) return JS_NULL;
    size_t len = 0;
    const char *tag = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!tag) return JS_EXCEPTION;
    lxb_dom_element_t *el = lxb_dom_document_create_element(
        lxb_dom_interface_document(jctx->env.doc->lxb_doc),
        (const lxb_char_t *)tag, len, NULL);
    JS_FreeCString(ctx, tag);
    return el ? webr_js_wrap_node(jctx, lxb_dom_interface_node(el)) : JS_NULL;
}

static JSValue js_doc_create_element_ns(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.doc || argc < 2) return JS_NULL;
    size_t nslen = 0, tlen = 0;
    const char *ns = JS_IsNull(argv[0]) ? "" : JS_ToCStringLen(ctx, &nslen, argv[0]);
    if (!ns) return JS_EXCEPTION;
    const char *tag = JS_ToCStringLen(ctx, &tlen, argv[1]);
    if (!tag) {
        if (!JS_IsNull(argv[0])) JS_FreeCString(ctx, ns);
        return JS_EXCEPTION;
    }
    lxb_dom_element_t *el = lxb_dom_document_create_element(
        lxb_dom_interface_document(jctx->env.doc->lxb_doc),
        (const lxb_char_t *)tag, tlen, NULL);
    (void)ns; (void)nslen;
    if (!JS_IsNull(argv[0])) JS_FreeCString(ctx, ns);
    JS_FreeCString(ctx, tag);
    return el ? webr_js_wrap_node(jctx, lxb_dom_interface_node(el)) : JS_NULL;
}

static JSValue js_doc_create_text(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.doc) return JS_NULL;
    size_t len = 0;
    const char *s = (argc >= 1) ? JS_ToCStringLen(ctx, &len, argv[0]) : "";
    if (!s) return JS_EXCEPTION;
    lxb_dom_text_t *t = lxb_dom_document_create_text_node(
        lxb_dom_interface_document(jctx->env.doc->lxb_doc),
        (const lxb_char_t *)s, len);
    if (argc >= 1) JS_FreeCString(ctx, s);
    return t ? webr_js_wrap_node(jctx, lxb_dom_interface_node(t)) : JS_NULL;
}

static JSValue js_doc_create_comment(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.doc) return JS_NULL;
    size_t len = 0;
    const char *s = (argc >= 1) ? JS_ToCStringLen(ctx, &len, argv[0]) : "";
    if (!s) return JS_EXCEPTION;
    lxb_dom_comment_t *c = lxb_dom_document_create_comment(
        lxb_dom_interface_document(jctx->env.doc->lxb_doc),
        (const lxb_char_t *)s, len);
    if (argc >= 1) JS_FreeCString(ctx, s);
    return c ? webr_js_wrap_node(jctx, lxb_dom_interface_node(c)) : JS_NULL;
}

static JSValue js_doc_create_fragment(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.doc) return JS_NULL;
    lxb_dom_document_fragment_t *f = lxb_dom_document_create_document_fragment(
        lxb_dom_interface_document(jctx->env.doc->lxb_doc));
    return f ? webr_js_wrap_node(jctx, lxb_dom_interface_node(f)) : JS_NULL;
}

static JSValue js_doc_get_by_id(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || !jctx->env.doc || argc < 1) return JS_NULL;
    size_t len = 0;
    const char *id = JS_ToCStringLen(ctx, &len, argv[0]);
    if (!id) return JS_EXCEPTION;
    lxb_dom_node_t *root = get_doc_root(jctx);
    lxb_dom_node_t *found = NULL;
    if (root) {
        for (lxb_dom_node_t *cur = root->first_child; cur;) {
            if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
                webr_str_view_t aid = webr_dom_get_attr((lxb_dom_element_t *)cur, "id");
                if (aid.len == len && len > 0 && memcmp(aid.ptr, id, len) == 0) {
                    found = cur;
                    break;
                }
            }
            if (cur->first_child) { cur = cur->first_child; continue; }
            while (cur != root && !cur->next) cur = cur->parent;
            if (cur == root) break;
            cur = cur->next;
        }
    }
    JS_FreeCString(ctx, id);
    return found ? webr_js_wrap_node(jctx, found) : JS_NULL;
}

static JSValue js_doc_query_selector(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *root = get_doc_root(jctx);
    if (!jctx || !root || argc < 1) return JS_NULL;
    JSValue w = webr_js_wrap_node(jctx, root);
    JSValue r = js_el_query_selector(ctx, w, argc, argv);
    JS_FreeValue(ctx, w);
    return r;
}

static JSValue js_doc_query_selector_all(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    lxb_dom_node_t *root = get_doc_root(jctx);
    if (!jctx || !root || argc < 1) return JS_NewArray(ctx);
    JSValue w = webr_js_wrap_node(jctx, root);
    JSValue r = js_el_query_selector_all(ctx, w, argc, argv);
    JS_FreeValue(ctx, w);
    return r;
}

static const JSCFunctionListEntry js_doc_proto_funcs[] = {
    JS_CGETSET_DEF("documentElement", js_doc_element, NULL),
    JS_CGETSET_DEF("head",            js_doc_head, NULL),
    JS_CGETSET_DEF("body",            js_doc_body, NULL),
    JS_CGETSET_DEF("defaultView",     js_doc_default_view, NULL),
    JS_CGETSET_DEF("activeElement",   js_doc_active_element, NULL),
    JS_CGETSET_DEF("title",           js_doc_get_title, js_doc_set_title),
    JS_CGETSET_DEF("URL",             js_doc_url, NULL),
    JS_CGETSET_DEF("documentURI",     js_doc_url, NULL),
    JS_CGETSET_DEF("compatMode",      js_doc_compat_mode, NULL),
    JS_CFUNC_DEF("createElement",         1, js_doc_create_element),
    JS_CFUNC_DEF("createElementNS",       2, js_doc_create_element_ns),
    JS_CFUNC_DEF("createTextNode",        1, js_doc_create_text),
    JS_CFUNC_DEF("createComment",         1, js_doc_create_comment),
    JS_CFUNC_DEF("createDocumentFragment",0, js_doc_create_fragment),
    JS_CFUNC_DEF("getElementById",        1, js_doc_get_by_id),
    JS_CFUNC_DEF("querySelector",         1, js_doc_query_selector),
    JS_CFUNC_DEF("querySelectorAll",      1, js_doc_query_selector_all),
};

/* ==========================================================================
 * Window Stubs: getComputedStyle, IntersectionObserver, ResizeObserver
 * ========================================================================== */

static JSValue js_get_computed_style(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue obj = JS_NewObject(ctx);
    webr_node_slot_t *s = (argc >= 1) ? unwrap_element_slot(ctx, argv[0]) : NULL;
    const char *disp = "block", *vis = "visible", *op = "1", *pe = "auto", *cv = "visible", *cur = "auto";
    if (jctx && s && s->lxb_node && (s->flags & WEBR_NF_IN_TREE)) {
        uint16_t st = webr_style_eval_slot(jctx->env.doc, s);
        switch (WEBR_STYLE_DISPLAY(st)) {
        case WEBR_DISPLAY_NONE:     disp = "none"; break;
        case WEBR_DISPLAY_CONTENTS: disp = "contents"; break;
        case WEBR_DISPLAY_INLINE:   disp = "inline"; break;
        default:                    disp = "block"; break;
        }
        switch (WEBR_STYLE_VIS(st)) {
        case WEBR_VIS_HIDDEN:   vis = "hidden"; break;
        case WEBR_VIS_COLLAPSE: vis = "collapse"; break;
        default:                vis = "visible"; break;
        }
        if (st & WEBR_STYLE_OPACITY_ZERO)       op = "0";
        if (st & WEBR_STYLE_POINTER_NONE)       pe = "none";
        if (st & WEBR_STYLE_CONTENT_VIS_HIDDEN) cv = "hidden";
        if (st & WEBR_STYLE_CURSOR_POINTER)     cur = "pointer";
    }
    JS_SetPropertyStr(ctx, obj, "display", JS_NewString(ctx, disp));
    JS_SetPropertyStr(ctx, obj, "visibility", JS_NewString(ctx, vis));
    JS_SetPropertyStr(ctx, obj, "opacity", JS_NewString(ctx, op));
    JS_SetPropertyStr(ctx, obj, "pointerEvents", JS_NewString(ctx, pe));
    JS_SetPropertyStr(ctx, obj, "contentVisibility", JS_NewString(ctx, cv));
    JS_SetPropertyStr(ctx, obj, "cursor", JS_NewString(ctx, cur));
    JS_SetPropertyStr(ctx, obj, "position", JS_NewString(ctx, "static"));
    JS_SetPropertyStr(ctx, obj, "overflow", JS_NewString(ctx, "visible"));
    JS_SetPropertyStr(ctx, obj, "boxSizing", JS_NewString(ctx, "content-box"));
    JS_SetPropertyStr(ctx, obj, "transform", JS_NewString(ctx, "none"));
    JS_SetPropertyStr(ctx, obj, "zIndex", JS_NewString(ctx, "auto"));
    return obj;
}

static JSValue js_observer_deliver_cb(JSContext *ctx, int argc, JSValueConst *argv) {
    if (argc < 3) return JS_UNDEFINED;
    JSValue ret = JS_Call(ctx, argv[0], argv[1], 1, &argv[2]);
    if (JS_IsException(ret)) {
        webr_js_record_exception(webr_js_from_ctx(ctx), "Observer");
    } else {
        JS_FreeValue(ctx, ret);
    }
    return JS_UNDEFINED;
}

static JSValue js_io_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    (void)new_target;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue obj = JS_NewObjectClass(ctx, jctx->classes[WEBR_CLS_INTERSECTION_OBSERVER]);
    if (argc >= 1) JS_SetPropertyStr(ctx, obj, "_cb", JS_DupValue(ctx, argv[0]));
    return obj;
}

static JSValue js_io_observe(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || argc < 1) return JS_UNDEFINED;
    JSValue cb = JS_GetPropertyStr(ctx, this_val, "_cb");
    if (!JS_IsFunction(ctx, cb)) { JS_FreeValue(ctx, cb); return JS_UNDEFINED; }
    webr_node_slot_t *s = unwrap_element_slot(ctx, argv[0]);
    double x, y, w, h;
    compute_virtual_rect(jctx, s, &x, &y, &w, &h);
    bool vis = (w > 0.0 && h > 0.0);
    JSValue entry = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, entry, "target", JS_DupValue(ctx, argv[0]));
    JS_SetPropertyStr(ctx, entry, "isIntersecting", JS_NewBool(ctx, vis));
    JS_SetPropertyStr(ctx, entry, "intersectionRatio", JS_NewFloat64(ctx, vis ? 1.0 : 0.0));
    JS_SetPropertyStr(ctx, entry, "boundingClientRect", make_dom_rect(ctx, x, y, w, h));
    JS_SetPropertyStr(ctx, entry, "intersectionRect", make_dom_rect(ctx, x, y, w, h));
    JS_SetPropertyStr(ctx, entry, "rootBounds", make_dom_rect(ctx, 0, 0, 1280, 800));
    JS_SetPropertyStr(ctx, entry, "time", JS_NewFloat64(ctx, webr_now_coarsened_ms(jctx->origin_us)));
    JSValue arr = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, arr, 0, entry);
    JSValueConst jargs[3] = { cb, this_val, arr };
    JS_EnqueueJob(ctx, js_observer_deliver_cb, 3, jargs);
    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, cb);
    return JS_UNDEFINED;
}

static JSValue js_ro_ctor(JSContext *ctx, JSValueConst new_target, int argc, JSValueConst *argv) {
    (void)new_target;
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    JSValue obj = JS_NewObjectClass(ctx, jctx->classes[WEBR_CLS_RESIZE_OBSERVER]);
    if (argc >= 1) JS_SetPropertyStr(ctx, obj, "_cb", JS_DupValue(ctx, argv[0]));
    return obj;
}

static JSValue js_ro_observe(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    webr_js_ctx_t *jctx = webr_js_from_ctx(ctx);
    if (!jctx || argc < 1) return JS_UNDEFINED;
    JSValue cb = JS_GetPropertyStr(ctx, this_val, "_cb");
    if (!JS_IsFunction(ctx, cb)) { JS_FreeValue(ctx, cb); return JS_UNDEFINED; }
    webr_node_slot_t *s = unwrap_element_slot(ctx, argv[0]);
    double x, y, w, h;
    compute_virtual_rect(jctx, s, &x, &y, &w, &h);
    JSValue entry = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, entry, "target", JS_DupValue(ctx, argv[0]));
    JS_SetPropertyStr(ctx, entry, "contentRect", make_dom_rect(ctx, 0, 0, w, h));
    JSValue arr = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, arr, 0, entry);
    JSValueConst jargs[3] = { cb, this_val, arr };
    JS_EnqueueJob(ctx, js_observer_deliver_cb, 3, jargs);
    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, cb);
    return JS_UNDEFINED;
}

static JSValue js_noop(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)ctx; (void)this_val; (void)argc; (void)argv;
    return JS_UNDEFINED;
}

static JSValue js_empty_array(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    return JS_NewArray(ctx);
}

/* ==========================================================================
 * Module Initialization
 * ========================================================================== */

static bool register_node_class(webr_js_ctx_t *jctx, int cls_idx, const char *name,
                                JSClassGCMark *mark_fn, JSValueConst parent_proto,
                                const JSCFunctionListEntry *funcs, int funcs_len) {
    JSClassDef def;
    memset(&def, 0, sizeof(def));
    def.class_name = name;
    def.finalizer = node_finalizer;
    def.gc_mark = mark_fn ? mark_fn : node_gc_mark;
    if (JS_NewClass(jctx->rt, jctx->classes[cls_idx], &def) < 0) {
        return false;
    }
    JSValue proto = JS_NewObjectProto(jctx->ctx, parent_proto);
    if (JS_IsException(proto)) {
        return false;
    }
    if (funcs && funcs_len > 0) {
        JS_SetPropertyFunctionList(jctx->ctx, proto, funcs, funcs_len);
    }
    JS_SetClassProto(jctx->ctx, jctx->classes[cls_idx], proto);
    jctx->protos[cls_idx] = JS_DupValue(jctx->ctx, proto);
    return true;
}

bool webr_js_init_dom(webr_js_ctx_t *jctx) {
    JSClassDef cl_def = { .class_name = "DOMTokenList" };
    JSClassDef st_def = { .class_name = "CSSStyleDeclaration" };
    JSClassDef io_def = { .class_name = "IntersectionObserver" };
    JSClassDef ro_def = { .class_name = "ResizeObserver" };
    JS_NewClass(jctx->rt, jctx->classes[WEBR_CLS_CLASS_LIST], &cl_def);
    JS_NewClass(jctx->rt, jctx->classes[WEBR_CLS_STYLE_DECL], &st_def);
    JS_NewClass(jctx->rt, jctx->classes[WEBR_CLS_INTERSECTION_OBSERVER], &io_def);
    JS_NewClass(jctx->rt, jctx->classes[WEBR_CLS_RESIZE_OBSERVER], &ro_def);

    JSValue cl_proto = JS_NewObject(jctx->ctx);
    JS_SetPropertyFunctionList(jctx->ctx, cl_proto, js_class_list_funcs,
                               (int)(sizeof(js_class_list_funcs) / sizeof(js_class_list_funcs[0])));
    JS_SetClassProto(jctx->ctx, jctx->classes[WEBR_CLS_CLASS_LIST], cl_proto);
    jctx->protos[WEBR_CLS_CLASS_LIST] = JS_DupValue(jctx->ctx, cl_proto);

    JSValue st_proto = JS_NewObject(jctx->ctx);
    JS_SetPropertyFunctionList(jctx->ctx, st_proto, js_style_decl_funcs,
                               (int)(sizeof(js_style_decl_funcs) / sizeof(js_style_decl_funcs[0])));
    JS_SetClassProto(jctx->ctx, jctx->classes[WEBR_CLS_STYLE_DECL], st_proto);
    jctx->protos[WEBR_CLS_STYLE_DECL] = JS_DupValue(jctx->ctx, st_proto);

    JSValue et_proto = jctx->protos[WEBR_CLS_EVENT_TARGET];
    if (!register_node_class(jctx, WEBR_CLS_NODE, "Node", node_gc_mark, et_proto,
                             js_node_proto_funcs,
                             (int)(sizeof(js_node_proto_funcs) / sizeof(js_node_proto_funcs[0])))) {
        return false;
    }
    JSValue node_proto = jctx->protos[WEBR_CLS_NODE];
    register_node_class(jctx, WEBR_CLS_DOCUMENT, "Document", document_gc_mark, node_proto,
                        js_doc_proto_funcs,
                        (int)(sizeof(js_doc_proto_funcs) / sizeof(js_doc_proto_funcs[0])));
    register_node_class(jctx, WEBR_CLS_DOC_FRAGMENT, "DocumentFragment", node_gc_mark, node_proto, NULL, 0);
    register_node_class(jctx, WEBR_CLS_TEXT, "Text", node_gc_mark, node_proto, NULL, 0);
    register_node_class(jctx, WEBR_CLS_COMMENT, "Comment", node_gc_mark, node_proto, NULL, 0);
    register_node_class(jctx, WEBR_CLS_ELEMENT, "Element", node_gc_mark, node_proto,
                        js_el_proto_funcs,
                        (int)(sizeof(js_el_proto_funcs) / sizeof(js_el_proto_funcs[0])));
    register_node_class(jctx, WEBR_CLS_HTML_ELEMENT, "HTMLElement", node_gc_mark,
                        jctx->protos[WEBR_CLS_ELEMENT], NULL, 0);
    JSValue html_proto = jctx->protos[WEBR_CLS_HTML_ELEMENT];
    register_node_class(jctx, WEBR_CLS_HTML_INPUT, "HTMLInputElement", node_gc_mark, html_proto,
                        js_input_proto_funcs,
                        (int)(sizeof(js_input_proto_funcs) / sizeof(js_input_proto_funcs[0])));
    register_node_class(jctx, WEBR_CLS_HTML_TEXTAREA, "HTMLTextAreaElement", node_gc_mark, html_proto,
                        js_input_proto_funcs,
                        (int)(sizeof(js_input_proto_funcs) / sizeof(js_input_proto_funcs[0])));
    register_node_class(jctx, WEBR_CLS_HTML_SELECT, "HTMLSelectElement", node_gc_mark, html_proto,
                        js_input_proto_funcs,
                        (int)(sizeof(js_input_proto_funcs) / sizeof(js_input_proto_funcs[0])));
    register_node_class(jctx, WEBR_CLS_HTML_OPTION, "HTMLOptionElement", node_gc_mark, html_proto,
                        js_option_proto_funcs,
                        (int)(sizeof(js_option_proto_funcs) / sizeof(js_option_proto_funcs[0])));
    register_node_class(jctx, WEBR_CLS_HTML_FORM, "HTMLFormElement", node_gc_mark, html_proto,
                        js_form_proto_funcs,
                        (int)(sizeof(js_form_proto_funcs) / sizeof(js_form_proto_funcs[0])));
    register_node_class(jctx, WEBR_CLS_HTML_BUTTON, "HTMLButtonElement", node_gc_mark, html_proto,
                        js_input_proto_funcs,
                        (int)(sizeof(js_input_proto_funcs) / sizeof(js_input_proto_funcs[0])));
    register_node_class(jctx, WEBR_CLS_HTML_ANCHOR, "HTMLAnchorElement", node_gc_mark, html_proto,
                        js_anchor_proto_funcs,
                        (int)(sizeof(js_anchor_proto_funcs) / sizeof(js_anchor_proto_funcs[0])));
    register_node_class(jctx, WEBR_CLS_HTML_TEMPLATE, "HTMLTemplateElement", node_gc_mark, html_proto,
                        js_template_proto_funcs,
                        (int)(sizeof(js_template_proto_funcs) / sizeof(js_template_proto_funcs[0])));

    /* Create document singleton */
    jctx->document_obj = JS_NewObjectClass(jctx->ctx, jctx->classes[WEBR_CLS_DOCUMENT]);
    lxb_dom_node_t *doc_node = get_doc_root(jctx);
    if (doc_node) {
        webr_node_slot_t *ds = webr_doc_slot_for_lxb(jctx->env.doc, doc_node);
        if (ds) {
            ds->flags |= WEBR_NF_IN_TREE;
            JS_SetOpaque(jctx->document_obj, (void *)(uintptr_t)ds->slot_idx);
            ds->js_wrapper = JS_VALUE_GET_PTR(jctx->document_obj);
        }
    }

    JSValue global = JS_GetGlobalObject(jctx->ctx);
    JS_SetPropertyStr(jctx->ctx, global, "document", JS_DupValue(jctx->ctx, jctx->document_obj));
    JS_SetPropertyStr(jctx->ctx, global, "getComputedStyle",
                      JS_NewCFunction(jctx->ctx, js_get_computed_style, "getComputedStyle", 1));

    /* Expose constructors for React/Vue instanceof checks & native value descriptor */
    static const struct { const char *name; int cls; } ctors[] = {
        { "Node",                WEBR_CLS_NODE },
        { "Element",             WEBR_CLS_ELEMENT },
        { "HTMLElement",         WEBR_CLS_HTML_ELEMENT },
        { "HTMLInputElement",    WEBR_CLS_HTML_INPUT },
        { "HTMLTextAreaElement", WEBR_CLS_HTML_TEXTAREA },
        { "HTMLSelectElement",   WEBR_CLS_HTML_SELECT },
        { "HTMLOptionElement",   WEBR_CLS_HTML_OPTION },
        { "HTMLFormElement",     WEBR_CLS_HTML_FORM },
        { "HTMLButtonElement",   WEBR_CLS_HTML_BUTTON },
        { "HTMLAnchorElement",   WEBR_CLS_HTML_ANCHOR },
        { "HTMLTemplateElement", WEBR_CLS_HTML_TEMPLATE },
        { "Document",            WEBR_CLS_DOCUMENT },
        { "DocumentFragment",    WEBR_CLS_DOC_FRAGMENT },
        { "Text",                WEBR_CLS_TEXT },
        { "Comment",             WEBR_CLS_COMMENT },
    };
    for (size_t i = 0; i < sizeof(ctors) / sizeof(ctors[0]); i++) {
        JSValue cfn = JS_NewCFunction2(jctx->ctx, js_noop, ctors[i].name, 0, JS_CFUNC_constructor, 0);
        JS_SetConstructor(jctx->ctx, cfn, jctx->protos[ctors[i].cls]);
        JS_SetPropertyStr(jctx->ctx, global, ctors[i].name, cfn);
    }

    /* IntersectionObserver */
    JSValue io_proto = JS_NewObject(jctx->ctx);
    JS_SetPropertyStr(jctx->ctx, io_proto, "observe", JS_NewCFunction(jctx->ctx, js_io_observe, "observe", 1));
    JS_SetPropertyStr(jctx->ctx, io_proto, "unobserve", JS_NewCFunction(jctx->ctx, js_noop, "unobserve", 1));
    JS_SetPropertyStr(jctx->ctx, io_proto, "disconnect", JS_NewCFunction(jctx->ctx, js_noop, "disconnect", 0));
    JS_SetPropertyStr(jctx->ctx, io_proto, "takeRecords", JS_NewCFunction(jctx->ctx, js_empty_array, "takeRecords", 0));
    JS_SetClassProto(jctx->ctx, jctx->classes[WEBR_CLS_INTERSECTION_OBSERVER], io_proto);
    jctx->protos[WEBR_CLS_INTERSECTION_OBSERVER] = JS_DupValue(jctx->ctx, io_proto);
    JSValue io_ctor = JS_NewCFunction2(jctx->ctx, js_io_ctor, "IntersectionObserver", 1, JS_CFUNC_constructor, 0);
    JS_SetConstructor(jctx->ctx, io_ctor, io_proto);
    JS_SetPropertyStr(jctx->ctx, global, "IntersectionObserver", io_ctor);

    /* ResizeObserver */
    JSValue ro_proto = JS_NewObject(jctx->ctx);
    JS_SetPropertyStr(jctx->ctx, ro_proto, "observe", JS_NewCFunction(jctx->ctx, js_ro_observe, "observe", 1));
    JS_SetPropertyStr(jctx->ctx, ro_proto, "unobserve", JS_NewCFunction(jctx->ctx, js_noop, "unobserve", 1));
    JS_SetPropertyStr(jctx->ctx, ro_proto, "disconnect", JS_NewCFunction(jctx->ctx, js_noop, "disconnect", 0));
    JS_SetClassProto(jctx->ctx, jctx->classes[WEBR_CLS_RESIZE_OBSERVER], ro_proto);
    jctx->protos[WEBR_CLS_RESIZE_OBSERVER] = JS_DupValue(jctx->ctx, ro_proto);
    JSValue ro_ctor = JS_NewCFunction2(jctx->ctx, js_ro_ctor, "ResizeObserver", 1, JS_CFUNC_constructor, 0);
    JS_SetConstructor(jctx->ctx, ro_ctor, ro_proto);
    JS_SetPropertyStr(jctx->ctx, global, "ResizeObserver", ro_ctor);

    JS_FreeValue(jctx->ctx, global);
    return true;
}
