#include "action/webr_action.h"
#include "js/webr_js.h"
#include "net/webr_net.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yyjson.h>

/* ==========================================================================
 * WebR Mode B Browser-like Input Action Executor (RFC-0003 §4.2 & §4.3)
 * ========================================================================== */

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

static char *heap_strndup(const char *s, size_t len) {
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

static char *heap_strdup(const char *s) {
    return s ? heap_strndup(s, strlen(s)) : NULL;
}

/* ==========================================================================
 * 1. DOM & Form Helpers
 * ========================================================================== */

static lxb_dom_element_t *find_element_by_id(lxb_html_document_t *lxb_doc,
                                             const char *id_ptr, size_t id_len) {
    if (!lxb_doc || !id_ptr || id_len == 0) {
        return NULL;
    }
    webr_str_view_t target = { id_ptr, id_len };
    lxb_dom_node_t *cur    = lxb_dom_interface_node(lxb_doc);
    while (cur) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            if (lxb_dom_node_tag_id(cur) == LXB_TAG_TEMPLATE) {
                while (cur && !cur->next) {
                    cur = cur->parent;
                }
                if (cur) {
                    cur = cur->next;
                }
                continue;
            }
            lxb_dom_element_t *el = lxb_dom_interface_element(cur);
            if (str_view_eq(webr_dom_get_attr(el, "id"), target)) {
                return el;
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
    return NULL;
}

static lxb_dom_element_t *nearest_ancestor_tag(lxb_dom_node_t *node, lxb_tag_id_t target_tag) {
    for (lxb_dom_node_t *p = node ? node->parent : NULL; p != NULL; p = p->parent) {
        if (p->type == LXB_DOM_NODE_TYPE_ELEMENT && lxb_dom_node_tag_id(p) == target_tag) {
            return lxb_dom_interface_element(p);
        }
    }
    return NULL;
}

static lxb_dom_element_t *get_form_owner(webr_document_t *doc, lxb_dom_element_t *ctl) {
    webr_str_view_t f_attr = webr_dom_get_attr(ctl, "form");
    if (f_attr.ptr && f_attr.len > 0 && doc && doc->lxb_doc) {
        lxb_dom_element_t *found = find_element_by_id(doc->lxb_doc, f_attr.ptr, f_attr.len);
        if (found && lxb_dom_node_tag_id(lxb_dom_interface_node(found)) == LXB_TAG_FORM) {
            return found;
        }
        return NULL;
    }
    return nearest_ancestor_tag(lxb_dom_interface_node(ctl), LXB_TAG_FORM);
}

static bool is_labelable_control(lxb_dom_element_t *el) {
    lxb_tag_id_t tag = lxb_dom_node_tag_id(lxb_dom_interface_node(el));
    if (tag == LXB_TAG_BUTTON || tag == LXB_TAG_SELECT || tag == LXB_TAG_TEXTAREA) {
        return true;
    }
    if (tag == LXB_TAG_INPUT) {
        webr_str_view_t it = webr_dom_get_attr(el, "type");
        return !(it.ptr && ascii_ieq(it.ptr, it.len, "hidden"));
    }
    return false;
}

static lxb_dom_element_t *resolve_label_target(webr_document_t *doc, lxb_dom_element_t *label_el) {
    webr_str_view_t for_attr = webr_dom_get_attr(label_el, "for");
    if (for_attr.ptr && for_attr.len > 0 && doc && doc->lxb_doc) {
        lxb_dom_element_t *target = find_element_by_id(doc->lxb_doc, for_attr.ptr, for_attr.len);
        if (target && is_labelable_control(target)) {
            return target;
        }
        return NULL;
    }

    lxb_dom_node_t *root = lxb_dom_interface_node(label_el);
    lxb_dom_node_t *cur  = root->first_child;
    while (cur && cur != root) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_dom_element_t *cel = lxb_dom_interface_element(cur);
            if (is_labelable_control(cel)) {
                return cel;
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
    return NULL;
}

static bool is_input_fillable_type(webr_str_view_t itype) {
    if (!itype.ptr || itype.len == 0) {
        return true;
    }
    return ascii_ieq(itype.ptr, itype.len, "text") ||
           ascii_ieq(itype.ptr, itype.len, "search") ||
           ascii_ieq(itype.ptr, itype.len, "email") ||
           ascii_ieq(itype.ptr, itype.len, "url") ||
           ascii_ieq(itype.ptr, itype.len, "tel") ||
           ascii_ieq(itype.ptr, itype.len, "number") ||
           ascii_ieq(itype.ptr, itype.len, "password") ||
           ascii_ieq(itype.ptr, itype.len, "date") ||
           ascii_ieq(itype.ptr, itype.len, "time") ||
           ascii_ieq(itype.ptr, itype.len, "datetime-local") ||
           ascii_ieq(itype.ptr, itype.len, "month") ||
           ascii_ieq(itype.ptr, itype.len, "week") ||
           ascii_ieq(itype.ptr, itype.len, "color") ||
           ascii_ieq(itype.ptr, itype.len, "range");
}

static bool is_contenteditable_el(const lxb_dom_element_t *el) {
    if (!webr_dom_has_attr(el, "contenteditable")) {
        return false;
    }
    webr_str_view_t ce = webr_dom_get_attr(el, "contenteditable");
    if (!ce.ptr || ce.len == 0) {
        return true;
    }
    return ascii_ieq(ce.ptr, ce.len, "true") ||
           ascii_ieq(ce.ptr, ce.len, "plaintext-only");
}

static void uncheck_sibling_radios(webr_document_t *doc, lxb_dom_element_t *radio_el) {
    if (!doc || !doc->lxb_doc || !radio_el) {
        return;
    }
    webr_str_view_t rname = webr_dom_get_attr(radio_el, "name");
    if (!rname.ptr || rname.len == 0) {
        return;
    }
    lxb_dom_element_t *owner_form = get_form_owner(doc, radio_el);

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
            if (tag == LXB_TAG_INPUT) {
                lxb_dom_element_t *other = lxb_dom_interface_element(cur);
                if (other != radio_el) {
                    webr_str_view_t ot = webr_dom_get_attr(other, "type");
                    if (ot.ptr && ascii_ieq(ot.ptr, ot.len, "radio")) {
                        webr_str_view_t on = webr_dom_get_attr(other, "name");
                        if (str_view_eq(on, rname) && get_form_owner(doc, other) == owner_form) {
                            webr_node_slot_t *oslot = webr_doc_slot_for_lxb(doc, cur);
                            if (oslot && webr_dom_get_input_checked(oslot)) {
                                (void)webr_dom_set_checked(doc, oslot, false);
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
}

static bool get_option_normalized_text(lxb_dom_node_t *opt_node, webr_sbuf_t *out) {
    webr_sbuf_clear(out);
    size_t      tlen = 0;
    lxb_char_t *txt  = lxb_dom_node_text_content(opt_node, &tlen);
    if (!txt) {
        return false;
    }
    bool in_ws = true;
    for (size_t i = 0; i < tlen; i++) {
        unsigned char c = (unsigned char)txt[i];
        if (is_ascii_ws(c)) {
            if (!in_ws) {
                (void)webr_sbuf_append_char(out, ' ');
                in_ws = true;
            }
        } else {
            (void)webr_sbuf_append_char(out, (char)c);
            in_ws = false;
        }
    }
    if (out->len > 0 && out->data[out->len - 1u] == ' ') {
        out->len--;
        out->data[out->len] = '\0';
    }
    (void)lxb_dom_document_destroy_text(opt_node->owner_document, txt);
    return true;
}

static bool option_is_disabled(lxb_dom_element_t *opt_el) {
    if (webr_dom_is_disabled(opt_el)) {
        return true;
    }
    lxb_dom_element_t *og = nearest_ancestor_tag(lxb_dom_interface_node(opt_el), LXB_TAG_OPTGROUP);
    return og != NULL && webr_dom_is_disabled(og);
}

static webr_status_t update_select_options(webr_document_t *doc, lxb_dom_element_t *sel_el,
                                           yyjson_val *root_obj, webr_err_state_t *err) {
    const char *req_vals[64];
    size_t      req_lens[64];
    size_t      req_count = 0;

    yyjson_val *vals_v = yyjson_obj_get(root_obj, "values");
    yyjson_val *val_v  = yyjson_obj_get(root_obj, "value");

    if (vals_v && yyjson_is_arr(vals_v)) {
        size_t      idx  = 0;
        size_t      max  = 0;
        yyjson_val *item = NULL;
        yyjson_arr_foreach(vals_v, idx, max, item) {
            if (!yyjson_is_str(item)) {
                webr_err_set(err, WEBR_ERR_INVALID_ARG, "select values[] elements must be strings");
                return WEBR_ERR_INVALID_ARG;
            }
            if (req_count < 64u) {
                req_vals[req_count] = yyjson_get_str(item);
                req_lens[req_count] = yyjson_get_len(item);
                req_count++;
            }
        }
    } else if (val_v && yyjson_is_str(val_v)) {
        req_vals[0] = yyjson_get_str(val_v);
        req_lens[0] = yyjson_get_len(val_v);
        req_count   = 1u;
    } else {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "select action requires 'value' or 'values'");
        return WEBR_ERR_INVALID_ARG;
    }

    bool is_mult = webr_dom_has_attr(sel_el, "multiple");
    if (!is_mult && req_count == 0) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "single select requires at least one value");
        return WEBR_ERR_INVALID_ARG;
    }

    lxb_dom_node_t  *root_n  = lxb_dom_interface_node(sel_el);
    lxb_dom_node_t **opts    = NULL;
    size_t           opt_cnt = 0;
    size_t           opt_cap = 0;

    lxb_dom_node_t *cur = root_n->first_child;
    while (cur && cur != root_n) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT &&
            lxb_dom_node_tag_id(cur) == LXB_TAG_OPTION) {
            if (opt_cnt == opt_cap) {
                size_t           ncap = (opt_cap == 0) ? 16u : (opt_cap * 2u);
                lxb_dom_node_t **next = (lxb_dom_node_t **)realloc(opts, ncap * sizeof(*opts));
                if (!next) {
                    free(opts);
                    webr_err_set(err, WEBR_ERR_OOM, "OOM listing select options");
                    return WEBR_ERR_OOM;
                }
                opts    = next;
                opt_cap = ncap;
            }
            opts[opt_cnt++] = cur;
        }
        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur != root_n && !cur->next) {
                cur = cur->parent;
            }
            if (cur != root_n) {
                cur = cur->next;
            }
        }
    }

    if (opt_cnt == 0) {
        free(opts);
        webr_err_set(err, WEBR_ERR_NOT_FOUND, "select element contains no options");
        return WEBR_ERR_NOT_FOUND;
    }

    bool *sel_flags = (bool *)calloc(opt_cnt, sizeof(bool));
    if (!sel_flags) {
        free(opts);
        webr_err_set(err, WEBR_ERR_OOM, "OOM allocating option flags");
        return WEBR_ERR_OOM;
    }

    webr_sbuf_t lbl_sb;
    webr_sbuf_init(&lbl_sb, NULL);

    size_t match_target_count = is_mult ? req_count : 1u;
    for (size_t r = 0; r < match_target_count; r++) {
        bool found_one = false;
        for (size_t i = 0; i < opt_cnt; i++) {
            lxb_dom_element_t *oel = lxb_dom_interface_element(opts[i]);
            if (option_is_disabled(oel)) {
                continue;
            }
            bool matched = false;
            if (webr_dom_has_attr(oel, "value")) {
                webr_str_view_t ov = webr_dom_get_attr(oel, "value");
                if (ov.len == req_lens[r] &&
                    (ov.len == 0 || (ov.ptr && memcmp(ov.ptr, req_vals[r], ov.len) == 0))) {
                    matched = true;
                }
            }
            if (!matched) {
                (void)get_option_normalized_text(opts[i], &lbl_sb);
                if (lbl_sb.len == req_lens[r] &&
                    (lbl_sb.len == 0 ||
                     (lbl_sb.data && memcmp(lbl_sb.data, req_vals[r], lbl_sb.len) == 0))) {
                    matched = true;
                }
            }
            if (matched) {
                sel_flags[i] = true;
                found_one    = true;
                break;
            }
        }
        if (!found_one) {
            webr_sbuf_free(&lbl_sb);
            free(sel_flags);
            free(opts);
            webr_err_set(err, WEBR_ERR_NOT_FOUND, "no matching enabled <option> found in <select>");
            return WEBR_ERR_NOT_FOUND;
        }
    }

    webr_status_t st = WEBR_OK;
    for (size_t i = 0; i < opt_cnt; i++) {
        webr_node_slot_t *oslot = webr_doc_slot_for_lxb(doc, opts[i]);
        if (oslot) {
            st = webr_dom_set_selected(doc, oslot, sel_flags[i]);
            if (st != WEBR_OK) {
                webr_err_set(err, st, "failed to update option selected state");
                break;
            }
        }
    }

    webr_sbuf_free(&lbl_sb);
    free(sel_flags);
    free(opts);
    return st;
}

/* ==========================================================================
 * 2. JSON Locator Parsing & Navigation / Form Submit Helpers
 * ========================================================================== */

static bool parse_locator_from_json(yyjson_val *loc_obj, webr_locator_t *out_loc,
                                    webr_err_state_t *err) {
    memset(out_loc, 0, sizeof(*out_loc));
    out_loc->nth = -1;

    if (!loc_obj || !yyjson_is_obj(loc_obj)) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "action locator must be a JSON object");
        return false;
    }

    yyjson_val *within_v = yyjson_obj_get(loc_obj, "within_ref");
    if (within_v && yyjson_is_str(within_v)) {
        uint32_t wid = 0;
        if (!webr_parse_ref_str(yyjson_get_str(within_v), &wid)) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "invalid within_ref format");
            return false;
        }
        out_loc->within_ref = wid;
    }

    yyjson_val *ref_v = yyjson_obj_get(loc_obj, "ref");
    if (ref_v) {
        if (!yyjson_is_str(ref_v)) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "locator.ref must be a string");
            return false;
        }
        uint32_t rid = 0;
        if (!webr_parse_ref_str(yyjson_get_str(ref_v), &rid)) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "invalid ref string (expected 'n<digits>')");
            return false;
        }
        out_loc->kind   = WEBR_LOC_REF;
        out_loc->ref_id = rid;
        return true;
    }

    yyjson_val *sel_v = yyjson_obj_get(loc_obj, "selector");
    if (sel_v) {
        if (!yyjson_is_str(sel_v)) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "locator.selector must be a string");
            return false;
        }
        out_loc->kind         = WEBR_LOC_SELECTOR;
        out_loc->selector     = yyjson_get_str(sel_v);
        out_loc->selector_len = yyjson_get_len(sel_v);
        return true;
    }

    yyjson_val *role_v = yyjson_obj_get(loc_obj, "role");
    yyjson_val *name_v = yyjson_obj_get(loc_obj, "name");
    if (role_v || name_v) {
        out_loc->kind = WEBR_LOC_SEMANTIC;
        if (role_v) {
            if (!yyjson_is_str(role_v)) {
                webr_err_set(err, WEBR_ERR_INVALID_ARG, "locator.role must be a string");
                return false;
            }
            webr_role_t parsed_role = WEBR_ROLE_DOCUMENT;
            if (!webr_role_from_str(yyjson_get_str(role_v), yyjson_get_len(role_v), &parsed_role)) {
                webr_err_set(err, WEBR_ERR_INVALID_ARG, "unknown semantic role in locator");
                return false;
            }
            out_loc->role     = parsed_role;
            out_loc->has_role = true;
        }
        if (name_v) {
            if (!yyjson_is_str(name_v)) {
                webr_err_set(err, WEBR_ERR_INVALID_ARG, "locator.name must be a string");
                return false;
            }
            out_loc->name     = yyjson_get_str(name_v);
            out_loc->name_len = yyjson_get_len(name_v);
        }
        yyjson_val *exact_v = yyjson_obj_get(loc_obj, "exact");
        if (exact_v && yyjson_is_bool(exact_v)) {
            out_loc->exact = yyjson_get_bool(exact_v);
        }
        yyjson_val *nth_v = yyjson_obj_get(loc_obj, "nth");
        if (nth_v && yyjson_is_int(nth_v)) {
            int64_t nv = yyjson_get_sint(nth_v);
            if (nv >= 0 && nv <= INT32_MAX) {
                out_loc->nth = (int32_t)nv;
            }
        }
        return true;
    }

    webr_err_set(err, WEBR_ERR_INVALID_ARG,
                 "locator must specify ref, selector, or role/name");
    return false;
}

static uint32_t lookup_snap_ref_for_id(const webr_snapshot_t *snap, webr_node_id_t nid) {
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

static uint32_t parse_u32_opt(yyjson_val *root, const char *key, uint32_t def_val) {
    yyjson_val *v = yyjson_obj_get(root, key);
    if (!v) {
        return def_val;
    }
    if (yyjson_is_uint(v)) {
        uint64_t uv = yyjson_get_uint(v);
        return (uv > UINT32_MAX) ? UINT32_MAX : (uint32_t)uv;
    }
    if (yyjson_is_sint(v)) {
        int64_t sv = yyjson_get_sint(v);
        if (sv >= 0) {
            return (sv > (int64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)sv;
        }
    }
    return def_val;
}

/* Delegate exact WHATWG form serialization to Mode A via synthetic submit action */
static webr_status_t build_form_nav_via_mode_a(webr_document_t *doc,
                                               const webr_snapshot_t *last_snap,
                                               const char *page_url,
                                               webr_node_id_t submit_target_id,
                                               webr_action_nav_req_t *out_nav_req,
                                               webr_err_state_t *err) {
    uint32_t ref_id = lookup_snap_ref_for_id(last_snap, submit_target_id);
    if (ref_id > 0) {
        char synth[96];
        int  slen = snprintf(synth, sizeof(synth),
                             "{\"op\":\"submit\",\"locator\":{\"ref\":\"n%u\"}}", ref_id);
        if (slen <= 0 || (size_t)slen >= sizeof(synth)) {
            webr_err_set(err, WEBR_ERR_INTERNAL, "failed to format synthetic submit JSON");
            return WEBR_ERR_INTERNAL;
        }
        return webr_action_execute_mode_a(doc, last_snap, page_url, synth, (size_t)slen,
                                          out_nav_req, NULL, err);
    }

    /* Node was created dynamically after last_snap (or last_snap is NULL):
     * construct a minimal 1-node stack snapshot mapping "n1" -> submit_target_id. */
    webr_agent_node_t synth_node;
    memset(&synth_node, 0, sizeof(synth_node));
    synth_node.source_node  = submit_target_id;
    synth_node.ref_id       = 1u;
    synth_node.parent_idx   = WEBR_INDEX_NONE;
    synth_node.first_child  = WEBR_INDEX_NONE;
    synth_node.next_sibling = WEBR_INDEX_NONE;

    webr_snapshot_t synth_snap;
    memset(&synth_snap, 0, sizeof(synth_snap));
    synth_snap.nodes      = &synth_node;
    synth_snap.node_count = 1u;
    synth_snap.node_cap   = 1u;

    static const char k_synth[] = "{\"op\":\"submit\",\"locator\":{\"ref\":\"n1\"}}";
    return webr_action_execute_mode_a(doc, &synth_snap, page_url, k_synth, sizeof(k_synth) - 1u,
                                      out_nav_req, NULL, err);
}

static bool is_same_doc_hash_url(const char *base_url, const char *target_href) {
    if (!base_url || !target_href) {
        return false;
    }
    const char *thash = strchr(target_href, '#');
    if (!thash) {
        return false;
    }
    size_t      tbase_len = (size_t)(thash - target_href);
    const char *bhash     = strchr(base_url, '#');
    size_t      bbase_len = bhash ? (size_t)(bhash - base_url) : strlen(base_url);
    return (tbase_len == bbase_len) && (memcmp(base_url, target_href, bbase_len) == 0);
}

static char *make_hash_only_url(const char *base_url, const char *hash_part, size_t hash_len) {
    const char *base      = (base_url && base_url[0] != '\0') ? base_url : "about:blank";
    const char *old_hash  = strchr(base, '#');
    size_t      base_len  = old_hash ? (size_t)(old_hash - base) : strlen(base);
    char       *res       = (char *)malloc(base_len + hash_len + 1u);
    if (!res) {
        return NULL;
    }
    memcpy(res, base, base_len);
    memcpy(res + base_len, hash_part, hash_len);
    res[base_len + hash_len] = '\0';
    return res;
}

static webr_status_t trigger_form_submit_mode_b(webr_document_t *doc, webr_js_ctx_t *jctx,
                                                const webr_snapshot_t *last_snap,
                                                const char *base_url,
                                                lxb_dom_element_t *form_el,
                                                webr_node_id_t submit_target_id,
                                                webr_action_nav_req_t *out_nav_req,
                                                bool *out_will_nav,
                                                webr_err_state_t *err) {
    webr_node_id_t form_id = webr_doc_id_for_lxb(doc, lxb_dom_interface_node(form_el));
    if (form_id == WEBR_NODE_ID_NULL) {
        webr_err_set(err, WEBR_ERR_STALE_NODE, "form node is stale");
        return WEBR_ERR_STALE_NODE;
    }

    bool          submit_prevented = false;
    webr_status_t st               = webr_js_dispatch_submit(jctx, form_id, &submit_prevented);
    if (st != WEBR_OK) {
        webr_err_set(err, st, "JS submit event dispatch failed");
        return st;
    }

    if (!submit_prevented) {
        /* Prefer original submitter if still in tree and enabled; else fall back to form_id */
        webr_node_id_t eff = form_id;
        if (submit_target_id != WEBR_NODE_ID_NULL && submit_target_id != form_id) {
            webr_node_slot_t *tslot = webr_doc_resolve_id(doc, submit_target_id);
            if (tslot && tslot->lxb_node && (tslot->flags & WEBR_NF_IN_TREE) &&
                tslot->lxb_node->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                !webr_dom_is_disabled(lxb_dom_interface_element(tslot->lxb_node))) {
                eff = submit_target_id;
            }
        }

        webr_action_nav_req_t local_req;
        memset(&local_req, 0, sizeof(local_req));
        webr_action_nav_req_t *dest = out_nav_req ? out_nav_req : &local_req;

        st = build_form_nav_via_mode_a(doc, last_snap, base_url, eff, dest, err);
        if (eff != form_id &&
            (st == WEBR_ERR_DISABLED || st == WEBR_ERR_NOT_VISIBLE || st == WEBR_ERR_STALE_NODE)) {
            webr_err_clear(err);
            st = build_form_nav_via_mode_a(doc, last_snap, base_url, form_id, dest, err);
        }
        if (st == WEBR_OK && dest->should_navigate) {
            *out_will_nav = true;
        }
        if (!out_nav_req) {
            webr_action_nav_req_free(&local_req);
        }
    }
    return st;
}

static webr_status_t consume_js_nav_intent(webr_js_ctx_t *jctx, const char *base_url,
                                           webr_action_nav_req_t *out_nav_req,
                                           bool *out_will_nav, char **io_hash_url,
                                           webr_err_state_t *err) {
    webr_js_nav_intent_t js_nav;
    memset(&js_nav, 0, sizeof(js_nav));
    if (!webr_js_take_nav_intent(jctx, &js_nav) || !js_nav.pending) {
        webr_js_nav_intent_free(&js_nav);
        return WEBR_OK;
    }

    const char *raw_url = (js_nav.url && js_nav.url[0] != '\0') ? js_nav.url : "";
    bool        is_post = (js_nav.method && ascii_ieq(js_nav.method, strlen(js_nav.method), "post"));

    if (!is_post && raw_url[0] == '#') {
        char *h = make_hash_only_url(base_url, raw_url, strlen(raw_url));
        webr_js_nav_intent_free(&js_nav);
        if (!h) {
            webr_err_set(err, WEBR_ERR_OOM, "OOM constructing hash URL");
            return WEBR_ERR_OOM;
        }
        free(*io_hash_url);
        *io_hash_url = h;
        return WEBR_OK;
    }

    webr_parsed_url_t parsed;
    memset(&parsed, 0, sizeof(parsed));
    if (!webr_url_parse(raw_url, base_url, &parsed) ||
        !parsed.href || !webr_url_is_allowed_scheme(parsed.scheme)) {
        webr_url_free(&parsed);
        webr_js_nav_intent_free(&js_nav);
        return WEBR_OK;
    }

    if (!is_post && is_same_doc_hash_url(base_url, parsed.href)) {
        char *h = heap_strdup(parsed.href);
        webr_url_free(&parsed);
        webr_js_nav_intent_free(&js_nav);
        if (!h) {
            webr_err_set(err, WEBR_ERR_OOM, "OOM copying hash URL");
            return WEBR_ERR_OOM;
        }
        free(*io_hash_url);
        *io_hash_url = h;
        return WEBR_OK;
    }

    *out_will_nav = true;
    if (out_nav_req) {
        webr_action_nav_req_free(out_nav_req);
        out_nav_req->should_navigate = true;
        out_nav_req->method          = heap_strdup((js_nav.method && js_nav.method[0] != '\0')
                                                       ? js_nav.method
                                                       : "GET");
        out_nav_req->url             = heap_strdup(parsed.href);
        if (js_nav.content_type && js_nav.content_type[0] != '\0') {
            out_nav_req->content_type = heap_strdup(js_nav.content_type);
        }
        if (js_nav.body && js_nav.body_len > 0) {
            out_nav_req->body = (char *)malloc(js_nav.body_len + 1u);
            if (out_nav_req->body) {
                memcpy(out_nav_req->body, js_nav.body, js_nav.body_len);
                out_nav_req->body[js_nav.body_len] = '\0';
                out_nav_req->body_len              = js_nav.body_len;
            }
        }
        bool alloc_failed = !out_nav_req->method || !out_nav_req->url ||
                            (js_nav.content_type && js_nav.content_type[0] != '\0' &&
                             !out_nav_req->content_type) ||
                            (js_nav.body && js_nav.body_len > 0 && !out_nav_req->body);
        if (alloc_failed) {
            webr_action_nav_req_free(out_nav_req);
            webr_url_free(&parsed);
            webr_js_nav_intent_free(&js_nav);
            webr_err_set(err, WEBR_ERR_OOM, "OOM copying JS navigation intent");
            return WEBR_ERR_OOM;
        }
    }

    webr_url_free(&parsed);
    webr_js_nav_intent_free(&js_nav);
    return WEBR_OK;
}

static webr_status_t write_mode_b_summary(const char *op_str, uint32_t ref_id,
                                          bool navigated, uint64_t dom_epoch,
                                          const char *url_str,
                                          webr_buf_t *out_summary_json) {
    if (!out_summary_json) {
        return WEBR_OK;
    }
    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!jdoc) {
        return WEBR_ERR_OOM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(jdoc);
    if (!root) {
        yyjson_mut_doc_free(jdoc);
        return WEBR_ERR_OOM;
    }
    yyjson_mut_doc_set_root(jdoc, root);

    yyjson_mut_obj_add_bool(jdoc, root, "ok", true);
    yyjson_mut_obj_add_str(jdoc, root, "mode", "browser_input");
    yyjson_mut_obj_add_strcpy(jdoc, root, "op", op_str);
    if (ref_id > 0) {
        char rbuf[24];
        (void)snprintf(rbuf, sizeof(rbuf), "n%u", ref_id);
        yyjson_mut_obj_add_strcpy(jdoc, root, "node_ref", rbuf);
    } else {
        yyjson_mut_obj_add_str(jdoc, root, "node_ref", "");
    }
    yyjson_mut_obj_add_bool(jdoc, root, "navigated", navigated);
    yyjson_mut_obj_add_uint(jdoc, root, "dom_epoch", dom_epoch);
    yyjson_mut_obj_add_strcpy(jdoc, root, "url",
                              (url_str && url_str[0] != '\0') ? url_str : "about:blank");

    size_t jlen = 0;
    char  *jstr = yyjson_mut_write(jdoc, 0, &jlen);
    yyjson_mut_doc_free(jdoc);
    if (!jstr) {
        return WEBR_ERR_OOM;
    }
    out_summary_json->data = jstr;
    out_summary_json->len  = jlen;
    return WEBR_OK;
}

/* ==========================================================================
 * 3. Mode B Public Entrypoint: webr_action_execute_mode_b
 * ========================================================================== */

webr_status_t webr_action_execute_mode_b(webr_document_t *doc, webr_js_ctx_t *jctx,
                                         const webr_snapshot_t *last_snap,
                                         const char *page_url,
                                         const char *action_json, size_t action_len,
                                         webr_action_nav_req_t *out_nav_req,
                                         webr_buf_t *out_summary_json,
                                         webr_err_state_t *err) {
    if (out_nav_req) {
        memset(out_nav_req, 0, sizeof(*out_nav_req));
    }
    if (out_summary_json) {
        out_summary_json->data = NULL;
        out_summary_json->len  = 0;
    }

    if (!doc || !jctx || !action_json || action_len == 0) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "invalid arguments to webr_action_execute_mode_b");
        return WEBR_ERR_INVALID_ARG;
    }

    /* Copy page_url & doc->base_url before JS execution so history.pushState cannot dangle them */
    const char *init_url = (page_url && page_url[0] != '\0')
                               ? page_url
                               : ((doc->base_url && doc->base_url[0] != '\0')
                                      ? doc->base_url
                                      : "about:blank");
    char *saved_url     = heap_strdup(init_url);
    char *orig_base_url = (doc->base_url && doc->base_url[0] != '\0')
                              ? heap_strdup(doc->base_url)
                              : NULL;
    char *hash_url      = NULL;
    if (!saved_url) {
        free(orig_base_url);
        webr_err_set(err, WEBR_ERR_OOM, "OOM copying page URL");
        return WEBR_ERR_OOM;
    }

    yyjson_doc *jdoc = yyjson_read(action_json, action_len, 0);
    if (!jdoc) {
        free(saved_url);
        free(orig_base_url);
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "failed to parse action JSON");
        return WEBR_ERR_INVALID_ARG;
    }

    yyjson_val *root = yyjson_doc_get_root(jdoc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(jdoc);
        free(saved_url);
        free(orig_base_url);
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "action payload must be a JSON object");
        return WEBR_ERR_INVALID_ARG;
    }

    yyjson_val *op_v = yyjson_obj_get(root, "op");
    if (!op_v || !yyjson_is_str(op_v)) {
        yyjson_doc_free(jdoc);
        free(saved_url);
        free(orig_base_url);
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "action JSON missing string field 'op'");
        return WEBR_ERR_INVALID_ARG;
    }
    const char *op_str = yyjson_get_str(op_v);

    uint32_t settle_quiet_ms = parse_u32_opt(root, "settle_quiet_ms", 120u);
    uint32_t timeout_ms      = parse_u32_opt(root, "timeout_ms", 5000u);

    yyjson_val    *loc_obj = yyjson_obj_get(root, "locator");
    webr_locator_t loc;
    if (!parse_locator_from_json(loc_obj ? loc_obj : root, &loc, err)) {
        yyjson_doc_free(jdoc);
        free(saved_url);
        free(orig_base_url);
        return WEBR_ERR_INVALID_ARG;
    }

    webr_node_id_t target_id = WEBR_NODE_ID_NULL;
    webr_status_t  st        = webr_locator_resolve(doc, last_snap, &loc, &target_id, err);
    if (st != WEBR_OK) {
        goto cleanup;
    }

    st = webr_action_check_actionable(doc, target_id, err);
    if (st != WEBR_OK) {
        goto cleanup;
    }

    webr_node_slot_t *slot = webr_doc_resolve_id(doc, target_id);
    if (!slot || !slot->lxb_node) {
        webr_err_set(err, WEBR_ERR_STALE_NODE, "target node became stale");
        st = WEBR_ERR_STALE_NODE;
        goto cleanup;
    }

    lxb_dom_node_t *node = slot->lxb_node;
    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT && node->parent &&
        node->parent->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        node      = node->parent;
        slot      = webr_doc_slot_for_lxb(doc, node);
        target_id = webr_doc_id_for_lxb(doc, node);
        if (!slot) {
            webr_err_set(err, WEBR_ERR_STALE_NODE, "parent element slot missing");
            st = WEBR_ERR_STALE_NODE;
            goto cleanup;
        }
    }

    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "action target is not an element");
        st = WEBR_ERR_INVALID_ARG;
        goto cleanup;
    }

    lxb_dom_element_t *el       = lxb_dom_interface_element(node);
    lxb_tag_id_t       tag      = lxb_dom_node_tag_id(node);
    uint32_t           node_ref = (loc.kind == WEBR_LOC_REF)
                                      ? loc.ref_id
                                      : lookup_snap_ref_for_id(last_snap, target_id);
    bool will_navigate = false;

    /* ----------------------------------------------------------------------
     * Dispatch Mode B Browser-like Input Operations
     * ---------------------------------------------------------------------- */
    if (strcmp(op_str, "focus") == 0) {
        st = webr_js_dispatch_focus(jctx, target_id);
        if (st != WEBR_OK) {
            webr_err_set(err, st, "JS focus dispatch failed");
            goto cleanup;
        }
    } else if (strcmp(op_str, "fill") == 0) {
        yyjson_val *val_v = yyjson_obj_get(root, "value");
        if (!val_v || !yyjson_is_str(val_v)) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "fill action requires string field 'value'");
            st = WEBR_ERR_INVALID_ARG;
            goto cleanup;
        }
        const char *fval       = yyjson_get_str(val_v);
        size_t      flen       = yyjson_get_len(val_v);
        bool        key_by_key = false;
        yyjson_val *kbk_v      = yyjson_obj_get(root, "key_by_key");
        if (kbk_v && yyjson_is_bool(kbk_v)) {
            key_by_key = yyjson_get_bool(kbk_v);
        }

        if (webr_dom_has_attr(el, "readonly")) {
            webr_err_set(err, WEBR_ERR_DISABLED, "cannot fill readonly input element");
            st = WEBR_ERR_DISABLED;
            goto cleanup;
        }
        if (tag == LXB_TAG_INPUT) {
            webr_str_view_t it = webr_dom_get_attr(el, "type");
            if (!is_input_fillable_type(it)) {
                webr_err_set(err, WEBR_ERR_INVALID_ARG, "input type does not support fill");
                st = WEBR_ERR_INVALID_ARG;
                goto cleanup;
            }
        } else if (tag != LXB_TAG_TEXTAREA && !is_contenteditable_el(el)) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG,
                         "fill target must be <input>, <textarea>, or contenteditable");
            st = WEBR_ERR_INVALID_ARG;
            goto cleanup;
        }

        st = webr_js_dispatch_fill(jctx, target_id, fval, flen, key_by_key);
        if (st != WEBR_OK) {
            webr_err_set(err, st, "JS fill dispatch failed");
            goto cleanup;
        }
    } else if (strcmp(op_str, "select") == 0) {
        lxb_dom_element_t *sel_el = el;
        if (tag == LXB_TAG_OPTION) {
            sel_el = nearest_ancestor_tag(node, LXB_TAG_SELECT);
        }
        if (!sel_el || lxb_dom_node_tag_id(lxb_dom_interface_node(sel_el)) != LXB_TAG_SELECT) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "select target must be a <select> element");
            st = WEBR_ERR_INVALID_ARG;
            goto cleanup;
        }
        webr_node_id_t sel_id = webr_doc_id_for_lxb(doc, lxb_dom_interface_node(sel_el));
        st = update_select_options(doc, sel_el, root, err);
        if (st != WEBR_OK) {
            goto cleanup;
        }
        doc->active_node_id = sel_id;
        st = webr_js_dispatch_select(jctx, sel_id);
        if (st != WEBR_OK) {
            webr_err_set(err, st, "JS select dispatch failed");
            goto cleanup;
        }
    } else if (strcmp(op_str, "check") == 0 || strcmp(op_str, "uncheck") == 0) {
        bool want_check = (strcmp(op_str, "check") == 0);

        if (tag == LXB_TAG_LABEL) {
            lxb_dom_element_t *fwd = resolve_label_target(doc, el);
            if (fwd && fwd != el) {
                webr_node_id_t fwd_id = webr_doc_id_for_lxb(doc, lxb_dom_interface_node(fwd));
                st = webr_action_check_actionable(doc, fwd_id, err);
                if (st != WEBR_OK) {
                    goto cleanup;
                }
                el        = fwd;
                node      = lxb_dom_interface_node(el);
                tag       = lxb_dom_node_tag_id(node);
                slot      = webr_doc_resolve_id(doc, fwd_id);
                target_id = fwd_id;
            }
        }

        if (tag != LXB_TAG_INPUT) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "check/uncheck target must be checkbox or radio");
            st = WEBR_ERR_INVALID_ARG;
            goto cleanup;
        }
        webr_str_view_t it       = webr_dom_get_attr(el, "type");
        bool            is_check = it.ptr && ascii_ieq(it.ptr, it.len, "checkbox");
        bool            is_radio = it.ptr && ascii_ieq(it.ptr, it.len, "radio");
        if (!is_check && !is_radio) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "check/uncheck target must be checkbox or radio");
            st = WEBR_ERR_INVALID_ARG;
            goto cleanup;
        }
        if (is_radio && !want_check) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "radio buttons cannot be unchecked directly");
            st = WEBR_ERR_INVALID_ARG;
            goto cleanup;
        }

        bool was_checked = webr_dom_get_input_checked(slot);
        doc->active_node_id = target_id;
        if (want_check != was_checked) {
            if (is_radio) {
                uncheck_sibling_radios(doc, el);
            }
            st = webr_dom_set_checked(doc, slot, want_check);
            if (st != WEBR_OK) {
                webr_err_set(err, st, "failed to set checked state");
                goto cleanup;
            }
            st = webr_js_dispatch_select(jctx, target_id);
            if (st != WEBR_OK) {
                webr_err_set(err, st, "JS check input/change dispatch failed");
                goto cleanup;
            }
        }
    } else if (strcmp(op_str, "press") == 0) {
        yyjson_val *key_v = yyjson_obj_get(root, "key");
        if (!key_v || !yyjson_is_str(key_v) || yyjson_get_len(key_v) == 0) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "press action requires non-empty string 'key'");
            st = WEBR_ERR_INVALID_ARG;
            goto cleanup;
        }
        const char *key_str   = yyjson_get_str(key_v);
        bool        prevented = false;
        st = webr_js_dispatch_press(jctx, target_id, key_str, &prevented);
        if (st != WEBR_OK) {
            webr_err_set(err, st, "JS press dispatch failed");
            goto cleanup;
        }

        if (!prevented && strcmp(key_str, "Enter") == 0) {
            webr_node_slot_t *cur_slot = webr_doc_resolve_id(doc, target_id);
            if (cur_slot && cur_slot->lxb_node && (cur_slot->flags & WEBR_NF_IN_TREE) &&
                cur_slot->lxb_node->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                lxb_dom_node_tag_id(cur_slot->lxb_node) == LXB_TAG_INPUT) {
                lxb_dom_element_t *cur_el  = lxb_dom_interface_element(cur_slot->lxb_node);
                lxb_dom_element_t *form_el = get_form_owner(doc, cur_el);
                if (form_el) {
                    st = trigger_form_submit_mode_b(doc, jctx, last_snap, saved_url,
                                                    form_el, target_id, out_nav_req,
                                                    &will_navigate, err);
                    if (st != WEBR_OK) {
                        goto cleanup;
                    }
                }
            }
        }
    } else if (strcmp(op_str, "submit") == 0) {
        lxb_dom_element_t *form_el = (tag == LXB_TAG_FORM) ? el : get_form_owner(doc, el);
        if (!form_el) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "submit target is not associated with a <form>");
            st = WEBR_ERR_INVALID_ARG;
            goto cleanup;
        }
        st = trigger_form_submit_mode_b(doc, jctx, last_snap, saved_url,
                                        form_el, target_id, out_nav_req,
                                        &will_navigate, err);
        if (st != WEBR_OK) {
            goto cleanup;
        }
    } else if (strcmp(op_str, "click") == 0) {
        /* 1. Resolve <label> forwarding to associated control */
        if (tag == LXB_TAG_LABEL) {
            lxb_dom_element_t *fwd = resolve_label_target(doc, el);
            if (fwd && fwd != el) {
                webr_node_id_t fwd_id = webr_doc_id_for_lxb(doc, lxb_dom_interface_node(fwd));
                st = webr_action_check_actionable(doc, fwd_id, err);
                if (st != WEBR_OK) {
                    goto cleanup;
                }
                el        = fwd;
                node      = lxb_dom_interface_node(el);
                tag       = lxb_dom_node_tag_id(node);
                slot      = webr_doc_resolve_id(doc, fwd_id);
                target_id = fwd_id;
            }
        }

        bool prevented = false;
        st = webr_js_dispatch_click(jctx, target_id, &prevented);
        if (st != WEBR_OK) {
            webr_err_set(err, st, "JS click dispatch failed");
            goto cleanup;
        }

        /* 2. Native default behaviors if event was not preventDefault()'d */
        if (!prevented) {
            webr_node_slot_t *cur_slot = webr_doc_resolve_id(doc, target_id);
            if (cur_slot && cur_slot->lxb_node && (cur_slot->flags & WEBR_NF_IN_TREE) &&
                cur_slot->lxb_node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
                lxb_dom_node_t    *cur_node = cur_slot->lxb_node;
                lxb_dom_element_t *cur_el   = lxb_dom_interface_element(cur_node);
                lxb_tag_id_t       cur_tag  = lxb_dom_node_tag_id(cur_node);

                if (cur_tag == LXB_TAG_INPUT) {
                    webr_str_view_t it = webr_dom_get_attr(cur_el, "type");
                    if (it.ptr && ascii_ieq(it.ptr, it.len, "checkbox")) {
                        bool next_val = !webr_dom_get_input_checked(cur_slot);
                        st = webr_dom_set_checked(doc, cur_slot, next_val);
                        if (st != WEBR_OK) {
                            webr_err_set(err, st, "failed to toggle checkbox");
                            goto cleanup;
                        }
                        st = webr_js_dispatch_select(jctx, target_id);
                        if (st != WEBR_OK) {
                            webr_err_set(err, st, "JS checkbox input/change dispatch failed");
                            goto cleanup;
                        }
                    } else if (it.ptr && ascii_ieq(it.ptr, it.len, "radio")) {
                        bool was_checked = webr_dom_get_input_checked(cur_slot);
                        uncheck_sibling_radios(doc, cur_el);
                        st = webr_dom_set_checked(doc, cur_slot, true);
                        if (st != WEBR_OK) {
                            webr_err_set(err, st, "failed to select radio");
                            goto cleanup;
                        }
                        if (!was_checked) {
                            st = webr_js_dispatch_select(jctx, target_id);
                            if (st != WEBR_OK) {
                                webr_err_set(err, st, "JS radio input/change dispatch failed");
                                goto cleanup;
                            }
                        }
                    } else if (it.ptr && (ascii_ieq(it.ptr, it.len, "submit") ||
                                          ascii_ieq(it.ptr, it.len, "image"))) {
                        lxb_dom_element_t *form_el = get_form_owner(doc, cur_el);
                        if (form_el) {
                            st = trigger_form_submit_mode_b(doc, jctx, last_snap, saved_url,
                                                            form_el, target_id, out_nav_req,
                                                            &will_navigate, err);
                            if (st != WEBR_OK) {
                                goto cleanup;
                            }
                        }
                    } else if (it.ptr && ascii_ieq(it.ptr, it.len, "reset")) {
                        lxb_dom_element_t *form_el = get_form_owner(doc, cur_el);
                        if (form_el) {
                            st = webr_dom_reset_form(doc, form_el);
                            if (st != WEBR_OK) {
                                webr_err_set(err, st, "failed to reset form");
                                goto cleanup;
                            }
                        }
                    }
                } else if (cur_tag == LXB_TAG_SUMMARY || cur_tag == LXB_TAG_DETAILS) {
                    lxb_dom_node_t *det_node = NULL;
                    if (cur_tag == LXB_TAG_DETAILS) {
                        det_node = cur_node;
                    } else if (cur_node->parent &&
                               cur_node->parent->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                               lxb_dom_node_tag_id(cur_node->parent) == LXB_TAG_DETAILS) {
                        det_node = cur_node->parent;
                    }
                    if (det_node) {
                        lxb_dom_element_t *det_el   = lxb_dom_interface_element(det_node);
                        webr_node_slot_t  *det_slot = webr_doc_slot_for_lxb(doc, det_node);
                        if (det_slot) {
                            if (webr_dom_has_attr(det_el, "open")) {
                                st = webr_dom_remove_attr(doc, det_slot, "open", 4u);
                            } else {
                                st = webr_dom_set_attr(doc, det_slot, "open", 4u, "", 0u);
                            }
                            if (st != WEBR_OK) {
                                webr_err_set(err, st, "failed to toggle details open attribute");
                                goto cleanup;
                            }
                        }
                    }
                } else if (cur_tag == LXB_TAG_BUTTON) {
                    webr_str_view_t bt = webr_dom_get_attr(cur_el, "type");
                    if (bt.ptr && ascii_ieq(bt.ptr, bt.len, "reset")) {
                        lxb_dom_element_t *form_el = get_form_owner(doc, cur_el);
                        if (form_el) {
                            st = webr_dom_reset_form(doc, form_el);
                            if (st != WEBR_OK) {
                                webr_err_set(err, st, "failed to reset form");
                                goto cleanup;
                            }
                        }
                    } else if (!bt.ptr || bt.len == 0 || ascii_ieq(bt.ptr, bt.len, "submit")) {
                        lxb_dom_element_t *form_el = get_form_owner(doc, cur_el);
                        if (form_el) {
                            st = trigger_form_submit_mode_b(doc, jctx, last_snap, saved_url,
                                                            form_el, target_id, out_nav_req,
                                                            &will_navigate, err);
                            if (st != WEBR_OK) {
                                goto cleanup;
                            }
                        }
                    }
                } else {
                    /* Target or ancestor <a href="..."> */
                    lxb_dom_element_t *anchor = NULL;
                    if (cur_tag == LXB_TAG_A && webr_dom_has_attr(cur_el, "href")) {
                        anchor = cur_el;
                    } else {
                        for (lxb_dom_node_t *p = cur_node->parent; p != NULL; p = p->parent) {
                            if (p->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                                lxb_dom_node_tag_id(p) == LXB_TAG_A &&
                                webr_dom_has_attr(lxb_dom_interface_element(p), "href")) {
                                anchor = lxb_dom_interface_element(p);
                                break;
                            }
                        }
                    }

                    if (anchor) {
                        webr_str_view_t href = webr_dom_get_attr(anchor, "href");
                        size_t          hs   = 0;
                        size_t          he   = href.len;
                        while (hs < he && is_ascii_ws((unsigned char)href.ptr[hs])) {
                            hs++;
                        }
                        while (he > hs && is_ascii_ws((unsigned char)href.ptr[he - 1u])) {
                            he--;
                        }
                        if (he > hs) {
                            if (href.ptr[hs] == '#') {
                                char *h = make_hash_only_url(saved_url, href.ptr + hs, he - hs);
                                if (!h) {
                                    webr_err_set(err, WEBR_ERR_OOM, "OOM building hash URL");
                                    st = WEBR_ERR_OOM;
                                    goto cleanup;
                                }
                                free(hash_url);
                                hash_url = h;
                            } else {
                                char *raw_href = heap_strndup(href.ptr + hs, he - hs);
                                if (!raw_href) {
                                    webr_err_set(err, WEBR_ERR_OOM, "OOM copying link href");
                                    st = WEBR_ERR_OOM;
                                    goto cleanup;
                                }
                                webr_parsed_url_t parsed;
                                memset(&parsed, 0, sizeof(parsed));
                                if (webr_url_parse(raw_href, saved_url, &parsed) &&
                                    parsed.href && webr_url_is_allowed_scheme(parsed.scheme)) {
                                    if (is_same_doc_hash_url(saved_url, parsed.href)) {
                                        char *h = heap_strdup(parsed.href);
                                        if (!h) {
                                            webr_url_free(&parsed);
                                            free(raw_href);
                                            webr_err_set(err, WEBR_ERR_OOM, "OOM copying hash URL");
                                            st = WEBR_ERR_OOM;
                                            goto cleanup;
                                        }
                                        free(hash_url);
                                        hash_url = h;
                                    } else {
                                        will_navigate = true;
                                        if (out_nav_req) {
                                            webr_action_nav_req_free(out_nav_req);
                                            out_nav_req->should_navigate = true;
                                            out_nav_req->method          = heap_strdup("GET");
                                            out_nav_req->url             = heap_strdup(parsed.href);
                                            if (!out_nav_req->method || !out_nav_req->url) {
                                                webr_action_nav_req_free(out_nav_req);
                                                webr_url_free(&parsed);
                                                free(raw_href);
                                                webr_err_set(err, WEBR_ERR_OOM,
                                                             "OOM building link nav_req");
                                                st = WEBR_ERR_OOM;
                                                goto cleanup;
                                            }
                                        }
                                    }
                                }
                                webr_url_free(&parsed);
                                free(raw_href);
                            }
                        }
                    }
                }
            }
        }
    } else {
        webr_err_setf(err, WEBR_ERR_INVALID_ARG, "unsupported Mode B action op '%s'", op_str);
        st = WEBR_ERR_INVALID_ARG;
        goto cleanup;
    }

    /* 3. Consume any JS-initiated navigation intent (location.href / assign / form.submit) */
    st = consume_js_nav_intent(jctx, saved_url, out_nav_req, &will_navigate, &hash_url, err);
    if (st != WEBR_OK) {
        goto cleanup;
    }

    /* 4. Action Settlement (microtasks + in-flight fetches + quiet DOM window) */
    if (!will_navigate) {
        webr_status_t settle_st = webr_js_settle(jctx, settle_quiet_ms, timeout_ms);
        if (settle_st != WEBR_OK && settle_st != WEBR_ERR_TIMEOUT) {
            webr_err_set(err, settle_st, "JS action settlement failed");
            st = settle_st;
            goto cleanup;
        }
        /* Re-check nav intent in case a Promise / timer callback navigated during settle */
        st = consume_js_nav_intent(jctx, saved_url, out_nav_req, &will_navigate, &hash_url, err);
        if (st != WEBR_OK) {
            goto cleanup;
        }
    }

    /* 5. Emit Mode B summary JSON */
    {
        const char *final_url = saved_url;
        if (will_navigate && out_nav_req && out_nav_req->url) {
            final_url = out_nav_req->url;
        } else if (hash_url) {
            final_url = hash_url;
        } else if (doc->base_url && doc->base_url[0] != '\0' &&
                   (!orig_base_url || strcmp(doc->base_url, orig_base_url) != 0)) {
            final_url = doc->base_url;
        }

        st = write_mode_b_summary(op_str, node_ref, will_navigate, doc->dom_epoch,
                                  final_url, out_summary_json);
        if (st != WEBR_OK) {
            webr_err_set(err, st, "failed to serialize Mode B action summary JSON");
        }
    }

cleanup:
    yyjson_doc_free(jdoc);
    free(hash_url);
    free(orig_base_url);
    free(saved_url);
    return st;
}
