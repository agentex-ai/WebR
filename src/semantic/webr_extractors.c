#include "semantic/webr_semantic.h"
#include "net/webr_net.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yyjson.h>

/* ==========================================================================
 * WebR Multi-Source Protocol Extractors (RFC-0003 §3.3)
 *   1. Forms Extractor       (webr_extract_forms_json)
 *   2. Structured Data       (webr_extract_structured_json)
 *   3. RSS / Atom / Sitemap  (webr_apir_build_feed)
 * ========================================================================== */

#define WEBR_JSONLD_MAX_BLOCK_BYTES ((size_t)256u * 1024u)
#define WEBR_SSR_MAX_BLOCK_BYTES    ((size_t)1024u * 1024u)
#define WEBR_SSR_MAX_KEYS           64u
#define WEBR_FEED_MAX_ITEMS         500u
#define WEBR_FEED_SNAP_BUDGET       ((size_t)4u * 1024u * 1024u)

static bool is_ascii_ws(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static bool ascii_ieq(const char *a, size_t a_len, const char *b) {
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

static bool ascii_istarts_with(const char *s, size_t s_len, const char *prefix) {
    size_t plen = strlen(prefix);
    if (s_len < plen) {
        return false;
    }
    for (size_t i = 0; i < plen; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)prefix[i])) {
            return false;
        }
    }
    return true;
}

static bool str_view_eq(webr_str_view_t a, webr_str_view_t b) {
    if (a.len != b.len) {
        return false;
    }
    if (a.len == 0) {
        return true;
    }
    if (!a.ptr || !b.ptr) {
        return false;
    }
    return memcmp(a.ptr, b.ptr, a.len) == 0;
}

static char *resolve_url_heap(const char *raw, size_t raw_len, const char *base_url) {
    size_t start = 0;
    size_t end   = raw_len;
    while (start < end && is_ascii_ws((unsigned char)raw[start])) {
        start++;
    }
    while (end > start && is_ascii_ws((unsigned char)raw[end - 1u])) {
        end--;
    }

    const char *src  = (end > start) ? (raw + start) : (base_url ? base_url : "");
    size_t      slen = (end > start) ? (end - start) : strlen(src);
    if (slen == 0) {
        char *empty = (char *)malloc(1u);
        if (empty) {
            empty[0] = '\0';
        }
        return empty;
    }

    char *tmp = (char *)malloc(slen + 1u);
    if (!tmp) {
        return NULL;
    }
    memcpy(tmp, src, slen);
    tmp[slen] = '\0';

    webr_parsed_url_t parsed;
    memset(&parsed, 0, sizeof(parsed));
    char *out = NULL;
    if (webr_url_parse(tmp, base_url, &parsed) && parsed.href && parsed.href[0] != '\0') {
        size_t hlen = strlen(parsed.href);
        out = (char *)malloc(hlen + 1u);
        if (out) {
            memcpy(out, parsed.href, hlen + 1u);
        }
    } else {
        out = tmp;
        tmp = NULL;
    }
    webr_url_free(&parsed);
    free(tmp);
    return out;
}

static uint32_t find_ref_in_snap(const webr_snapshot_t *snap, webr_node_id_t nid) {
    if (!snap || nid == WEBR_NODE_ID_NULL) {
        return 0;
    }
    for (size_t i = 0; i < snap->node_count; i++) {
        if (snap->nodes[i].source_node == nid) {
            return snap->nodes[i].ref_id;
        }
    }
    return 0;
}

static lxb_dom_element_t *nearest_ancestor_form(lxb_dom_node_t *node) {
    for (lxb_dom_node_t *p = node ? node->parent : NULL; p != NULL; p = p->parent) {
        if (p->type == LXB_DOM_NODE_TYPE_ELEMENT && lxb_dom_node_tag_id(p) == LXB_TAG_FORM) {
            return lxb_dom_interface_element(p);
        }
    }
    return NULL;
}

static bool control_belongs_to_form(lxb_dom_element_t *ctl, lxb_dom_element_t *form_el,
                                    webr_str_view_t form_id) {
    webr_str_view_t attr_form = webr_dom_get_attr(ctl, "form");
    if (attr_form.ptr && attr_form.len > 0) {
        return form_id.ptr && form_id.len > 0 && str_view_eq(attr_form, form_id);
    }
    return nearest_ancestor_form(lxb_dom_interface_node(ctl)) == form_el;
}

static bool get_select_value_str(webr_document_t *doc, lxb_dom_element_t *sel_el, webr_sbuf_t *out) {
    webr_sbuf_clear(out);
    bool            is_mult   = webr_dom_has_attr(sel_el, "multiple");
    lxb_dom_node_t *root      = lxb_dom_interface_node(sel_el);
    lxb_dom_node_t *first_opt = NULL;
    lxb_dom_node_t *sel_opt   = NULL;

    lxb_dom_node_t *cur = root->first_child;
    while (cur && cur != root) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT &&
            lxb_dom_node_tag_id(cur) == LXB_TAG_OPTION) {
            lxb_dom_element_t *oel = lxb_dom_interface_element(cur);
            if (!first_opt && !webr_dom_is_disabled(oel)) {
                first_opt = cur;
            }
            webr_node_slot_t *oslot = webr_doc_slot_for_lxb(doc, cur);
            bool              is_s  = oslot ? webr_dom_get_option_selected(oslot)
                                            : webr_dom_has_attr(oel, "selected");
            if (is_s) {
                sel_opt = cur;
                break;
            }
        }
        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur != root && !cur->next) {
                cur = cur->parent;
            }
            if (cur != root) {
                cur = cur->next;
            }
        }
    }

    lxb_dom_node_t *chosen = sel_opt ? sel_opt : (!is_mult ? first_opt : NULL);
    if (!chosen) {
        return false;
    }
    lxb_dom_element_t *cel = lxb_dom_interface_element(chosen);
    if (webr_dom_has_attr(cel, "value")) {
        webr_str_view_t v = webr_dom_get_attr(cel, "value");
        if (v.ptr && v.len > 0) {
            return webr_sbuf_append(out, v.ptr, v.len);
        }
        return false;
    }
    size_t      tlen = 0;
    lxb_char_t *txt  = lxb_dom_node_text_content(chosen, &tlen);
    if (!txt) {
        return false;
    }
    size_t start = 0;
    size_t end   = tlen;
    while (start < end && is_ascii_ws((unsigned char)txt[start])) {
        start++;
    }
    while (end > start && is_ascii_ws((unsigned char)txt[end - 1u])) {
        end--;
    }
    bool ok = (end > start) && webr_sbuf_append(out, (const char *)txt + start, end - start);
    (void)lxb_dom_document_destroy_text(chosen->owner_document, txt);
    return ok;
}

/* ==========================================================================
 * 1. HTML Forms Extractor (RFC-0003 §2.2, §3.3)
 * ========================================================================== */

const char *webr_extract_forms_json(webr_document_t *doc, const webr_snapshot_t *snap,
                                    const char *base_url, webr_arena_t *arena) {
    if (!doc || !doc->lxb_doc || !arena) {
        return NULL;
    }

    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!jdoc) {
        return NULL;
    }
    yyjson_mut_val *forms_arr = yyjson_mut_arr(jdoc);
    yyjson_mut_doc_set_root(jdoc, forms_arr);

    webr_sbuf_t tmp_val;
    webr_sbuf_init(&tmp_val, NULL);

    lxb_dom_node_t *root = lxb_dom_interface_node(doc->lxb_doc);
    lxb_dom_node_t *cur  = root;
    size_t          form_count = 0;

    while (cur) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_tag_id_t tag = lxb_dom_node_tag_id(cur);
            if (tag == LXB_TAG_TEMPLATE) {
                while (cur && !cur->next) {
                    cur = cur->parent;
                }
                if (cur) {
                    cur = cur->next;
                }
                continue;
            }
            if (tag == LXB_TAG_FORM) {
                lxb_dom_element_t *form_el = lxb_dom_interface_element(cur);
                webr_node_slot_t  *fslot   = webr_doc_slot_for_lxb(doc, cur);
                /* Skip forms pruned by display:none / [hidden] / aria-hidden */
                if (!fslot || !webr_style_is_subtree_pruned(doc, fslot)) {
                    yyjson_mut_val *fobj = yyjson_mut_obj(jdoc);
                    char            ref_buf[24];

                    uint32_t form_ref = find_ref_in_snap(snap, webr_doc_id_for_lxb(doc, cur));
                    if (form_ref > 0) {
                        (void)snprintf(ref_buf, sizeof(ref_buf), "n%u", form_ref);
                        yyjson_mut_obj_add_strcpy(jdoc, fobj, "ref", ref_buf);
                    }

                    webr_str_view_t form_id   = webr_dom_get_attr(form_el, "id");
                    webr_str_view_t form_name = webr_dom_get_attr(form_el, "name");
                    if (form_id.ptr && form_id.len > 0) {
                        yyjson_mut_obj_add_strncpy(jdoc, fobj, "id", form_id.ptr, form_id.len);
                    }
                    if (form_name.ptr && form_name.len > 0) {
                        yyjson_mut_obj_add_strncpy(jdoc, fobj, "name", form_name.ptr, form_name.len);
                    }

                    /* action resolved against base_url */
                    webr_str_view_t action_attr = webr_dom_get_attr(form_el, "action");
                    char *resolved_action = resolve_url_heap(action_attr.ptr ? action_attr.ptr : "",
                                                             action_attr.len, base_url);
                    if (resolved_action) {
                        yyjson_mut_obj_add_strcpy(jdoc, fobj, "action", resolved_action);
                        free(resolved_action);
                    }

                    /* method normalized to GET | POST */
                    webr_str_view_t method_attr = webr_dom_get_attr(form_el, "method");
                    const char     *method_norm = (method_attr.ptr &&
                                                   ascii_ieq(method_attr.ptr, method_attr.len, "post"))
                                                      ? "POST"
                                                      : "GET";
                    yyjson_mut_obj_add_str(jdoc, fobj, "method", method_norm);

                    /* enctype normalized */
                    webr_str_view_t enc_attr = webr_dom_get_attr(form_el, "enctype");
                    const char     *enc_norm = "application/x-www-form-urlencoded";
                    if (enc_attr.ptr && ascii_ieq(enc_attr.ptr, enc_attr.len, "multipart/form-data")) {
                        enc_norm = "multipart/form-data";
                    } else if (enc_attr.ptr && ascii_ieq(enc_attr.ptr, enc_attr.len, "text/plain")) {
                        enc_norm = "text/plain";
                    }
                    yyjson_mut_obj_add_str(jdoc, fobj, "enctype", enc_norm);

                    /* Walk entire document for associated controls (descendants + [form="form_id"]) */
                    yyjson_mut_val *fields_arr = yyjson_mut_arr(jdoc);
                    uint32_t        submit_ref = 0;

                    lxb_dom_node_t *scan = root;
                    while (scan) {
                        if (scan->type == LXB_DOM_NODE_TYPE_ELEMENT) {
                            lxb_tag_id_t stag = lxb_dom_node_tag_id(scan);
                            if (stag == LXB_TAG_TEMPLATE) {
                                while (scan && !scan->next) {
                                    scan = scan->parent;
                                }
                                if (scan) {
                                    scan = scan->next;
                                }
                                continue;
                            }
                            if (stag == LXB_TAG_INPUT || stag == LXB_TAG_SELECT ||
                                stag == LXB_TAG_TEXTAREA || stag == LXB_TAG_BUTTON) {
                                lxb_dom_element_t *cel = lxb_dom_interface_element(scan);
                                if (control_belongs_to_form(cel, form_el, form_id)) {
                                    webr_node_slot_t *cslot = webr_doc_slot_for_lxb(doc, scan);
                                    uint32_t          cref  = find_ref_in_snap(snap,
                                                                               webr_doc_id_for_lxb(doc, scan));

                                    bool is_submit_btn = false;
                                    bool is_non_field_btn = false;
                                    if (stag == LXB_TAG_BUTTON) {
                                        is_non_field_btn = true;
                                        webr_str_view_t bt = webr_dom_get_attr(cel, "type");
                                        if (!bt.ptr || bt.len == 0 ||
                                            ascii_ieq(bt.ptr, bt.len, "submit")) {
                                            is_submit_btn = true;
                                        }
                                    } else if (stag == LXB_TAG_INPUT) {
                                        webr_str_view_t it = webr_dom_get_attr(cel, "type");
                                        if (it.ptr && (ascii_ieq(it.ptr, it.len, "submit") ||
                                                       ascii_ieq(it.ptr, it.len, "image"))) {
                                            is_submit_btn    = true;
                                            is_non_field_btn = true;
                                        } else if (it.ptr && (ascii_ieq(it.ptr, it.len, "button") ||
                                                              ascii_ieq(it.ptr, it.len, "reset"))) {
                                            is_non_field_btn = true;
                                        }
                                    }

                                    if (is_submit_btn && submit_ref == 0 && cref > 0 &&
                                        !webr_dom_is_disabled(cel)) {
                                        submit_ref = cref;
                                    }

                                    if (!is_non_field_btn) {
                                        yyjson_mut_val *fld = yyjson_mut_obj(jdoc);
                                        if (cref > 0) {
                                            (void)snprintf(ref_buf, sizeof(ref_buf), "n%u", cref);
                                            yyjson_mut_obj_add_strcpy(jdoc, fld, "ref", ref_buf);
                                        }
                                        webr_str_view_t fname = webr_dom_get_attr(cel, "name");
                                        if (fname.ptr && fname.len > 0) {
                                            yyjson_mut_obj_add_strncpy(jdoc, fld, "name",
                                                                       fname.ptr, fname.len);
                                        }

                                        if (stag == LXB_TAG_SELECT) {
                                            yyjson_mut_obj_add_str(jdoc, fld, "type", "select");
                                            if (get_select_value_str(doc, cel, &tmp_val) &&
                                                tmp_val.len > 0) {
                                                yyjson_mut_obj_add_strncpy(jdoc, fld, "value",
                                                                           tmp_val.data, tmp_val.len);
                                            }
                                            if (webr_dom_has_attr(cel, "multiple")) {
                                                yyjson_mut_obj_add_bool(jdoc, fld, "multiple", true);
                                            }
                                        } else if (stag == LXB_TAG_TEXTAREA) {
                                            yyjson_mut_obj_add_str(jdoc, fld, "type", "textarea");
                                            if (cslot) {
                                                webr_str_view_t tv = webr_dom_get_input_value(doc, cslot);
                                                if (tv.ptr && tv.len > 0) {
                                                    yyjson_mut_obj_add_strncpy(jdoc, fld, "value",
                                                                               tv.ptr, tv.len);
                                                }
                                            }
                                        } else {
                                            /* <input> */
                                            webr_str_view_t it = webr_dom_get_attr(cel, "type");
                                            char            type_lc[32];
                                            size_t          tlen = 0;
                                            if (it.ptr && it.len > 0) {
                                                tlen = (it.len < sizeof(type_lc) - 1u)
                                                           ? it.len
                                                           : (sizeof(type_lc) - 1u);
                                                for (size_t k = 0; k < tlen; k++) {
                                                    type_lc[k] = (char)tolower((unsigned char)it.ptr[k]);
                                                }
                                                type_lc[tlen] = '\0';
                                            } else {
                                                memcpy(type_lc, "text", 5u);
                                                tlen = 4u;
                                            }
                                            yyjson_mut_obj_add_strncpy(jdoc, fld, "type", type_lc, tlen);

                                            /* SECURITY: hidden tokens -> present:true ONLY (never leak value)
                                             *           password      -> masked:true ONLY (never leak plaintext) */
                                            if (strcmp(type_lc, "hidden") == 0) {
                                                yyjson_mut_obj_add_bool(jdoc, fld, "present", true);
                                            } else if (strcmp(type_lc, "password") == 0) {
                                                yyjson_mut_obj_add_bool(jdoc, fld, "masked", true);
                                            } else if (strcmp(type_lc, "checkbox") == 0 ||
                                                       strcmp(type_lc, "radio") == 0) {
                                                bool chk = cslot ? webr_dom_get_input_checked(cslot)
                                                                 : webr_dom_has_attr(cel, "checked");
                                                yyjson_mut_obj_add_bool(jdoc, fld, "checked", chk);
                                                webr_str_view_t cv = webr_dom_get_attr(cel, "value");
                                                if (cv.ptr && cv.len > 0) {
                                                    yyjson_mut_obj_add_strncpy(jdoc, fld, "value",
                                                                               cv.ptr, cv.len);
                                                } else {
                                                    yyjson_mut_obj_add_str(jdoc, fld, "value", "on");
                                                }
                                            } else if (cslot) {
                                                webr_str_view_t iv = webr_dom_get_input_value(doc, cslot);
                                                if (iv.ptr && iv.len > 0) {
                                                    yyjson_mut_obj_add_strncpy(jdoc, fld, "value",
                                                                               iv.ptr, iv.len);
                                                }
                                            }
                                        }

                                        /* HTML5 constraint attributes */
                                        if (webr_dom_has_attr(cel, "required")) {
                                            yyjson_mut_obj_add_bool(jdoc, fld, "required", true);
                                        }
                                        if (webr_dom_is_disabled(cel)) {
                                            yyjson_mut_obj_add_bool(jdoc, fld, "disabled", true);
                                        }
                                        webr_str_view_t pat = webr_dom_get_attr(cel, "pattern");
                                        if (pat.ptr && pat.len > 0) {
                                            yyjson_mut_obj_add_strncpy(jdoc, fld, "pattern",
                                                                       pat.ptr, pat.len);
                                        }
                                        webr_str_view_t minv = webr_dom_get_attr(cel, "min");
                                        if (minv.ptr && minv.len > 0) {
                                            yyjson_mut_obj_add_strncpy(jdoc, fld, "min",
                                                                       minv.ptr, minv.len);
                                        }
                                        webr_str_view_t maxv = webr_dom_get_attr(cel, "max");
                                        if (maxv.ptr && maxv.len > 0) {
                                            yyjson_mut_obj_add_strncpy(jdoc, fld, "max",
                                                                       maxv.ptr, maxv.len);
                                        }
                                        webr_str_view_t maxl = webr_dom_get_attr(cel, "maxlength");
                                        if (maxl.ptr && maxl.len > 0) {
                                            yyjson_mut_obj_add_strncpy(jdoc, fld, "maxlength",
                                                                       maxl.ptr, maxl.len);
                                        }

                                        yyjson_mut_arr_add_val(fields_arr, fld);
                                    }
                                }
                            }
                        }

                        if (scan->first_child) {
                            scan = scan->first_child;
                        } else {
                            while (scan && !scan->next) {
                                scan = scan->parent;
                            }
                            if (scan) {
                                scan = scan->next;
                            }
                        }
                    }

                    yyjson_mut_obj_add_val(jdoc, fobj, "fields", fields_arr);
                    if (submit_ref > 0) {
                        (void)snprintf(ref_buf, sizeof(ref_buf), "n%u", submit_ref);
                        yyjson_mut_obj_add_strcpy(jdoc, fobj, "submit_ref", ref_buf);
                    }
                    yyjson_mut_arr_add_val(forms_arr, fobj);
                    form_count++;
                }
            }
        }

        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur && !cur->next) {
                cur = cur->parent;
            }
            if (cur) {
                cur = cur->next;
            }
        }
    }

    webr_sbuf_free(&tmp_val);

    if (form_count == 0) {
        yyjson_mut_doc_free(jdoc);
        return NULL;
    }

    size_t jlen = 0;
    char  *jstr = yyjson_mut_write(jdoc, 0, &jlen);
    yyjson_mut_doc_free(jdoc);
    if (!jstr) {
        return NULL;
    }

    char *arena_copy = webr_arena_strndup(arena, jstr, jlen);
    free(jstr);
    return arena_copy;
}

/* ==========================================================================
 * 2. Structured Data Extractor (JSON-LD, OpenGraph, Twitter, Links, SSR)
 * ========================================================================== */

static bool script_type_is_jsonld(webr_str_view_t t) {
    if (!t.ptr || t.len == 0) {
        return false;
    }
    /* Strip optional parameters like "; charset=utf-8" */
    size_t end = t.len;
    for (size_t i = 0; i < t.len; i++) {
        if (t.ptr[i] == ';') {
            end = i;
            break;
        }
    }
    size_t start = 0;
    while (start < end && is_ascii_ws((unsigned char)t.ptr[start])) {
        start++;
    }
    while (end > start && is_ascii_ws((unsigned char)t.ptr[end - 1u])) {
        end--;
    }
    return ascii_ieq(t.ptr + start, end - start, "application/ld+json");
}

static void add_ssr_summary(yyjson_mut_doc *jdoc, yyjson_mut_val *ssr_obj,
                            const char *script_id, const char *txt, size_t len) {
    if (!txt || len == 0 || len > WEBR_SSR_MAX_BLOCK_BYTES) {
        return;
    }
    yyjson_doc *sdoc = yyjson_read(txt, len, 0);
    if (!sdoc) {
        return;
    }
    yyjson_val *sroot = yyjson_doc_get_root(sdoc);
    if (!sroot) {
        yyjson_doc_free(sdoc);
        return;
    }

    /* Strictly read-only top-level key summary — NEVER dump raw values */
    yyjson_mut_val *summary = yyjson_mut_obj(jdoc);
    yyjson_mut_obj_add_bool(jdoc, summary, "read_only_summary", true);

    if (yyjson_is_obj(sroot)) {
        yyjson_mut_obj_add_str(jdoc, summary, "type", "object");
        yyjson_mut_val  *keys = yyjson_mut_arr(jdoc);
        yyjson_obj_iter  it   = yyjson_obj_iter_with(sroot);
        yyjson_val      *k    = NULL;
        size_t           cnt  = 0;
        while ((k = yyjson_obj_iter_next(&it)) != NULL && cnt < WEBR_SSR_MAX_KEYS) {
            const char *ks = yyjson_get_str(k);
            size_t      kl = yyjson_get_len(k);
            if (ks) {
                yyjson_mut_arr_add_strncpy(jdoc, keys, ks, kl);
                cnt++;
            }
        }
        yyjson_mut_obj_add_val(jdoc, summary, "top_level_keys", keys);

        /* For __NEXT_DATA__, also record route path and props.pageProps key names only */
        if (strcmp(script_id, "__NEXT_DATA__") == 0) {
            yyjson_val *page_v = yyjson_obj_get(sroot, "page");
            if (page_v && yyjson_is_str(page_v)) {
                yyjson_mut_obj_add_strncpy(jdoc, summary, "page",
                                           yyjson_get_str(page_v), yyjson_get_len(page_v));
            }
            yyjson_val *props_v = yyjson_obj_get(sroot, "props");
            if (props_v && yyjson_is_obj(props_v)) {
                yyjson_val *pp_v = yyjson_obj_get(props_v, "pageProps");
                if (pp_v && yyjson_is_obj(pp_v)) {
                    yyjson_mut_val  *pp_keys = yyjson_mut_arr(jdoc);
                    yyjson_obj_iter  pit     = yyjson_obj_iter_with(pp_v);
                    yyjson_val      *pk      = NULL;
                    size_t           pcnt    = 0;
                    while ((pk = yyjson_obj_iter_next(&pit)) != NULL && pcnt < WEBR_SSR_MAX_KEYS) {
                        const char *pks = yyjson_get_str(pk);
                        size_t      pkl = yyjson_get_len(pk);
                        if (pks) {
                            yyjson_mut_arr_add_strncpy(jdoc, pp_keys, pks, pkl);
                            pcnt++;
                        }
                    }
                    yyjson_mut_obj_add_val(jdoc, summary, "page_props_keys", pp_keys);
                }
            }
        }
    } else if (yyjson_is_arr(sroot)) {
        yyjson_mut_obj_add_str(jdoc, summary, "type", "array");
        yyjson_mut_obj_add_uint(jdoc, summary, "length", (uint64_t)yyjson_arr_size(sroot));
    } else {
        yyjson_mut_obj_add_str(jdoc, summary, "type", "scalar");
    }

    yyjson_mut_obj_add_val(jdoc, ssr_obj, script_id, summary);
    yyjson_doc_free(sdoc);
}

const char *webr_extract_structured_json(webr_document_t *doc, const char *base_url,
                                         webr_arena_t *arena) {
    if (!doc || !doc->lxb_doc || !arena) {
        return NULL;
    }

    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!jdoc) {
        return NULL;
    }

    yyjson_mut_val *root        = yyjson_mut_obj(jdoc);
    yyjson_mut_val *json_ld_arr = yyjson_mut_arr(jdoc);
    yyjson_mut_val *og_obj      = yyjson_mut_obj(jdoc);
    yyjson_mut_val *tw_obj      = yyjson_mut_obj(jdoc);
    yyjson_mut_val *links_obj   = yyjson_mut_obj(jdoc);
    yyjson_mut_val *alt_arr     = yyjson_mut_arr(jdoc);
    yyjson_mut_val *ssr_obj     = yyjson_mut_obj(jdoc);
    yyjson_mut_doc_set_root(jdoc, root);

    bool has_canonical = false;
    bool has_next      = false;
    bool has_prev      = false;

    lxb_dom_node_t *cur = lxb_dom_interface_node(doc->lxb_doc);
    while (cur) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_tag_id_t tag = lxb_dom_node_tag_id(cur);
            if (tag == LXB_TAG_TEMPLATE) {
                while (cur && !cur->next) {
                    cur = cur->parent;
                }
                if (cur) {
                    cur = cur->next;
                }
                continue;
            }

            lxb_dom_element_t *el = lxb_dom_interface_element(cur);

            if (tag == LXB_TAG_SCRIPT) {
                webr_str_view_t stype = webr_dom_get_attr(el, "type");
                webr_str_view_t sid   = webr_dom_get_attr(el, "id");

                if (script_type_is_jsonld(stype)) {
                    size_t      tlen = 0;
                    lxb_char_t *txt  = lxb_dom_node_text_content(cur, &tlen);
                    if (txt) {
                        if (tlen > 0 && tlen <= WEBR_JSONLD_MAX_BLOCK_BYTES) {
                            yyjson_doc *ld = yyjson_read((const char *)txt, tlen, 0);
                            if (ld) {
                                yyjson_val     *lroot  = yyjson_doc_get_root(ld);
                                yyjson_mut_val *copied = yyjson_val_mut_copy(jdoc, lroot);
                                if (copied) {
                                    yyjson_mut_arr_add_val(json_ld_arr, copied);
                                }
                                yyjson_doc_free(ld);
                            }
                        }
                        (void)lxb_dom_document_destroy_text(cur->owner_document, txt);
                    }
                } else if (sid.ptr && (ascii_ieq(sid.ptr, sid.len, "__NEXT_DATA__") ||
                                       ascii_ieq(sid.ptr, sid.len, "__NUXT_DATA__"))) {
                    const char *canon_id = ascii_ieq(sid.ptr, sid.len, "__NEXT_DATA__")
                                               ? "__NEXT_DATA__"
                                               : "__NUXT_DATA__";
                    size_t      tlen     = 0;
                    lxb_char_t *txt      = lxb_dom_node_text_content(cur, &tlen);
                    if (txt) {
                        add_ssr_summary(jdoc, ssr_obj, canon_id, (const char *)txt, tlen);
                        (void)lxb_dom_document_destroy_text(cur->owner_document, txt);
                    }
                }
            } else if (tag == LXB_TAG_META) {
                webr_str_view_t prop    = webr_dom_get_attr(el, "property");
                webr_str_view_t name    = webr_dom_get_attr(el, "name");
                webr_str_view_t content = webr_dom_get_attr(el, "content");

                if (content.ptr) {
                    webr_str_view_t og_src = (prop.ptr && ascii_istarts_with(prop.ptr, prop.len, "og:"))
                                                 ? prop
                                                 : ((name.ptr && ascii_istarts_with(name.ptr, name.len, "og:"))
                                                        ? name
                                                        : (webr_str_view_t){ NULL, 0 });
                    if (og_src.ptr && og_src.len > 3u) {
                        yyjson_mut_val *k = yyjson_mut_strncpy(jdoc, og_src.ptr + 3u, og_src.len - 3u);
                        yyjson_mut_val *v = yyjson_mut_strncpy(jdoc, content.ptr, content.len);
                        if (k && v) {
                            yyjson_mut_obj_put(og_obj, k, v);
                        }
                    }

                    webr_str_view_t tw_src = (name.ptr && ascii_istarts_with(name.ptr, name.len, "twitter:"))
                                                 ? name
                                                 : ((prop.ptr && ascii_istarts_with(prop.ptr, prop.len, "twitter:"))
                                                        ? prop
                                                        : (webr_str_view_t){ NULL, 0 });
                    if (tw_src.ptr && tw_src.len > 8u) {
                        yyjson_mut_val *k = yyjson_mut_strncpy(jdoc, tw_src.ptr + 8u, tw_src.len - 8u);
                        yyjson_mut_val *v = yyjson_mut_strncpy(jdoc, content.ptr, content.len);
                        if (k && v) {
                            yyjson_mut_obj_put(tw_obj, k, v);
                        }
                    }
                }
            } else if (tag == LXB_TAG_LINK) {
                webr_str_view_t rel  = webr_dom_get_attr(el, "rel");
                webr_str_view_t href = webr_dom_get_attr(el, "href");
                if (rel.ptr && rel.len > 0 && href.ptr && href.len > 0) {
                    size_t pos = 0;
                    while (pos < rel.len) {
                        while (pos < rel.len && is_ascii_ws((unsigned char)rel.ptr[pos])) {
                            pos++;
                        }
                        size_t start = pos;
                        while (pos < rel.len && !is_ascii_ws((unsigned char)rel.ptr[pos])) {
                            pos++;
                        }
                        size_t tlen = pos - start;
                        if (tlen == 0) {
                            continue;
                        }
                        const char *tok = rel.ptr + start;
                        if (!has_canonical && ascii_ieq(tok, tlen, "canonical")) {
                            char *u = resolve_url_heap(href.ptr, href.len, base_url);
                            if (u) {
                                yyjson_mut_obj_add_strcpy(jdoc, links_obj, "canonical", u);
                                free(u);
                                has_canonical = true;
                            }
                        } else if (!has_next && ascii_ieq(tok, tlen, "next")) {
                            char *u = resolve_url_heap(href.ptr, href.len, base_url);
                            if (u) {
                                yyjson_mut_obj_add_strcpy(jdoc, links_obj, "next", u);
                                free(u);
                                has_next = true;
                            }
                        } else if (!has_prev && ascii_ieq(tok, tlen, "prev")) {
                            char *u = resolve_url_heap(href.ptr, href.len, base_url);
                            if (u) {
                                yyjson_mut_obj_add_strcpy(jdoc, links_obj, "prev", u);
                                free(u);
                                has_prev = true;
                            }
                        } else if (ascii_ieq(tok, tlen, "alternate")) {
                            char *u = resolve_url_heap(href.ptr, href.len, base_url);
                            if (u) {
                                yyjson_mut_val *aobj = yyjson_mut_obj(jdoc);
                                yyjson_mut_obj_add_strcpy(jdoc, aobj, "href", u);
                                free(u);
                                webr_str_view_t lt = webr_dom_get_attr(el, "type");
                                if (lt.ptr && lt.len > 0) {
                                    yyjson_mut_obj_add_strncpy(jdoc, aobj, "type", lt.ptr, lt.len);
                                }
                                webr_str_view_t hl = webr_dom_get_attr(el, "hreflang");
                                if (hl.ptr && hl.len > 0) {
                                    yyjson_mut_obj_add_strncpy(jdoc, aobj, "hreflang", hl.ptr, hl.len);
                                }
                                webr_str_view_t ttl = webr_dom_get_attr(el, "title");
                                if (ttl.ptr && ttl.len > 0) {
                                    yyjson_mut_obj_add_strncpy(jdoc, aobj, "title", ttl.ptr, ttl.len);
                                }
                                yyjson_mut_arr_add_val(alt_arr, aobj);
                            }
                        }
                    }
                }
            }
        }

        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur && !cur->next) {
                cur = cur->parent;
            }
            if (cur) {
                cur = cur->next;
            }
        }
    }

    if (yyjson_mut_arr_size(alt_arr) > 0) {
        yyjson_mut_obj_add_val(jdoc, links_obj, "alternate", alt_arr);
    }

    bool any = false;
    if (yyjson_mut_arr_size(json_ld_arr) > 0) {
        yyjson_mut_obj_add_val(jdoc, root, "json_ld", json_ld_arr);
        any = true;
    }
    if (yyjson_mut_obj_size(og_obj) > 0) {
        yyjson_mut_obj_add_val(jdoc, root, "open_graph", og_obj);
        any = true;
    }
    if (yyjson_mut_obj_size(tw_obj) > 0) {
        yyjson_mut_obj_add_val(jdoc, root, "twitter", tw_obj);
        any = true;
    }
    if (yyjson_mut_obj_size(links_obj) > 0) {
        yyjson_mut_obj_add_val(jdoc, root, "links", links_obj);
        any = true;
    }
    if (yyjson_mut_obj_size(ssr_obj) > 0) {
        yyjson_mut_obj_add_val(jdoc, root, "ssr_data", ssr_obj);
        any = true;
    }

    if (!any) {
        yyjson_mut_doc_free(jdoc);
        return NULL;
    }

    size_t jlen = 0;
    char  *jstr = yyjson_mut_write(jdoc, 0, &jlen);
    yyjson_mut_doc_free(jdoc);
    if (!jstr) {
        return NULL;
    }

    char *arena_copy = webr_arena_strndup(arena, jstr, jlen);
    free(jstr);
    return arena_copy;
}

/* ==========================================================================
 * 3. Pure-C11 XML Scanner for RSS 2.0, Atom & Sitemap (webr_apir_build_feed)
 * ========================================================================== */

static void append_utf8_codepoint(webr_sbuf_t *sb, uint32_t cp) {
    if (cp == 0 || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
        cp = 0xFFFDu;
    }
    char   buf[4];
    size_t n = 0;
    if (cp <= 0x7Fu) {
        buf[0] = (char)cp;
        n      = 1u;
    } else if (cp <= 0x7FFu) {
        buf[0] = (char)(0xC0u | (cp >> 6));
        buf[1] = (char)(0x80u | (cp & 0x3Fu));
        n      = 2u;
    } else if (cp <= 0xFFFFu) {
        buf[0] = (char)(0xE0u | (cp >> 12));
        buf[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        buf[2] = (char)(0x80u | (cp & 0x3Fu));
        n      = 3u;
    } else {
        buf[0] = (char)(0xF0u | (cp >> 18));
        buf[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        buf[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        buf[3] = (char)(0x80u | (cp & 0x3Fu));
        n      = 4u;
    }
    (void)webr_sbuf_append(sb, buf, n);
}

static void xml_unescape_append(webr_sbuf_t *sb, const char *src, size_t len) {
    size_t i = 0;
    while (i < len) {
        if (src[i] == '&') {
            size_t semi = i + 1u;
            while (semi < len && semi < i + 16u && src[semi] != ';') {
                semi++;
            }
            if (semi < len && src[semi] == ';') {
                const char *ent  = src + i + 1u;
                size_t      elen = semi - (i + 1u);
                if (elen == 3u && memcmp(ent, "amp", 3u) == 0) {
                    (void)webr_sbuf_append_char(sb, '&');
                    i = semi + 1u;
                    continue;
                }
                if (elen == 2u && memcmp(ent, "lt", 2u) == 0) {
                    (void)webr_sbuf_append_char(sb, '<');
                    i = semi + 1u;
                    continue;
                }
                if (elen == 2u && memcmp(ent, "gt", 2u) == 0) {
                    (void)webr_sbuf_append_char(sb, '>');
                    i = semi + 1u;
                    continue;
                }
                if (elen == 4u && memcmp(ent, "quot", 4u) == 0) {
                    (void)webr_sbuf_append_char(sb, '"');
                    i = semi + 1u;
                    continue;
                }
                if (elen == 4u && memcmp(ent, "apos", 4u) == 0) {
                    (void)webr_sbuf_append_char(sb, '\'');
                    i = semi + 1u;
                    continue;
                }
                if (elen >= 2u && ent[0] == '#') {
                    uint32_t cp    = 0;
                    bool     valid = false;
                    if (ent[1] == 'x' || ent[1] == 'X') {
                        valid = (elen > 2u);
                        for (size_t k = 2u; k < elen; k++) {
                            unsigned char ch = (unsigned char)ent[k];
                            if (ch >= '0' && ch <= '9') {
                                cp = (cp << 4) | (uint32_t)(ch - '0');
                            } else if (ch >= 'a' && ch <= 'f') {
                                cp = (cp << 4) | (uint32_t)(ch - 'a' + 10u);
                            } else if (ch >= 'A' && ch <= 'F') {
                                cp = (cp << 4) | (uint32_t)(ch - 'A' + 10u);
                            } else {
                                valid = false;
                                break;
                            }
                            if (cp > 0x10FFFFu) {
                                valid = false;
                                break;
                            }
                        }
                    } else {
                        valid = true;
                        for (size_t k = 1u; k < elen; k++) {
                            unsigned char ch = (unsigned char)ent[k];
                            if (ch >= '0' && ch <= '9') {
                                cp = cp * 10u + (uint32_t)(ch - '0');
                            } else {
                                valid = false;
                                break;
                            }
                            if (cp > 0x10FFFFu) {
                                valid = false;
                                break;
                            }
                        }
                    }
                    if (valid) {
                        append_utf8_codepoint(sb, cp);
                        i = semi + 1u;
                        continue;
                    }
                }
            }
        }
        (void)webr_sbuf_append_char(sb, src[i]);
        i++;
    }
}

static void sbuf_trim_in_place(webr_sbuf_t *sb) {
    if (!sb || !sb->data || sb->len == 0) {
        return;
    }
    size_t start = 0;
    size_t end   = sb->len;
    while (start < end && is_ascii_ws((unsigned char)sb->data[start])) {
        start++;
    }
    while (end > start && is_ascii_ws((unsigned char)sb->data[end - 1u])) {
        end--;
    }
    size_t nlen = end - start;
    if (start > 0 && nlen > 0) {
        memmove(sb->data, sb->data + start, nlen);
    }
    sb->len        = nlen;
    sb->data[nlen] = '\0';
}

/* Strip optional XML namespace prefix ("atom:link" -> "link") */
static webr_str_view_t xml_local_name(const char *name, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (name[i] == ':') {
            webr_str_view_t sv = { name + i + 1u, len - (i + 1u) };
            return sv;
        }
    }
    webr_str_view_t sv = { name, len };
    return sv;
}

static bool xml_attr_extract(const char *attrs, size_t attrs_len,
                             const char *target_attr, webr_sbuf_t *out_val) {
    webr_sbuf_clear(out_val);
    size_t i = 0;
    while (i < attrs_len) {
        while (i < attrs_len && is_ascii_ws((unsigned char)attrs[i])) {
            i++;
        }
        size_t nstart = i;
        while (i < attrs_len && !is_ascii_ws((unsigned char)attrs[i]) &&
               attrs[i] != '=' && attrs[i] != '/') {
            i++;
        }
        size_t nlen = i - nstart;
        if (nlen == 0) {
            i++;
            continue;
        }
        while (i < attrs_len && is_ascii_ws((unsigned char)attrs[i])) {
            i++;
        }
        if (i >= attrs_len || attrs[i] != '=') {
            continue;
        }
        i++; /* skip '=' */
        while (i < attrs_len && is_ascii_ws((unsigned char)attrs[i])) {
            i++;
        }
        if (i >= attrs_len) {
            break;
        }
        char quote = attrs[i];
        size_t vstart = i;
        size_t vend   = i;
        if (quote == '"' || quote == '\'') {
            i++;
            vstart = i;
            while (i < attrs_len && attrs[i] != quote) {
                i++;
            }
            vend = i;
            if (i < attrs_len && attrs[i] == quote) {
                i++;
            }
        } else {
            vstart = i;
            while (i < attrs_len && !is_ascii_ws((unsigned char)attrs[i]) && attrs[i] != '/') {
                i++;
            }
            vend = i;
        }

        webr_str_view_t local = xml_local_name(attrs + nstart, nlen);
        if (ascii_ieq(local.ptr, local.len, target_attr)) {
            xml_unescape_append(out_val, attrs + vstart, vend - vstart);
            return true;
        }
    }
    return false;
}

typedef enum feed_fmt {
    FEED_FMT_UNKNOWN = 0,
    FEED_FMT_RSS     = 1,
    FEED_FMT_ATOM    = 2,
    FEED_FMT_SITEMAP = 3
} feed_fmt_t;

typedef struct feed_record {
    webr_sbuf_t f_title;
    webr_sbuf_t f_link;
    webr_sbuf_t f_desc;
    webr_sbuf_t f_date;
    webr_sbuf_t f_id;
    webr_sbuf_t f_changefreq;
    webr_sbuf_t f_priority;
    bool        has_alt_link;
} feed_record_t;

static void feed_record_init(feed_record_t *r) {
    memset(r, 0, sizeof(*r));
    webr_sbuf_init(&r->f_title, NULL);
    webr_sbuf_init(&r->f_link, NULL);
    webr_sbuf_init(&r->f_desc, NULL);
    webr_sbuf_init(&r->f_date, NULL);
    webr_sbuf_init(&r->f_id, NULL);
    webr_sbuf_init(&r->f_changefreq, NULL);
    webr_sbuf_init(&r->f_priority, NULL);
}

static void feed_record_clear(feed_record_t *r) {
    webr_sbuf_clear(&r->f_title);
    webr_sbuf_clear(&r->f_link);
    webr_sbuf_clear(&r->f_desc);
    webr_sbuf_clear(&r->f_date);
    webr_sbuf_clear(&r->f_id);
    webr_sbuf_clear(&r->f_changefreq);
    webr_sbuf_clear(&r->f_priority);
    r->has_alt_link = false;
}

static void feed_record_free(feed_record_t *r) {
    webr_sbuf_free(&r->f_title);
    webr_sbuf_free(&r->f_link);
    webr_sbuf_free(&r->f_desc);
    webr_sbuf_free(&r->f_date);
    webr_sbuf_free(&r->f_id);
    webr_sbuf_free(&r->f_changefreq);
    webr_sbuf_free(&r->f_priority);
}

static void feed_snap_free_internal(webr_snapshot_t *snap) {
    if (!snap) {
        return;
    }
    if (snap->nodes) {
        webr_budget_free(&snap->budget, snap->nodes, snap->node_cap * sizeof(webr_agent_node_t));
    }
    webr_arena_destroy(&snap->arena);
    free(snap);
}

static void add_sbuf_field(yyjson_mut_doc *jdoc, yyjson_mut_val *obj,
                           const char *key, webr_sbuf_t *val) {
    if (val && val->data && val->len > 0) {
        yyjson_mut_obj_add_strncpy(jdoc, obj, key, val->data, val->len);
    }
}

webr_status_t webr_apir_build_feed(const char *xml_bytes, size_t len,
                                   const char *page_url, int32_t http_status,
                                   webr_snapshot_t **out_snap) {
    if (!xml_bytes || len == 0 || !out_snap) {
        return WEBR_ERR_INVALID_ARG;
    }
    *out_snap = NULL;

    /* Skip UTF-8 BOM if present */
    size_t pos = 0;
    if (len >= 3u && (unsigned char)xml_bytes[0] == 0xEFu &&
        (unsigned char)xml_bytes[1] == 0xBBu &&
        (unsigned char)xml_bytes[2] == 0xBFu) {
        pos = 3u;
    }

    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!jdoc) {
        return WEBR_ERR_OOM;
    }
    yyjson_mut_val *feed_root    = yyjson_mut_obj(jdoc);
    yyjson_mut_val *entries_arr  = yyjson_mut_arr(jdoc);
    yyjson_mut_val *urls_arr     = yyjson_mut_arr(jdoc);
    yyjson_mut_val *sitemaps_arr = yyjson_mut_arr(jdoc);
    yyjson_mut_doc_set_root(jdoc, feed_root);

    feed_fmt_t    fmt            = FEED_FMT_UNKNOWN;
    bool          in_item        = false;
    bool          in_url         = false;
    bool          in_sitemap     = false;
    bool          truncated      = false;
    uint32_t      omitted_items  = 0;
    uint32_t      total_items    = 0;

    /* Current leaf tag we are accumulating character data for */
    char          cur_tag[32];
    cur_tag[0] = '\0';
    webr_sbuf_t   text_acc;
    webr_sbuf_t   attr_href;
    webr_sbuf_t   attr_rel;
    webr_sbuf_t   chan_title;
    webr_sbuf_t   chan_link;
    webr_sbuf_t   chan_desc;
    webr_sbuf_t   chan_updated;
    webr_sbuf_init(&text_acc, NULL);
    webr_sbuf_init(&attr_href, NULL);
    webr_sbuf_init(&attr_rel, NULL);
    webr_sbuf_init(&chan_title, NULL);
    webr_sbuf_init(&chan_link, NULL);
    webr_sbuf_init(&chan_desc, NULL);
    webr_sbuf_init(&chan_updated, NULL);

    feed_record_t rec;
    feed_record_init(&rec);

    while (pos < len) {
        if (xml_bytes[pos] != '<') {
            /* Character data */
            size_t tstart = pos;
            while (pos < len && xml_bytes[pos] != '<') {
                pos++;
            }
            if (cur_tag[0] != '\0') {
                xml_unescape_append(&text_acc, xml_bytes + tstart, pos - tstart);
            }
            continue;
        }

        /* Comment <!-- ... --> */
        if (pos + 4u <= len && memcmp(xml_bytes + pos, "<!--", 4u) == 0) {
            pos += 4u;
            while (pos + 3u <= len && memcmp(xml_bytes + pos, "-->", 3u) != 0) {
                pos++;
            }
            pos = (pos + 3u <= len) ? (pos + 3u) : len;
            continue;
        }

        /* CDATA <![CDATA[ ... ]]> */
        if (pos + 9u <= len && memcmp(xml_bytes + pos, "<![CDATA[", 9u) == 0) {
            pos += 9u;
            size_t cstart = pos;
            while (pos + 3u <= len && memcmp(xml_bytes + pos, "]]>", 3u) != 0) {
                pos++;
            }
            if (cur_tag[0] != '\0' && pos > cstart) {
                (void)webr_sbuf_append(&text_acc, xml_bytes + cstart, pos - cstart);
            }
            pos = (pos + 3u <= len) ? (pos + 3u) : len;
            continue;
        }

        /* Processing instruction <? ... ?> */
        if (pos + 2u <= len && xml_bytes[pos + 1u] == '?') {
            pos += 2u;
            while (pos + 2u <= len && memcmp(xml_bytes + pos, "?>", 2u) != 0) {
                pos++;
            }
            pos = (pos + 2u <= len) ? (pos + 2u) : len;
            continue;
        }

        /* DOCTYPE / other <! ... > */
        if (pos + 2u <= len && xml_bytes[pos + 1u] == '!') {
            pos += 2u;
            while (pos < len && xml_bytes[pos] != '>') {
                pos++;
            }
            if (pos < len) {
                pos++;
            }
            continue;
        }

        /* Open or close tag */
        pos++; /* skip '<' */
        bool is_close = false;
        if (pos < len && xml_bytes[pos] == '/') {
            is_close = true;
            pos++;
        }
        while (pos < len && is_ascii_ws((unsigned char)xml_bytes[pos])) {
            pos++;
        }
        size_t name_start = pos;
        while (pos < len && !is_ascii_ws((unsigned char)xml_bytes[pos]) &&
               xml_bytes[pos] != '>' && xml_bytes[pos] != '/') {
            pos++;
        }
        size_t name_len = pos - name_start;

        /* Scan to closing '>' while respecting quoted attribute values */
        size_t attr_start = pos;
        char   in_quote   = '\0';
        while (pos < len) {
            char c = xml_bytes[pos];
            if (in_quote != '\0') {
                if (c == in_quote) {
                    in_quote = '\0';
                }
            } else {
                if (c == '"' || c == '\'') {
                    in_quote = c;
                } else if (c == '>') {
                    break;
                }
            }
            pos++;
        }
        size_t attr_end = pos;
        if (pos < len && xml_bytes[pos] == '>') {
            pos++;
        }

        bool self_closing = false;
        if (!is_close && attr_end > attr_start) {
            size_t k = attr_end;
            while (k > attr_start && is_ascii_ws((unsigned char)xml_bytes[k - 1u])) {
                k--;
            }
            if (k > attr_start && xml_bytes[k - 1u] == '/') {
                self_closing = true;
                attr_end     = k - 1u;
            }
        }

        if (name_len == 0) {
            continue;
        }
        webr_str_view_t local = xml_local_name(xml_bytes + name_start, name_len);

        if (!is_close) {
            /* Format detection on root/container tags */
            if (fmt == FEED_FMT_UNKNOWN) {
                if (ascii_ieq(local.ptr, local.len, "rss") ||
                    ascii_ieq(local.ptr, local.len, "channel") ||
                    ascii_ieq(local.ptr, local.len, "rdf")) {
                    fmt = FEED_FMT_RSS;
                } else if (ascii_ieq(local.ptr, local.len, "feed")) {
                    fmt = FEED_FMT_ATOM;
                } else if (ascii_ieq(local.ptr, local.len, "urlset") ||
                           ascii_ieq(local.ptr, local.len, "sitemapindex")) {
                    fmt = FEED_FMT_SITEMAP;
                }
            }

            /* Record open tags */
            if (fmt == FEED_FMT_RSS && ascii_ieq(local.ptr, local.len, "item")) {
                in_item = true;
                feed_record_clear(&rec);
                cur_tag[0] = '\0';
                continue;
            }
            if (fmt == FEED_FMT_ATOM && ascii_ieq(local.ptr, local.len, "entry")) {
                in_item = true;
                feed_record_clear(&rec);
                cur_tag[0] = '\0';
                continue;
            }
            if (fmt == FEED_FMT_SITEMAP && ascii_ieq(local.ptr, local.len, "url")) {
                in_url = true;
                feed_record_clear(&rec);
                cur_tag[0] = '\0';
                continue;
            }
            if (fmt == FEED_FMT_SITEMAP && ascii_ieq(local.ptr, local.len, "sitemap")) {
                in_sitemap = true;
                feed_record_clear(&rec);
                cur_tag[0] = '\0';
                continue;
            }

            /* Atom <link href="..." rel="..." /> */
            if (fmt == FEED_FMT_ATOM && ascii_ieq(local.ptr, local.len, "link")) {
                if (xml_attr_extract(xml_bytes + attr_start, attr_end - attr_start, "href", &attr_href) &&
                    attr_href.len > 0) {
                    bool has_rel = xml_attr_extract(xml_bytes + attr_start,
                                                    attr_end - attr_start, "rel", &attr_rel);
                    bool is_alt  = !has_rel || attr_rel.len == 0 ||
                                   ascii_ieq(attr_rel.data, attr_rel.len, "alternate");
                    if (in_item) {
                        if (rec.f_link.len == 0 || (is_alt && !rec.has_alt_link)) {
                            webr_sbuf_clear(&rec.f_link);
                            (void)webr_sbuf_append(&rec.f_link, attr_href.data, attr_href.len);
                            if (is_alt) {
                                rec.has_alt_link = true;
                            }
                        }
                    } else if (chan_link.len == 0 || is_alt) {
                        webr_sbuf_clear(&chan_link);
                        (void)webr_sbuf_append(&chan_link, attr_href.data, attr_href.len);
                    }
                }
                if (self_closing) {
                    continue;
                }
            }

            if (!self_closing && local.len < sizeof(cur_tag)) {
                bool capture = false;
                if (fmt == FEED_FMT_RSS) {
                    capture = ascii_ieq(local.ptr, local.len, "title") ||
                              ascii_ieq(local.ptr, local.len, "link") ||
                              ascii_ieq(local.ptr, local.len, "description") ||
                              ascii_ieq(local.ptr, local.len, "pubDate") ||
                              ascii_ieq(local.ptr, local.len, "guid");
                } else if (fmt == FEED_FMT_ATOM) {
                    capture = ascii_ieq(local.ptr, local.len, "title") ||
                              ascii_ieq(local.ptr, local.len, "summary") ||
                              ascii_ieq(local.ptr, local.len, "content") ||
                              ascii_ieq(local.ptr, local.len, "updated") ||
                              ascii_ieq(local.ptr, local.len, "published") ||
                              ascii_ieq(local.ptr, local.len, "id");
                } else if (fmt == FEED_FMT_SITEMAP) {
                    capture = ascii_ieq(local.ptr, local.len, "loc") ||
                              ascii_ieq(local.ptr, local.len, "lastmod") ||
                              ascii_ieq(local.ptr, local.len, "changefreq") ||
                              ascii_ieq(local.ptr, local.len, "priority");
                }
                if (capture) {
                    for (size_t k = 0; k < local.len; k++) {
                        cur_tag[k] = (char)tolower((unsigned char)local.ptr[k]);
                    }
                    cur_tag[local.len] = '\0';
                    webr_sbuf_clear(&text_acc);
                }
            }
        } else {
            /* Close tag: commit accumulated leaf field */
            if (cur_tag[0] != '\0' && ascii_ieq(local.ptr, local.len, cur_tag)) {
                sbuf_trim_in_place(&text_acc);
                if (text_acc.len > 0) {
                    if (fmt == FEED_FMT_RSS) {
                        if (in_item) {
                            if (strcmp(cur_tag, "title") == 0 && rec.f_title.len == 0) {
                                (void)webr_sbuf_append(&rec.f_title, text_acc.data, text_acc.len);
                            } else if (strcmp(cur_tag, "link") == 0 && rec.f_link.len == 0) {
                                (void)webr_sbuf_append(&rec.f_link, text_acc.data, text_acc.len);
                            } else if (strcmp(cur_tag, "description") == 0 && rec.f_desc.len == 0) {
                                (void)webr_sbuf_append(&rec.f_desc, text_acc.data, text_acc.len);
                            } else if (strcmp(cur_tag, "pubdate") == 0 && rec.f_date.len == 0) {
                                (void)webr_sbuf_append(&rec.f_date, text_acc.data, text_acc.len);
                            } else if (strcmp(cur_tag, "guid") == 0 && rec.f_id.len == 0) {
                                (void)webr_sbuf_append(&rec.f_id, text_acc.data, text_acc.len);
                            }
                        } else {
                            if (strcmp(cur_tag, "title") == 0 && chan_title.len == 0) {
                                (void)webr_sbuf_append(&chan_title, text_acc.data, text_acc.len);
                            } else if (strcmp(cur_tag, "link") == 0 && chan_link.len == 0) {
                                (void)webr_sbuf_append(&chan_link, text_acc.data, text_acc.len);
                            } else if (strcmp(cur_tag, "description") == 0 && chan_desc.len == 0) {
                                (void)webr_sbuf_append(&chan_desc, text_acc.data, text_acc.len);
                            }
                        }
                    } else if (fmt == FEED_FMT_ATOM) {
                        if (in_item) {
                            if (strcmp(cur_tag, "title") == 0 && rec.f_title.len == 0) {
                                (void)webr_sbuf_append(&rec.f_title, text_acc.data, text_acc.len);
                            } else if (strcmp(cur_tag, "summary") == 0) {
                                webr_sbuf_clear(&rec.f_desc);
                                (void)webr_sbuf_append(&rec.f_desc, text_acc.data, text_acc.len);
                            } else if (strcmp(cur_tag, "content") == 0 && rec.f_desc.len == 0) {
                                (void)webr_sbuf_append(&rec.f_desc, text_acc.data, text_acc.len);
                            } else if (strcmp(cur_tag, "updated") == 0) {
                                webr_sbuf_clear(&rec.f_date);
                                (void)webr_sbuf_append(&rec.f_date, text_acc.data, text_acc.len);
                            } else if (strcmp(cur_tag, "published") == 0 && rec.f_date.len == 0) {
                                (void)webr_sbuf_append(&rec.f_date, text_acc.data, text_acc.len);
                            } else if (strcmp(cur_tag, "id") == 0 && rec.f_id.len == 0) {
                                (void)webr_sbuf_append(&rec.f_id, text_acc.data, text_acc.len);
                            }
                        } else {
                            if (strcmp(cur_tag, "title") == 0 && chan_title.len == 0) {
                                (void)webr_sbuf_append(&chan_title, text_acc.data, text_acc.len);
                            } else if (strcmp(cur_tag, "updated") == 0 && chan_updated.len == 0) {
                                (void)webr_sbuf_append(&chan_updated, text_acc.data, text_acc.len);
                            }
                        }
                    } else if (fmt == FEED_FMT_SITEMAP && (in_url || in_sitemap)) {
                        if (strcmp(cur_tag, "loc") == 0 && rec.f_link.len == 0) {
                            (void)webr_sbuf_append(&rec.f_link, text_acc.data, text_acc.len);
                        } else if (strcmp(cur_tag, "lastmod") == 0 && rec.f_date.len == 0) {
                            (void)webr_sbuf_append(&rec.f_date, text_acc.data, text_acc.len);
                        } else if (strcmp(cur_tag, "changefreq") == 0 && rec.f_changefreq.len == 0) {
                            (void)webr_sbuf_append(&rec.f_changefreq, text_acc.data, text_acc.len);
                        } else if (strcmp(cur_tag, "priority") == 0 && rec.f_priority.len == 0) {
                            (void)webr_sbuf_append(&rec.f_priority, text_acc.data, text_acc.len);
                        }
                    }
                }
                cur_tag[0] = '\0';
                webr_sbuf_clear(&text_acc);
                continue;
            }

            /* Close record tags */
            if (fmt == FEED_FMT_RSS && in_item && ascii_ieq(local.ptr, local.len, "item")) {
                in_item = false;
                if (total_items < WEBR_FEED_MAX_ITEMS) {
                    yyjson_mut_val *item_obj = yyjson_mut_obj(jdoc);
                    add_sbuf_field(jdoc, item_obj, "title", &rec.f_title);
                    add_sbuf_field(jdoc, item_obj, "link", &rec.f_link);
                    add_sbuf_field(jdoc, item_obj, "description", &rec.f_desc);
                    add_sbuf_field(jdoc, item_obj, "pubDate", &rec.f_date);
                    add_sbuf_field(jdoc, item_obj, "guid", &rec.f_id);
                    yyjson_mut_arr_add_val(entries_arr, item_obj);
                    total_items++;
                } else {
                    truncated = true;
                    omitted_items++;
                }
                feed_record_clear(&rec);
            } else if (fmt == FEED_FMT_ATOM && in_item && ascii_ieq(local.ptr, local.len, "entry")) {
                in_item = false;
                if (total_items < WEBR_FEED_MAX_ITEMS) {
                    yyjson_mut_val *ent_obj = yyjson_mut_obj(jdoc);
                    add_sbuf_field(jdoc, ent_obj, "title", &rec.f_title);
                    add_sbuf_field(jdoc, ent_obj, "link", &rec.f_link);
                    add_sbuf_field(jdoc, ent_obj, "summary", &rec.f_desc);
                    add_sbuf_field(jdoc, ent_obj, "updated", &rec.f_date);
                    add_sbuf_field(jdoc, ent_obj, "id", &rec.f_id);
                    yyjson_mut_arr_add_val(entries_arr, ent_obj);
                    total_items++;
                } else {
                    truncated = true;
                    omitted_items++;
                }
                feed_record_clear(&rec);
            } else if (fmt == FEED_FMT_SITEMAP && in_url && ascii_ieq(local.ptr, local.len, "url")) {
                in_url = false;
                if (total_items < WEBR_FEED_MAX_ITEMS) {
                    yyjson_mut_val *uobj = yyjson_mut_obj(jdoc);
                    add_sbuf_field(jdoc, uobj, "loc", &rec.f_link);
                    add_sbuf_field(jdoc, uobj, "lastmod", &rec.f_date);
                    add_sbuf_field(jdoc, uobj, "changefreq", &rec.f_changefreq);
                    add_sbuf_field(jdoc, uobj, "priority", &rec.f_priority);
                    yyjson_mut_arr_add_val(urls_arr, uobj);
                    total_items++;
                } else {
                    truncated = true;
                    omitted_items++;
                }
                feed_record_clear(&rec);
            } else if (fmt == FEED_FMT_SITEMAP && in_sitemap &&
                       ascii_ieq(local.ptr, local.len, "sitemap")) {
                in_sitemap = false;
                if (total_items < WEBR_FEED_MAX_ITEMS) {
                    yyjson_mut_val *sobj = yyjson_mut_obj(jdoc);
                    add_sbuf_field(jdoc, sobj, "loc", &rec.f_link);
                    add_sbuf_field(jdoc, sobj, "lastmod", &rec.f_date);
                    yyjson_mut_arr_add_val(sitemaps_arr, sobj);
                    total_items++;
                } else {
                    truncated = true;
                    omitted_items++;
                }
                feed_record_clear(&rec);
            }
        }
    }

    if (fmt == FEED_FMT_UNKNOWN) {
        feed_record_free(&rec);
        webr_sbuf_free(&text_acc);
        webr_sbuf_free(&attr_href);
        webr_sbuf_free(&attr_rel);
        webr_sbuf_free(&chan_title);
        webr_sbuf_free(&chan_link);
        webr_sbuf_free(&chan_desc);
        webr_sbuf_free(&chan_updated);
        yyjson_mut_doc_free(jdoc);
        return WEBR_ERR_INVALID_ARG;
    }

    if (fmt == FEED_FMT_RSS) {
        yyjson_mut_obj_add_str(jdoc, feed_root, "format", "rss");
        add_sbuf_field(jdoc, feed_root, "title", &chan_title);
        add_sbuf_field(jdoc, feed_root, "link", &chan_link);
        add_sbuf_field(jdoc, feed_root, "description", &chan_desc);
        yyjson_mut_obj_add_val(jdoc, feed_root, "entries", entries_arr);
    } else if (fmt == FEED_FMT_ATOM) {
        yyjson_mut_obj_add_str(jdoc, feed_root, "format", "atom");
        add_sbuf_field(jdoc, feed_root, "title", &chan_title);
        add_sbuf_field(jdoc, feed_root, "link", &chan_link);
        add_sbuf_field(jdoc, feed_root, "updated", &chan_updated);
        yyjson_mut_obj_add_val(jdoc, feed_root, "entries", entries_arr);
    } else {
        yyjson_mut_obj_add_str(jdoc, feed_root, "format", "sitemap");
        if (yyjson_mut_arr_size(urls_arr) > 0) {
            yyjson_mut_obj_add_val(jdoc, feed_root, "urls", urls_arr);
        }
        if (yyjson_mut_arr_size(sitemaps_arr) > 0) {
            yyjson_mut_obj_add_val(jdoc, feed_root, "sitemaps", sitemaps_arr);
        }
    }

    size_t feed_jlen = 0;
    char  *feed_jstr = yyjson_mut_write(jdoc, 0, &feed_jlen);
    yyjson_mut_doc_free(jdoc);

    webr_snapshot_t *snap = (webr_snapshot_t *)calloc(1u, sizeof(*snap));
    if (!snap || !feed_jstr) {
        free(feed_jstr);
        free(snap);
        feed_record_free(&rec);
        webr_sbuf_free(&text_acc);
        webr_sbuf_free(&attr_href);
        webr_sbuf_free(&attr_rel);
        webr_sbuf_free(&chan_title);
        webr_sbuf_free(&chan_link);
        webr_sbuf_free(&chan_desc);
        webr_sbuf_free(&chan_updated);
        return WEBR_ERR_OOM;
    }

    webr_budget_init(&snap->budget, WEBR_FEED_SNAP_BUDGET);
    webr_arena_init(&snap->arena, WEBR_ARENA_DEFAULT_CHUNK_SIZE, &snap->budget);

    snap->is_feed       = true;
    snap->http_status   = http_status;
    snap->tier          = 0;
    snap->dom_epoch     = 0;
    snap->truncated     = truncated;
    snap->omitted_nodes = omitted_items;
    snap->url           = webr_arena_strdup(&snap->arena,
                                            (page_url && page_url[0] != '\0') ? page_url : "about:blank");
    snap->title         = webr_arena_strdup(&snap->arena,
                                            (chan_title.data && chan_title.len > 0) ? chan_title.data : "");
    snap->feed_json     = webr_arena_strndup(&snap->arena, feed_jstr, feed_jlen);

    free(feed_jstr);
    feed_record_free(&rec);
    webr_sbuf_free(&text_acc);
    webr_sbuf_free(&attr_href);
    webr_sbuf_free(&attr_rel);
    webr_sbuf_free(&chan_title);
    webr_sbuf_free(&chan_link);
    webr_sbuf_free(&chan_desc);
    webr_sbuf_free(&chan_updated);

    if (!snap->url || !snap->title || !snap->feed_json) {
        feed_snap_free_internal(snap);
        return WEBR_ERR_OOM;
    }

    *out_snap = snap;
    return WEBR_OK;
}
