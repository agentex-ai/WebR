#include "action/webr_action.h"
#include "net/webr_net.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yyjson.h>

/* ==========================================================================
 * WebR Mode A Semantic Action Executor (RFC-0003 §4.2)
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

void webr_action_nav_req_free(webr_action_nav_req_t *req) {
    if (!req) {
        return;
    }
    free(req->method);
    free(req->url);
    free(req->content_type);
    free(req->body);
    memset(req, 0, sizeof(*req));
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
        if (it.ptr && ascii_ieq(it.ptr, it.len, "hidden")) {
            return false;
        }
        return true;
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

    /* First descendant labelable control */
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
        return true; /* default <input> is type="text" */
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
    if (og && webr_dom_is_disabled(og)) {
        return true;
    }
    return false;
}

/* ==========================================================================
 * 2. WHATWG Form Serialization (GET / urlencoded / multipart / text/plain)
 * ========================================================================== */

typedef struct form_kv {
    char  *name;
    size_t name_len;
    char  *value;
    size_t value_len;
} form_kv_t;

typedef struct form_entry_list {
    form_kv_t *items;
    size_t     count;
    size_t     cap;
} form_entry_list_t;

static void form_entries_free(form_entry_list_t *list) {
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].name);
        free(list->items[i].value);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap   = 0;
}

static bool form_entries_push(form_entry_list_t *list,
                              const char *name, size_t name_len,
                              const char *val, size_t val_len) {
    if (list->count == list->cap) {
        size_t     new_cap = (list->cap == 0) ? 16u : (list->cap * 2u);
        form_kv_t *next    = (form_kv_t *)realloc(list->items, new_cap * sizeof(form_kv_t));
        if (!next) {
            return false;
        }
        list->items = next;
        list->cap   = new_cap;
    }
    char *ncopy = heap_strndup(name ? name : "", name_len);
    char *vcopy = heap_strndup(val ? val : "", val_len);
    if (!ncopy || !vcopy) {
        free(ncopy);
        free(vcopy);
        return false;
    }
    list->items[list->count].name      = ncopy;
    list->items[list->count].name_len  = name_len;
    list->items[list->count].value     = vcopy;
    list->items[list->count].value_len = val_len;
    list->count++;
    return true;
}

static bool append_urlencoded_bytes(webr_sbuf_t *sb, const char *s, size_t len) {
    static const char k_hex[] = "0123456789ABCDEF";
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == ' ') {
            if (!webr_sbuf_append_char(sb, '+')) {
                return false;
            }
        } else if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                   (c >= '0' && c <= '9') || c == '*' || c == '-' ||
                   c == '.' || c == '_') {
            if (!webr_sbuf_append_char(sb, (char)c)) {
                return false;
            }
        } else {
            char enc[3];
            enc[0] = '%';
            enc[1] = k_hex[c >> 4];
            enc[2] = k_hex[c & 0x0Fu];
            if (!webr_sbuf_append(sb, enc, 3u)) {
                return false;
            }
        }
    }
    return true;
}

static bool serialize_entries_urlencoded(const form_entry_list_t *list, webr_sbuf_t *out) {
    for (size_t i = 0; i < list->count; i++) {
        if (i > 0 && !webr_sbuf_append_char(out, '&')) {
            return false;
        }
        if (!append_urlencoded_bytes(out, list->items[i].name, list->items[i].name_len) ||
            !webr_sbuf_append_char(out, '=') ||
            !append_urlencoded_bytes(out, list->items[i].value, list->items[i].value_len)) {
            return false;
        }
    }
    return true;
}

static bool boundary_appears_in_entries(const form_entry_list_t *list, const char *boundary) {
    size_t blen = strlen(boundary);
    for (size_t i = 0; i < list->count; i++) {
        if (list->items[i].name_len >= blen &&
            strstr(list->items[i].name, boundary) != NULL) {
            return true;
        }
        if (list->items[i].value_len >= blen &&
            strstr(list->items[i].value, boundary) != NULL) {
            return true;
        }
    }
    return false;
}

static bool append_multipart_name_escaped(webr_sbuf_t *sb, const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"') {
            if (!webr_sbuf_append_str(sb, "%22")) {
                return false;
            }
        } else if (c == '\r') {
            if (!webr_sbuf_append_str(sb, "%0D")) {
                return false;
            }
        } else if (c == '\n') {
            if (!webr_sbuf_append_str(sb, "%0A")) {
                return false;
            }
        } else {
            if (!webr_sbuf_append_char(sb, (char)c)) {
                return false;
            }
        }
    }
    return true;
}

static webr_status_t serialize_form_submission(webr_document_t *doc, const char *page_url,
                                               lxb_dom_element_t *form_el,
                                               lxb_dom_element_t *submitter,
                                               webr_action_nav_req_t *out_nav_req,
                                               webr_err_state_t *err) {
    if (!doc || !doc->lxb_doc || !form_el) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "invalid form submission target");
        return WEBR_ERR_INVALID_ARG;
    }

    const char *base_url = (page_url && page_url[0] != '\0')
                               ? page_url
                               : ((doc->base_url && doc->base_url[0] != '\0') ? doc->base_url : NULL);

    /* Effective action / method / enctype (honoring submitter form* overrides) */
    webr_str_view_t action_v  = webr_dom_get_attr(form_el, "action");
    webr_str_view_t method_v  = webr_dom_get_attr(form_el, "method");
    webr_str_view_t enctype_v = webr_dom_get_attr(form_el, "enctype");

    if (submitter) {
        webr_str_view_t fa = webr_dom_get_attr(submitter, "formaction");
        if (fa.ptr && fa.len > 0) {
            action_v = fa;
        }
        webr_str_view_t fm = webr_dom_get_attr(submitter, "formmethod");
        if (fm.ptr && fm.len > 0) {
            method_v = fm;
        }
        webr_str_view_t fe = webr_dom_get_attr(submitter, "formenctype");
        if (fe.ptr && fe.len > 0) {
            enctype_v = fe;
        }
    }

    bool is_post = (method_v.ptr && ascii_ieq(method_v.ptr, method_v.len, "post"));
    bool is_multipart = (enctype_v.ptr &&
                         ascii_ieq(enctype_v.ptr, enctype_v.len, "multipart/form-data"));
    bool is_text_plain = (enctype_v.ptr &&
                          ascii_ieq(enctype_v.ptr, enctype_v.len, "text/plain"));

    /* Resolve action URL */
    char *raw_action = NULL;
    if (action_v.ptr && action_v.len > 0) {
        size_t s = 0;
        size_t e = action_v.len;
        while (s < e && is_ascii_ws((unsigned char)action_v.ptr[s])) {
            s++;
        }
        while (e > s && is_ascii_ws((unsigned char)action_v.ptr[e - 1u])) {
            e--;
        }
        raw_action = heap_strndup(action_v.ptr + s, e - s);
    } else if (base_url) {
        raw_action = heap_strdup(base_url);
    } else {
        raw_action = heap_strdup("");
    }
    if (!raw_action) {
        webr_err_set(err, WEBR_ERR_OOM, "OOM resolving form action URL");
        return WEBR_ERR_OOM;
    }

    webr_parsed_url_t parsed_action;
    memset(&parsed_action, 0, sizeof(parsed_action));
    bool url_ok = webr_url_parse(raw_action, base_url, &parsed_action);
    free(raw_action);
    if (!url_ok || !parsed_action.href || !webr_url_is_allowed_scheme(parsed_action.scheme)) {
        webr_url_free(&parsed_action);
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "form action URL is invalid or uses a disallowed scheme");
        return WEBR_ERR_INVALID_ARG;
    }

    /* Collect all successful form controls in tree order */
    form_entry_list_t entries;
    memset(&entries, 0, sizeof(entries));

    webr_sbuf_t opt_txt;
    webr_sbuf_init(&opt_txt, NULL);

    lxb_dom_node_t *cur = lxb_dom_interface_node(doc->lxb_doc);
    bool            oom = false;

    while (cur && !oom) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_tag_id_t tag = lxb_dom_node_tag_id(cur);
            if (tag == LXB_TAG_TEMPLATE || tag == LXB_TAG_DATALIST) {
                while (cur && !cur->next) {
                    cur = cur->parent;
                }
                if (cur) {
                    cur = cur->next;
                }
                continue;
            }

            if (tag == LXB_TAG_INPUT || tag == LXB_TAG_SELECT ||
                tag == LXB_TAG_TEXTAREA || tag == LXB_TAG_BUTTON) {
                lxb_dom_element_t *ctl = lxb_dom_interface_element(cur);
                if (get_form_owner(doc, ctl) == form_el && !webr_dom_is_disabled(ctl)) {
                    webr_str_view_t cname = webr_dom_get_attr(ctl, "name");
                    if (cname.ptr && cname.len > 0) {
                        webr_node_slot_t *cslot = webr_doc_slot_for_lxb(doc, cur);

                        if (tag == LXB_TAG_BUTTON) {
                            if (ctl == submitter) {
                                webr_str_view_t bv = webr_dom_get_attr(ctl, "value");
                                if (!form_entries_push(&entries, cname.ptr, cname.len,
                                                       bv.ptr ? bv.ptr : "", bv.len)) {
                                    oom = true;
                                }
                            }
                        } else if (tag == LXB_TAG_INPUT) {
                            webr_str_view_t it = webr_dom_get_attr(ctl, "type");
                            if (it.ptr && (ascii_ieq(it.ptr, it.len, "submit") ||
                                           ascii_ieq(it.ptr, it.len, "button") ||
                                           ascii_ieq(it.ptr, it.len, "reset") ||
                                           ascii_ieq(it.ptr, it.len, "image"))) {
                                if (ctl == submitter) {
                                    webr_str_view_t sv = webr_dom_get_attr(ctl, "value");
                                    if (!form_entries_push(&entries, cname.ptr, cname.len,
                                                           sv.ptr ? sv.ptr : "", sv.len)) {
                                        oom = true;
                                    }
                                }
                            } else if (it.ptr && (ascii_ieq(it.ptr, it.len, "checkbox") ||
                                                  ascii_ieq(it.ptr, it.len, "radio"))) {
                                bool checked = cslot ? webr_dom_get_input_checked(cslot)
                                                     : webr_dom_has_attr(ctl, "checked");
                                if (checked) {
                                    webr_str_view_t cv = webr_dom_get_attr(ctl, "value");
                                    if (cv.ptr && cv.len > 0) {
                                        if (!form_entries_push(&entries, cname.ptr, cname.len,
                                                               cv.ptr, cv.len)) {
                                            oom = true;
                                        }
                                    } else {
                                        if (!form_entries_push(&entries, cname.ptr, cname.len,
                                                               "on", 2u)) {
                                            oom = true;
                                        }
                                    }
                                }
                            } else if (it.ptr && ascii_ieq(it.ptr, it.len, "file")) {
                                /* Mode A does not attach local files */
                            } else {
                                /* Includes text, password, hidden (_csrf), email, number, etc. */
                                webr_str_view_t iv = cslot ? webr_dom_get_input_value(doc, cslot)
                                                           : webr_dom_get_attr(ctl, "value");
                                if (!form_entries_push(&entries, cname.ptr, cname.len,
                                                       iv.ptr ? iv.ptr : "", iv.len)) {
                                    oom = true;
                                }
                            }
                        } else if (tag == LXB_TAG_TEXTAREA) {
                            webr_str_view_t tv = cslot ? webr_dom_get_input_value(doc, cslot)
                                                       : (webr_str_view_t){ NULL, 0 };
                            if (!form_entries_push(&entries, cname.ptr, cname.len,
                                                   tv.ptr ? tv.ptr : "", tv.len)) {
                                oom = true;
                            }
                        } else if (tag == LXB_TAG_SELECT) {
                            bool            is_mult    = webr_dom_has_attr(ctl, "multiple");
                            bool            any_sel    = false;
                            lxb_dom_node_t *first_opt  = NULL;
                            lxb_dom_node_t *opt        = cur->first_child;

                            while (opt && opt != cur && !oom) {
                                if (opt->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                                    lxb_dom_node_tag_id(opt) == LXB_TAG_OPTION) {
                                    lxb_dom_element_t *oel = lxb_dom_interface_element(opt);
                                    if (!option_is_disabled(oel)) {
                                        if (!first_opt) {
                                            first_opt = opt;
                                        }
                                        webr_node_slot_t *oslot = webr_doc_slot_for_lxb(doc, opt);
                                        bool              is_s  = oslot
                                                                      ? webr_dom_get_option_selected(oslot)
                                                                      : webr_dom_has_attr(oel, "selected");
                                        if (is_s) {
                                            any_sel = true;
                                            if (webr_dom_has_attr(oel, "value")) {
                                                webr_str_view_t ov = webr_dom_get_attr(oel, "value");
                                                if (!form_entries_push(&entries, cname.ptr, cname.len,
                                                                       ov.ptr ? ov.ptr : "", ov.len)) {
                                                    oom = true;
                                                }
                                            } else {
                                                (void)get_option_normalized_text(opt, &opt_txt);
                                                if (!form_entries_push(&entries, cname.ptr, cname.len,
                                                                       opt_txt.data ? opt_txt.data : "",
                                                                       opt_txt.len)) {
                                                    oom = true;
                                                }
                                            }
                                            if (!is_mult) {
                                                break;
                                            }
                                        }
                                    }
                                }
                                if (opt->first_child) {
                                    opt = opt->first_child;
                                } else {
                                    while (opt != cur && !opt->next) {
                                        opt = opt->parent;
                                    }
                                    if (opt != cur) {
                                        opt = opt->next;
                                    }
                                }
                            }

                            /* Single-select fallback: first enabled option if none explicitly selected */
                            if (!oom && !is_mult && !any_sel && first_opt) {
                                lxb_dom_element_t *fel = lxb_dom_interface_element(first_opt);
                                if (webr_dom_has_attr(fel, "value")) {
                                    webr_str_view_t ov = webr_dom_get_attr(fel, "value");
                                    if (!form_entries_push(&entries, cname.ptr, cname.len,
                                                           ov.ptr ? ov.ptr : "", ov.len)) {
                                        oom = true;
                                    }
                                } else {
                                    (void)get_option_normalized_text(first_opt, &opt_txt);
                                    if (!form_entries_push(&entries, cname.ptr, cname.len,
                                                           opt_txt.data ? opt_txt.data : "",
                                                           opt_txt.len)) {
                                        oom = true;
                                    }
                                }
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

    webr_sbuf_free(&opt_txt);

    if (oom) {
        form_entries_free(&entries);
        webr_url_free(&parsed_action);
        webr_err_set(err, WEBR_ERR_OOM, "OOM collecting form fields");
        return WEBR_ERR_OOM;
    }

    if (!out_nav_req) {
        form_entries_free(&entries);
        webr_url_free(&parsed_action);
        return WEBR_OK;
    }

    webr_action_nav_req_free(out_nav_req);

    if (!is_post) {
        /* GET: replace query component of action URL with serialized pairs */
        webr_sbuf_t qsb;
        webr_sbuf_t urlsb;
        webr_sbuf_init(&qsb, NULL);
        webr_sbuf_init(&urlsb, NULL);

        bool ok = serialize_entries_urlencoded(&entries, &qsb);
        if (ok) {
            /* Strip existing ?query and #fragment from parsed_action.href */
            const char *base_href = parsed_action.href;
            size_t      base_len  = strlen(base_href);
            for (size_t i = 0; i < base_len; i++) {
                if (base_href[i] == '?' || base_href[i] == '#') {
                    base_len = i;
                    break;
                }
            }
            ok = webr_sbuf_append(&urlsb, base_href, base_len);
            if (ok && qsb.len > 0) {
                ok = webr_sbuf_append_char(&urlsb, '?') &&
                     webr_sbuf_append(&urlsb, qsb.data, qsb.len);
            }
        }

        webr_sbuf_free(&qsb);
        form_entries_free(&entries);
        webr_url_free(&parsed_action);

        if (!ok) {
            webr_sbuf_free(&urlsb);
            webr_err_set(err, WEBR_ERR_OOM, "OOM building GET form submission URL");
            return WEBR_ERR_OOM;
        }

        webr_buf_t detached = { NULL, 0 };
        if (!webr_sbuf_detach(&urlsb, &detached)) {
            webr_sbuf_free(&urlsb);
            webr_err_set(err, WEBR_ERR_OOM, "OOM detaching GET URL");
            return WEBR_ERR_OOM;
        }
        out_nav_req->should_navigate = true;
        out_nav_req->method          = heap_strdup("GET");
        out_nav_req->url             = detached.data;
        if (!out_nav_req->method) {
            webr_action_nav_req_free(out_nav_req);
            webr_err_set(err, WEBR_ERR_OOM, "OOM allocating method");
            return WEBR_ERR_OOM;
        }
        return WEBR_OK;
    }

    /* POST submission */
    webr_sbuf_t body_sb;
    webr_sbuf_init(&body_sb, NULL);
    char *ct_str = NULL;
    bool  ok     = false;

    if (is_multipart) {
        char     boundary[64];
        uint32_t salt = 0;
        do {
            if (salt == 0) {
                (void)snprintf(boundary, sizeof(boundary), "----WebRFormBoundary7MA4YWxkTrZu0gW");
            } else {
                (void)snprintf(boundary, sizeof(boundary), "----WebRFormBoundary7MA4YWxk_%u", salt);
            }
            salt++;
        } while (boundary_appears_in_entries(&entries, boundary) && salt < 1000u);

        ok = true;
        for (size_t i = 0; i < entries.count && ok; i++) {
            ok = webr_sbuf_append_str(&body_sb, "--") &&
                 webr_sbuf_append_str(&body_sb, boundary) &&
                 webr_sbuf_append_str(&body_sb, "\r\nContent-Disposition: form-data; name=\"") &&
                 append_multipart_name_escaped(&body_sb, entries.items[i].name, entries.items[i].name_len) &&
                 webr_sbuf_append_str(&body_sb, "\"\r\n\r\n") &&
                 webr_sbuf_append(&body_sb, entries.items[i].value, entries.items[i].value_len) &&
                 webr_sbuf_append_str(&body_sb, "\r\n");
        }
        if (ok) {
            ok = webr_sbuf_append_str(&body_sb, "--") &&
                 webr_sbuf_append_str(&body_sb, boundary) &&
                 webr_sbuf_append_str(&body_sb, "--\r\n");
        }

        webr_sbuf_t ct_sb;
        webr_sbuf_init(&ct_sb, NULL);
        if (ok && webr_sbuf_appendf(&ct_sb, "multipart/form-data; boundary=%s", boundary)) {
            webr_buf_t ct_buf = { NULL, 0 };
            if (webr_sbuf_detach(&ct_sb, &ct_buf)) {
                ct_str = ct_buf.data;
            } else {
                ok = false;
            }
        } else {
            ok = false;
        }
        webr_sbuf_free(&ct_sb);
    } else if (is_text_plain) {
        ok = true;
        for (size_t i = 0; i < entries.count && ok; i++) {
            ok = webr_sbuf_append(&body_sb, entries.items[i].name, entries.items[i].name_len) &&
                 webr_sbuf_append_char(&body_sb, '=') &&
                 webr_sbuf_append(&body_sb, entries.items[i].value, entries.items[i].value_len) &&
                 webr_sbuf_append_str(&body_sb, "\r\n");
        }
        ct_str = heap_strdup("text/plain");
        if (!ct_str) {
            ok = false;
        }
    } else {
        ok     = serialize_entries_urlencoded(&entries, &body_sb);
        ct_str = heap_strdup("application/x-www-form-urlencoded");
        if (!ct_str) {
            ok = false;
        }
    }

    form_entries_free(&entries);

    if (!ok) {
        free(ct_str);
        webr_sbuf_free(&body_sb);
        webr_url_free(&parsed_action);
        webr_err_set(err, WEBR_ERR_OOM, "OOM building POST form body");
        return WEBR_ERR_OOM;
    }

    webr_buf_t body_buf = { NULL, 0 };
    if (!webr_sbuf_detach(&body_sb, &body_buf)) {
        free(ct_str);
        webr_sbuf_free(&body_sb);
        webr_url_free(&parsed_action);
        webr_err_set(err, WEBR_ERR_OOM, "OOM detaching POST body");
        return WEBR_ERR_OOM;
    }

    out_nav_req->should_navigate = true;
    out_nav_req->method          = heap_strdup("POST");
    out_nav_req->url             = heap_strdup(parsed_action.href);
    out_nav_req->content_type    = ct_str;
    out_nav_req->body            = body_buf.data;
    out_nav_req->body_len        = body_buf.len;

    webr_url_free(&parsed_action);

    if (!out_nav_req->method || !out_nav_req->url) {
        webr_action_nav_req_free(out_nav_req);
        webr_err_set(err, WEBR_ERR_OOM, "OOM finalizing POST nav_req");
        return WEBR_ERR_OOM;
    }

    return WEBR_OK;
}

/* ==========================================================================
 * 3. Action JSON Parsing & Mode A Execution
 * ========================================================================== */

static bool parse_locator_from_json(yyjson_val *loc_obj, webr_locator_t *out_loc,
                                    webr_err_state_t *err) {
    memset(out_loc, 0, sizeof(*out_loc));
    out_loc->nth = -1;

    if (!loc_obj || !yyjson_is_obj(loc_obj)) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "action locator must be a JSON object");
        return false;
    }

    /* Optional within_ref */
    yyjson_val *within_v = yyjson_obj_get(loc_obj, "within_ref");
    if (within_v && yyjson_is_str(within_v)) {
        uint32_t wid = 0;
        if (!webr_parse_ref_str(yyjson_get_str(within_v), &wid)) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "invalid within_ref format");
            return false;
        }
        out_loc->within_ref = wid;
    }

    /* 1. ref locator */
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

    /* 2. CSS selector locator */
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

    /* 3. Semantic locator (role / name / exact / nth) */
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

static webr_status_t write_action_summary(const char *op_str, uint32_t ref_id,
                                          bool navigated, uint64_t dom_epoch,
                                          webr_buf_t *out_summary_json) {
    if (!out_summary_json) {
        return WEBR_OK;
    }
    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!jdoc) {
        return WEBR_ERR_OOM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(jdoc);
    yyjson_mut_doc_set_root(jdoc, root);

    yyjson_mut_obj_add_bool(jdoc, root, "ok", true);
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

static webr_status_t execute_select_op(webr_document_t *doc, lxb_dom_element_t *sel_el,
                                       yyjson_val *root_obj, webr_err_state_t *err) {
    const char *req_vals[64];
    size_t      req_lens[64];
    size_t      req_count = 0;

    yyjson_val *vals_v = yyjson_obj_get(root_obj, "values");
    yyjson_val *val_v  = yyjson_obj_get(root_obj, "value");

    if (vals_v && yyjson_is_arr(vals_v)) {
        size_t         idx = 0;
        size_t         max = 0;
        yyjson_val    *item = NULL;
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

    /* Collect all <option> descendants */
    lxb_dom_node_t  *root_n   = lxb_dom_interface_node(sel_el);
    lxb_dom_node_t **opts     = NULL;
    size_t           opt_cnt  = 0;
    size_t           opt_cap  = 0;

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

webr_status_t webr_action_execute_mode_a(webr_document_t *doc, const webr_snapshot_t *last_snap,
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

    if (!doc || !action_json || action_len == 0) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "invalid arguments to webr_action_execute_mode_a");
        return WEBR_ERR_INVALID_ARG;
    }

    yyjson_doc *jdoc = yyjson_read(action_json, action_len, 0);
    if (!jdoc) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "failed to parse action JSON");
        return WEBR_ERR_INVALID_ARG;
    }

    yyjson_val *root = yyjson_doc_get_root(jdoc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(jdoc);
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "action payload must be a JSON object");
        return WEBR_ERR_INVALID_ARG;
    }

    yyjson_val *op_v = yyjson_obj_get(root, "op");
    if (!op_v || !yyjson_is_str(op_v)) {
        yyjson_doc_free(jdoc);
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "action JSON missing string field 'op'");
        return WEBR_ERR_INVALID_ARG;
    }
    const char *op_str = yyjson_get_str(op_v);

    /* Parse locator object (or top-level shorthand: ref / selector / role+name) */
    yyjson_val    *loc_obj = yyjson_obj_get(root, "locator");
    webr_locator_t loc;
    if (!parse_locator_from_json(loc_obj ? loc_obj : root, &loc, err)) {
        yyjson_doc_free(jdoc);
        return WEBR_ERR_INVALID_ARG;
    }

    webr_node_id_t target_id = WEBR_NODE_ID_NULL;
    webr_status_t  st        = webr_locator_resolve(doc, last_snap, &loc, &target_id, err);
    if (st != WEBR_OK) {
        yyjson_doc_free(jdoc);
        return st;
    }

    st = webr_action_check_actionable(doc, target_id, err);
    if (st != WEBR_OK) {
        yyjson_doc_free(jdoc);
        return st;
    }

    webr_node_slot_t *slot = webr_doc_resolve_id(doc, target_id);
    if (!slot || !slot->lxb_node) {
        yyjson_doc_free(jdoc);
        webr_err_set(err, WEBR_ERR_STALE_NODE, "target node became stale");
        return WEBR_ERR_STALE_NODE;
    }

    /* If a text node was targeted, promote to its parent element */
    lxb_dom_node_t *node = slot->lxb_node;
    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT && node->parent &&
        node->parent->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        node      = node->parent;
        slot      = webr_doc_slot_for_lxb(doc, node);
        target_id = webr_doc_id_for_lxb(doc, node);
        if (!slot) {
            yyjson_doc_free(jdoc);
            webr_err_set(err, WEBR_ERR_STALE_NODE, "parent element slot missing");
            return WEBR_ERR_STALE_NODE;
        }
    }

    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT) {
        yyjson_doc_free(jdoc);
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "action target is not an element");
        return WEBR_ERR_INVALID_ARG;
    }

    lxb_dom_element_t *el       = lxb_dom_interface_element(node);
    lxb_tag_id_t       tag      = lxb_dom_node_tag_id(node);
    uint32_t           node_ref = (loc.kind == WEBR_LOC_REF)
                                      ? loc.ref_id
                                      : lookup_snap_ref_for_id(last_snap, target_id);
    bool               navigated = false;

    /* ----------------------------------------------------------------------
     * Dispatch Mode A Operations
     * ---------------------------------------------------------------------- */
    if (strcmp(op_str, "focus") == 0) {
        if (doc->active_node_id != target_id) {
            doc->active_node_id = target_id;
            doc->dom_epoch++;
        }
    } else if (strcmp(op_str, "fill") == 0) {
        yyjson_val *val_v = yyjson_obj_get(root, "value");
        if (!val_v || !yyjson_is_str(val_v)) {
            yyjson_doc_free(jdoc);
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "fill action requires string field 'value'");
            return WEBR_ERR_INVALID_ARG;
        }
        const char *fval = yyjson_get_str(val_v);
        size_t      flen = yyjson_get_len(val_v);

        if (webr_dom_has_attr(el, "readonly")) {
            yyjson_doc_free(jdoc);
            webr_err_set(err, WEBR_ERR_DISABLED, "cannot fill readonly input element");
            return WEBR_ERR_DISABLED;
        }

        if (tag == LXB_TAG_INPUT) {
            webr_str_view_t it = webr_dom_get_attr(el, "type");
            if (!is_input_fillable_type(it)) {
                yyjson_doc_free(jdoc);
                webr_err_set(err, WEBR_ERR_INVALID_ARG, "input type does not support fill");
                return WEBR_ERR_INVALID_ARG;
            }
            st = webr_dom_set_dirty_value(doc, slot, fval, flen);
        } else if (tag == LXB_TAG_TEXTAREA) {
            st = webr_dom_set_dirty_value(doc, slot, fval, flen);
        } else if (is_contenteditable_el(el)) {
            st = webr_dom_set_text(doc, slot, fval, flen);
        } else {
            yyjson_doc_free(jdoc);
            webr_err_set(err, WEBR_ERR_INVALID_ARG,
                         "fill target must be <input>, <textarea>, or contenteditable");
            return WEBR_ERR_INVALID_ARG;
        }

        if (st != WEBR_OK) {
            yyjson_doc_free(jdoc);
            webr_err_set(err, st, "failed to update dirty value");
            return st;
        }
        doc->active_node_id = target_id;
    } else if (strcmp(op_str, "check") == 0 || strcmp(op_str, "uncheck") == 0) {
        bool want_check = (strcmp(op_str, "check") == 0);

        /* Forward <label> to its associated checkbox/radio */
        if (tag == LXB_TAG_LABEL) {
            lxb_dom_element_t *fwd = resolve_label_target(doc, el);
            if (fwd) {
                webr_node_id_t fwd_id = webr_doc_id_for_lxb(doc, lxb_dom_interface_node(fwd));
                st = webr_action_check_actionable(doc, fwd_id, err);
                if (st != WEBR_OK) {
                    yyjson_doc_free(jdoc);
                    return st;
                }
                el        = fwd;
                node      = lxb_dom_interface_node(el);
                tag       = lxb_dom_node_tag_id(node);
                slot      = webr_doc_resolve_id(doc, fwd_id);
                target_id = fwd_id;
            }
        }

        if (tag != LXB_TAG_INPUT) {
            yyjson_doc_free(jdoc);
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "check/uncheck target must be checkbox or radio");
            return WEBR_ERR_INVALID_ARG;
        }
        webr_str_view_t it       = webr_dom_get_attr(el, "type");
        bool            is_check = it.ptr && ascii_ieq(it.ptr, it.len, "checkbox");
        bool            is_radio = it.ptr && ascii_ieq(it.ptr, it.len, "radio");
        if (!is_check && !is_radio) {
            yyjson_doc_free(jdoc);
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "check/uncheck target must be checkbox or radio");
            return WEBR_ERR_INVALID_ARG;
        }
        if (is_radio && !want_check) {
            yyjson_doc_free(jdoc);
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "radio buttons cannot be unchecked directly");
            return WEBR_ERR_INVALID_ARG;
        }

        if (is_radio) {
            uncheck_sibling_radios(doc, el);
        }
        st = webr_dom_set_checked(doc, slot, want_check);
        if (st != WEBR_OK) {
            yyjson_doc_free(jdoc);
            webr_err_set(err, st, "failed to set checked state");
            return st;
        }
        doc->active_node_id = target_id;
    } else if (strcmp(op_str, "select") == 0) {
        lxb_dom_element_t *sel_el = el;
        if (tag == LXB_TAG_OPTION) {
            sel_el = nearest_ancestor_tag(node, LXB_TAG_SELECT);
        }
        if (!sel_el || lxb_dom_node_tag_id(lxb_dom_interface_node(sel_el)) != LXB_TAG_SELECT) {
            yyjson_doc_free(jdoc);
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "select target must be a <select> element");
            return WEBR_ERR_INVALID_ARG;
        }
        st = execute_select_op(doc, sel_el, root, err);
        if (st != WEBR_OK) {
            yyjson_doc_free(jdoc);
            return st;
        }
        doc->active_node_id = webr_doc_id_for_lxb(doc, lxb_dom_interface_node(sel_el));
    } else if (strcmp(op_str, "submit") == 0) {
        lxb_dom_element_t *form_el   = NULL;
        lxb_dom_element_t *submitter = NULL;
        if (tag == LXB_TAG_FORM) {
            form_el = el;
        } else {
            form_el = get_form_owner(doc, el);
            if (tag == LXB_TAG_BUTTON) {
                webr_str_view_t bt = webr_dom_get_attr(el, "type");
                if (!bt.ptr || bt.len == 0 || ascii_ieq(bt.ptr, bt.len, "submit")) {
                    submitter = el;
                }
            } else if (tag == LXB_TAG_INPUT) {
                webr_str_view_t it = webr_dom_get_attr(el, "type");
                if (it.ptr && (ascii_ieq(it.ptr, it.len, "submit") ||
                               ascii_ieq(it.ptr, it.len, "image"))) {
                    submitter = el;
                }
            }
        }
        if (!form_el) {
            yyjson_doc_free(jdoc);
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "submit target is not associated with a <form>");
            return WEBR_ERR_INVALID_ARG;
        }
        st = serialize_form_submission(doc, page_url, form_el, submitter, out_nav_req, err);
        if (st != WEBR_OK) {
            yyjson_doc_free(jdoc);
            return st;
        }
        navigated = (out_nav_req && out_nav_req->should_navigate);
    } else if (strcmp(op_str, "click") == 0) {
        /* 1. <label> forwarding to associated form control */
        if (tag == LXB_TAG_LABEL) {
            lxb_dom_element_t *fwd = resolve_label_target(doc, el);
            if (fwd && fwd != el) {
                webr_node_id_t fwd_id = webr_doc_id_for_lxb(doc, lxb_dom_interface_node(fwd));
                st = webr_action_check_actionable(doc, fwd_id, err);
                if (st != WEBR_OK) {
                    yyjson_doc_free(jdoc);
                    return st;
                }
                el        = fwd;
                node      = lxb_dom_interface_node(el);
                tag       = lxb_dom_node_tag_id(node);
                slot      = webr_doc_resolve_id(doc, fwd_id);
                target_id = fwd_id;
            }
        }

        doc->active_node_id = target_id;

        /* 2. Checkbox / radio toggle */
        if (tag == LXB_TAG_INPUT) {
            webr_str_view_t it = webr_dom_get_attr(el, "type");
            if (it.ptr && ascii_ieq(it.ptr, it.len, "checkbox")) {
                bool next_val = !webr_dom_get_input_checked(slot);
                st = webr_dom_set_checked(doc, slot, next_val);
                if (st != WEBR_OK) {
                    yyjson_doc_free(jdoc);
                    webr_err_set(err, st, "failed to toggle checkbox");
                    return st;
                }
            } else if (it.ptr && ascii_ieq(it.ptr, it.len, "radio")) {
                uncheck_sibling_radios(doc, el);
                st = webr_dom_set_checked(doc, slot, true);
                if (st != WEBR_OK) {
                    yyjson_doc_free(jdoc);
                    webr_err_set(err, st, "failed to select radio");
                    return st;
                }
            } else if (it.ptr && (ascii_ieq(it.ptr, it.len, "submit") ||
                                  ascii_ieq(it.ptr, it.len, "image"))) {
                lxb_dom_element_t *form_el = get_form_owner(doc, el);
                if (form_el) {
                    st = serialize_form_submission(doc, page_url, form_el, el, out_nav_req, err);
                    if (st != WEBR_OK) {
                        yyjson_doc_free(jdoc);
                        return st;
                    }
                    navigated = (out_nav_req && out_nav_req->should_navigate);
                }
            } else if (it.ptr && ascii_ieq(it.ptr, it.len, "reset")) {
                lxb_dom_element_t *form_el = get_form_owner(doc, el);
                if (form_el) {
                    st = webr_dom_reset_form(doc, form_el);
                    if (st != WEBR_OK) {
                        yyjson_doc_free(jdoc);
                        webr_err_set(err, st, "failed to reset form");
                        return st;
                    }
                }
            }
        } else if (tag == LXB_TAG_SUMMARY) {
            /* Toggle parent <details open> */
            if (node->parent && node->parent->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                lxb_dom_node_tag_id(node->parent) == LXB_TAG_DETAILS) {
                lxb_dom_element_t *det_el   = lxb_dom_interface_element(node->parent);
                webr_node_slot_t  *det_slot = webr_doc_slot_for_lxb(doc, node->parent);
                if (det_slot) {
                    if (webr_dom_has_attr(det_el, "open")) {
                        st = webr_dom_remove_attr(doc, det_slot, "open", 4u);
                    } else {
                        st = webr_dom_set_attr(doc, det_slot, "open", 4u, "", 0u);
                    }
                    if (st != WEBR_OK) {
                        yyjson_doc_free(jdoc);
                        webr_err_set(err, st, "failed to toggle details open attribute");
                        return st;
                    }
                }
            }
        } else if (tag == LXB_TAG_BUTTON) {
            webr_str_view_t bt = webr_dom_get_attr(el, "type");
            if (bt.ptr && ascii_ieq(bt.ptr, bt.len, "reset")) {
                lxb_dom_element_t *form_el = get_form_owner(doc, el);
                if (form_el) {
                    st = webr_dom_reset_form(doc, form_el);
                    if (st != WEBR_OK) {
                        yyjson_doc_free(jdoc);
                        webr_err_set(err, st, "failed to reset form");
                        return st;
                    }
                }
            } else if (!bt.ptr || bt.len == 0 || ascii_ieq(bt.ptr, bt.len, "submit")) {
                /* Per HTML spec, <button> inside <form> defaults to type="submit" */
                lxb_dom_element_t *form_el = get_form_owner(doc, el);
                if (form_el) {
                    st = serialize_form_submission(doc, page_url, form_el, el, out_nav_req, err);
                    if (st != WEBR_OK) {
                        yyjson_doc_free(jdoc);
                        return st;
                    }
                    navigated = (out_nav_req && out_nav_req->should_navigate);
                }
            }
        } else {
            /* Check target or ancestor <a href="..."> */
            lxb_dom_element_t *anchor = NULL;
            if (tag == LXB_TAG_A && webr_dom_has_attr(el, "href")) {
                anchor = el;
            } else {
                for (lxb_dom_node_t *p = node->parent; p != NULL; p = p->parent) {
                    if (p->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                        lxb_dom_node_tag_id(p) == LXB_TAG_A &&
                        webr_dom_has_attr(lxb_dom_interface_element(p), "href")) {
                        anchor = lxb_dom_interface_element(p);
                        break;
                    }
                }
            }

            if (anchor && out_nav_req) {
                webr_str_view_t href = webr_dom_get_attr(anchor, "href");
                size_t          hs   = 0;
                size_t          he   = href.len;
                while (hs < he && is_ascii_ws((unsigned char)href.ptr[hs])) {
                    hs++;
                }
                while (he > hs && is_ascii_ws((unsigned char)href.ptr[he - 1u])) {
                    he--;
                }
                if (he > hs && href.ptr[hs] != '#') {
                    char *raw_href = heap_strndup(href.ptr + hs, he - hs);
                    if (!raw_href) {
                        yyjson_doc_free(jdoc);
                        webr_err_set(err, WEBR_ERR_OOM, "OOM copying link href");
                        return WEBR_ERR_OOM;
                    }
                    const char *base_url = (page_url && page_url[0] != '\0')
                                               ? page_url
                                               : doc->base_url;
                    webr_parsed_url_t parsed;
                    memset(&parsed, 0, sizeof(parsed));
                    if (webr_url_parse(raw_href, base_url, &parsed) &&
                        parsed.href && webr_url_is_allowed_scheme(parsed.scheme)) {
                        webr_action_nav_req_free(out_nav_req);
                        out_nav_req->should_navigate = true;
                        out_nav_req->method          = heap_strdup("GET");
                        out_nav_req->url             = heap_strdup(parsed.href);
                        if (!out_nav_req->method || !out_nav_req->url) {
                            webr_action_nav_req_free(out_nav_req);
                            webr_url_free(&parsed);
                            free(raw_href);
                            yyjson_doc_free(jdoc);
                            webr_err_set(err, WEBR_ERR_OOM, "OOM building link nav_req");
                            return WEBR_ERR_OOM;
                        }
                        navigated = true;
                    }
                    webr_url_free(&parsed);
                    free(raw_href);
                }
            }
        }
    } else {
        yyjson_doc_free(jdoc);
        webr_err_setf(err, WEBR_ERR_INVALID_ARG, "unsupported Mode A action op '%s'", op_str);
        return WEBR_ERR_INVALID_ARG;
    }

    st = write_action_summary(op_str, node_ref, navigated, doc->dom_epoch, out_summary_json);
    yyjson_doc_free(jdoc);
    if (st != WEBR_OK) {
        webr_err_set(err, st, "failed to serialize action summary JSON");
    }
    return st;
}
