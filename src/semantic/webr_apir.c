#include "semantic/webr_semantic.h"
#include "semantic/webr_reader.h"
#include "net/webr_net.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yyjson.h>

/* ==========================================================================
 * WebR APIR v1 Semantic Projector & Serializer (RFC-0003 §2, §3.1)
 * ========================================================================== */

#define WEBR_APIR_DEFAULT_MAX_NODES      512u
#define WEBR_APIR_DEFAULT_MAX_TEXT_CHARS 16000u
#define WEBR_APIR_SNAP_BUDGET_BYTES      ((size_t)8u * 1024u * 1024u)

typedef enum apir_mode {
    APIR_MODE_FULL             = 0,
    APIR_MODE_INTERACTIVE_ONLY = 1,
    APIR_MODE_READER           = 2
} apir_mode_t;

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

static bool rel_contains_token(webr_str_view_t rel, const char *token) {
    if (!rel.ptr || rel.len == 0) {
        return false;
    }
    size_t pos = 0;
    while (pos < rel.len) {
        while (pos < rel.len && is_ascii_ws((unsigned char)rel.ptr[pos])) {
            pos++;
        }
        size_t start = pos;
        while (pos < rel.len && !is_ascii_ws((unsigned char)rel.ptr[pos])) {
            pos++;
        }
        if (pos > start && ascii_ieq(rel.ptr + start, pos - start, token)) {
            return true;
        }
    }
    return false;
}

/* Clamp to <= max_bytes and strip any incomplete trailing UTF-8 sequence */
static size_t utf8_clamp_len(const char *s, size_t len, size_t max_bytes) {
    size_t n = (len < max_bytes) ? len : max_bytes;
    if (n == 0) {
        return 0;
    }
    size_t i = n;
    while (i > 0 && (((unsigned char)s[i - 1u] & 0xC0u) == 0x80u)) {
        i--;
    }
    if (i == 0) {
        return 0;
    }
    unsigned char lead = (unsigned char)s[i - 1u];
    if ((lead & 0x80u) == 0u) {
        return n;
    }
    size_t seq_len = 0;
    if ((lead & 0xE0u) == 0xC0u) {
        seq_len = 2u;
    } else if ((lead & 0xF0u) == 0xE0u) {
        seq_len = 3u;
    } else if ((lead & 0xF8u) == 0xF0u) {
        seq_len = 4u;
    } else {
        return i - 1u;
    }
    size_t avail = n - (i - 1u);
    return (avail < seq_len) ? (i - 1u) : n;
}

static webr_str_view_t arena_normalize_ws(webr_arena_t *arena, const char *src, size_t len,
                                          size_t max_bytes, bool *out_truncated) {
    webr_str_view_t empty = { NULL, 0 };
    if (out_truncated) {
        *out_truncated = false;
    }
    if (!arena || !src || len == 0 || max_bytes == 0) {
        return empty;
    }

    size_t cap = (len < max_bytes) ? len : max_bytes;
    char  *dst = (char *)webr_arena_alloc_aligned(arena, cap + 1u, 1u);
    if (!dst) {
        return empty;
    }

    size_t out_len = 0;
    bool   in_ws   = true;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (is_ascii_ws(c)) {
            if (!in_ws) {
                if (out_len < cap) {
                    dst[out_len++] = ' ';
                    in_ws          = true;
                } else {
                    if (out_truncated) {
                        *out_truncated = true;
                    }
                    break;
                }
            }
        } else {
            if (out_len < cap) {
                dst[out_len++] = (char)c;
                in_ws          = false;
            } else {
                if (out_truncated) {
                    *out_truncated = true;
                }
                break;
            }
        }
    }

    out_len = utf8_clamp_len(dst, out_len, cap);
    while (out_len > 0 && is_ascii_ws((unsigned char)dst[out_len - 1u])) {
        out_len--;
    }
    if (out_len == 0) {
        return empty;
    }
    dst[out_len] = '\0';
    webr_str_view_t sv = { dst, out_len };
    return sv;
}

static char *resolve_url_into_arena(webr_arena_t *arena, webr_str_view_t raw, const char *base_url) {
    if (!arena || !raw.ptr || raw.len == 0) {
        return NULL;
    }

    /* Trim leading/trailing ASCII whitespace per WHATWG URL rules */
    size_t start = 0;
    size_t end   = raw.len;
    while (start < end && is_ascii_ws((unsigned char)raw.ptr[start])) {
        start++;
    }
    while (end > start && is_ascii_ws((unsigned char)raw.ptr[end - 1u])) {
        end--;
    }
    if (end <= start) {
        return NULL;
    }

    size_t tlen = end - start;
    char   stack_buf[512];
    char  *tmp = stack_buf;
    if (tlen >= sizeof(stack_buf)) {
        tmp = (char *)malloc(tlen + 1u);
        if (!tmp) {
            return NULL;
        }
    }
    memcpy(tmp, raw.ptr + start, tlen);
    tmp[tlen] = '\0';

    webr_parsed_url_t parsed;
    memset(&parsed, 0, sizeof(parsed));
    char *result = NULL;
    if (webr_url_parse(tmp, base_url, &parsed) && parsed.href && parsed.href[0] != '\0') {
        result = webr_arena_strdup(arena, parsed.href);
    } else {
        result = webr_arena_strndup(arena, tmp, tlen);
    }
    webr_url_free(&parsed);

    if (tmp != stack_buf) {
        free(tmp);
    }
    return result;
}

static void snap_free_internal(webr_snapshot_t *snap) {
    if (!snap) {
        return;
    }
    if (snap->nodes) {
        webr_budget_free(&snap->budget, snap->nodes, snap->node_cap * sizeof(webr_agent_node_t));
    }
    webr_arena_destroy(&snap->arena);
    free(snap);
}

/* ==========================================================================
 * 1. Ref String Parsing & Lookup
 * ========================================================================== */

bool webr_parse_ref_str(const char *ref_str, uint32_t *out_ref_id) {
    if (!ref_str || ref_str[0] != 'n' || ref_str[1] == '\0') {
        return false;
    }
    uint64_t acc = 0;
    for (const char *p = ref_str + 1; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        acc = acc * 10u + (uint64_t)(*p - '0');
        if (acc > (uint64_t)UINT32_MAX) {
            return false;
        }
    }
    if (acc == 0) {
        return false;
    }
    if (out_ref_id) {
        *out_ref_id = (uint32_t)acc;
    }
    return true;
}

size_t webr_snapshot_find_by_ref(const webr_snapshot_t *snap, uint32_t ref_id) {
    if (!snap || ref_id == 0 || snap->node_count == 0) {
        return SIZE_MAX;
    }
    /* O(1) fast path: refs are assigned sequentially 1..node_count */
    if ((size_t)(ref_id - 1u) < snap->node_count &&
        snap->nodes[ref_id - 1u].ref_id == ref_id) {
        return (size_t)(ref_id - 1u);
    }
    for (size_t i = 0; i < snap->node_count; i++) {
        if (snap->nodes[i].ref_id == ref_id) {
            return i;
        }
    }
    return SIZE_MAX;
}

/* ==========================================================================
 * 2. Snapshot Builder Context & Child-List Maintenance
 * ========================================================================== */

typedef struct apir_builder {
    webr_document_t *doc;
    webr_snapshot_t *snap;
    uint32_t        *last_child;     /* parallel array of tail child indices */
    size_t           last_child_cap;
    apir_mode_t      mode;
    uint32_t         max_nodes;
    uint32_t         max_text_chars;
    uint32_t         emitted_text_chars;
    webr_sbuf_t      acc_scratch;
    bool             oom;
    bool             trailing_ws;    /* preserves space across adjacent inline text nodes */
} apir_builder_t;

static bool builder_push_node(apir_builder_t *b, uint32_t parent_idx,
                              const webr_agent_node_t *node, uint32_t *out_idx) {
    webr_snapshot_t *snap = b->snap;
    if (snap->node_count >= b->max_nodes) {
        snap->truncated = true;
        snap->omitted_nodes++;
        return false;
    }

    if (snap->node_count == snap->node_cap) {
        size_t new_cap = (snap->node_cap == 0) ? 64u : (snap->node_cap * 2u);
        size_t old_sz  = snap->node_cap * sizeof(webr_agent_node_t);
        size_t new_sz  = new_cap * sizeof(webr_agent_node_t);
        webr_agent_node_t *next = (webr_agent_node_t *)webr_budget_realloc(
            &snap->budget, snap->nodes, old_sz, new_sz);
        if (!next) {
            b->oom = true;
            return false;
        }
        snap->nodes    = next;
        snap->node_cap = new_cap;

        uint32_t *next_lc = (uint32_t *)realloc(b->last_child, new_cap * sizeof(uint32_t));
        if (!next_lc) {
            b->oom = true;
            return false;
        }
        b->last_child     = next_lc;
        b->last_child_cap = new_cap;
    }

    uint32_t idx = (uint32_t)snap->node_count++;
    snap->nodes[idx]              = *node;
    snap->nodes[idx].ref_id       = idx + 1u;
    snap->nodes[idx].parent_idx   = parent_idx;
    snap->nodes[idx].first_child  = WEBR_INDEX_NONE;
    snap->nodes[idx].next_sibling = WEBR_INDEX_NONE;
    b->last_child[idx]            = WEBR_INDEX_NONE;

    if (parent_idx != WEBR_INDEX_NONE && parent_idx < idx) {
        if (snap->nodes[parent_idx].first_child == WEBR_INDEX_NONE) {
            snap->nodes[parent_idx].first_child = idx;
        } else {
            uint32_t tail = b->last_child[parent_idx];
            if (tail != WEBR_INDEX_NONE && tail < idx) {
                snap->nodes[tail].next_sibling = idx;
            }
        }
        b->last_child[parent_idx] = idx;
    }

    if (node->states & WEBR_STATE_FOCUSED) {
        snap->focused_ref_id = snap->nodes[idx].ref_id;
    }

    if (out_idx) {
        *out_idx = idx;
    }
    return true;
}

/* ==========================================================================
 * 3. Element Classification, Interactivity & Folding Helpers
 * ========================================================================== */

static bool parse_nonneg_tabindex(const lxb_dom_element_t *el) {
    webr_str_view_t ti = webr_dom_get_attr(el, "tabindex");
    if (!ti.ptr || ti.len == 0) {
        return false;
    }
    char   buf[32];
    size_t n = (ti.len < sizeof(buf) - 1u) ? ti.len : (sizeof(buf) - 1u);
    memcpy(buf, ti.ptr, n);
    buf[n] = '\0';
    char *endp = NULL;
    long  v    = strtol(buf, &endp, 10);
    return (endp != buf && v >= 0);
}

static bool is_contenteditable_el(const lxb_dom_element_t *el) {
    if (!webr_dom_has_attr(el, "contenteditable")) {
        return false;
    }
    webr_str_view_t ce = webr_dom_get_attr(el, "contenteditable");
    if (!ce.ptr || ce.len == 0) {
        return true; /* bare contenteditable="" means true */
    }
    return ascii_ieq(ce.ptr, ce.len, "true") ||
           ascii_ieq(ce.ptr, ce.len, "plaintext-only");
}

static bool has_visible_content_in_subtree(webr_document_t *doc, lxb_dom_node_t *root, int depth) {
    if (!root || depth > 8) {
        return false;
    }
    for (lxb_dom_node_t *ch = root->first_child; ch != NULL; ch = ch->next) {
        if (ch->type == LXB_DOM_NODE_TYPE_TEXT) {
            lxb_dom_character_data_t *cd = lxb_dom_interface_character_data(ch);
            for (size_t i = 0; i < cd->data.length; i++) {
                if (!is_ascii_ws((unsigned char)cd->data.data[i])) {
                    return true;
                }
            }
        } else if (ch->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_tag_id_t tag = lxb_dom_node_tag_id(ch);
            if (tag == LXB_TAG_SCRIPT || tag == LXB_TAG_STYLE ||
                tag == LXB_TAG_NOSCRIPT || tag == LXB_TAG_TEMPLATE) {
                continue;
            }
            webr_node_slot_t *cslot = webr_doc_slot_for_lxb(doc, ch);
            if (cslot && webr_style_is_subtree_pruned(doc, cslot)) {
                continue;
            }
            if (tag == LXB_TAG_IMG || tag == LXB_TAG_SVG) {
                return true;
            }
            if (has_visible_content_in_subtree(doc, ch, depth + 1)) {
                return true;
            }
        }
    }
    return false;
}

static bool is_element_interactive_tag(lxb_dom_element_t *el, webr_node_slot_t *slot) {
    lxb_tag_id_t tag = lxb_dom_node_tag_id(lxb_dom_interface_node(el));
    if (tag == LXB_TAG_BUTTON || tag == LXB_TAG_INPUT || tag == LXB_TAG_SELECT ||
        tag == LXB_TAG_TEXTAREA || tag == LXB_TAG_SUMMARY) {
        return true;
    }
    if (tag == LXB_TAG_A && webr_dom_has_attr(el, "href")) {
        return true;
    }
    if (slot && (slot->flags & WEBR_NF_HAS_CLICK_LISTENER)) {
        return true;
    }
    if (webr_dom_has_attr(el, "onclick") || parse_nonneg_tabindex(el) ||
        is_contenteditable_el(el)) {
        return true;
    }
    webr_str_view_t r = webr_dom_get_attr(el, "role");
    if (r.ptr && r.len > 0) {
        webr_role_t role = WEBR_ROLE_DOCUMENT;
        if (webr_role_from_str(r.ptr, r.len, &role)) {
            if (role == WEBR_ROLE_BUTTON || role == WEBR_ROLE_LINK ||
                role == WEBR_ROLE_TEXTBOX || role == WEBR_ROLE_SEARCHBOX ||
                role == WEBR_ROLE_CHECKBOX || role == WEBR_ROLE_RADIO ||
                role == WEBR_ROLE_COMBOBOX || role == WEBR_ROLE_TAB ||
                role == WEBR_ROLE_MENUITEM || role == WEBR_ROLE_GENERIC_INTERACTIVE) {
                return true;
            }
        }
    }
    return false;
}

static bool has_interactive_descendant(webr_document_t *doc, lxb_dom_node_t *root, int depth) {
    if (!root || depth > 8) {
        return false;
    }
    for (lxb_dom_node_t *ch = root->first_child; ch != NULL; ch = ch->next) {
        if (ch->type != LXB_DOM_NODE_TYPE_ELEMENT) {
            continue;
        }
        lxb_tag_id_t tag = lxb_dom_node_tag_id(ch);
        if (tag == LXB_TAG_SCRIPT || tag == LXB_TAG_STYLE ||
            tag == LXB_TAG_NOSCRIPT || tag == LXB_TAG_TEMPLATE) {
            continue;
        }
        webr_node_slot_t *cslot = webr_doc_slot_for_lxb(doc, ch);
        if (cslot && webr_style_is_subtree_pruned(doc, cslot)) {
            continue;
        }
        lxb_dom_element_t *cel = lxb_dom_interface_element(ch);
        if (is_element_interactive_tag(cel, cslot)) {
            return true;
        }
        if (has_interactive_descendant(doc, ch, depth + 1)) {
            return true;
        }
    }
    return false;
}

static bool section_has_heading_or_label(webr_document_t *doc, lxb_dom_element_t *el) {
    webr_str_view_t al = webr_dom_get_attr(el, "aria-label");
    if (al.ptr && al.len > 0) {
        return true;
    }
    webr_str_view_t alb = webr_dom_get_attr(el, "aria-labelledby");
    if (alb.ptr && alb.len > 0) {
        return true;
    }
    /* Direct child heading h1..h6 */
    lxb_dom_node_t *node = lxb_dom_interface_node(el);
    for (lxb_dom_node_t *ch = node->first_child; ch != NULL; ch = ch->next) {
        if (ch->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_tag_id_t ctag = lxb_dom_node_tag_id(ch);
            if (ctag >= LXB_TAG_H1 && ctag <= LXB_TAG_H6) {
                webr_node_slot_t *cslot = webr_doc_slot_for_lxb(doc, ch);
                if (!cslot || !webr_style_is_subtree_pruned(doc, cslot)) {
                    return true;
                }
            }
        }
    }
    return false;
}

static uint16_t compute_states(webr_document_t *doc, lxb_dom_element_t *el,
                               webr_node_slot_t *slot, lxb_tag_id_t tag) {
    uint16_t states = WEBR_STATE_NONE;

    if (webr_dom_is_disabled(el)) {
        states |= WEBR_STATE_DISABLED;
    } else {
        webr_str_view_t ad = webr_dom_get_attr(el, "aria-disabled");
        if (ad.ptr && ascii_ieq(ad.ptr, ad.len, "true")) {
            states |= WEBR_STATE_DISABLED;
        }
    }

    if (webr_dom_has_attr(el, "readonly")) {
        states |= WEBR_STATE_READONLY;
    } else {
        webr_str_view_t ar = webr_dom_get_attr(el, "aria-readonly");
        if (ar.ptr && ascii_ieq(ar.ptr, ar.len, "true")) {
            states |= WEBR_STATE_READONLY;
        }
    }

    if (webr_dom_has_attr(el, "required")) {
        states |= WEBR_STATE_REQUIRED;
    } else {
        webr_str_view_t arq = webr_dom_get_attr(el, "aria-required");
        if (arq.ptr && ascii_ieq(arq.ptr, arq.len, "true")) {
            states |= WEBR_STATE_REQUIRED;
        }
    }

    if (tag == LXB_TAG_INPUT) {
        webr_str_view_t itype = webr_dom_get_attr(el, "type");
        if (itype.ptr && (ascii_ieq(itype.ptr, itype.len, "checkbox") ||
                          ascii_ieq(itype.ptr, itype.len, "radio"))) {
            if (slot ? webr_dom_get_input_checked(slot) : webr_dom_has_attr(el, "checked")) {
                states |= WEBR_STATE_CHECKED;
            }
        }
    } else {
        webr_str_view_t ac = webr_dom_get_attr(el, "aria-checked");
        if (ac.ptr && ascii_ieq(ac.ptr, ac.len, "true")) {
            states |= WEBR_STATE_CHECKED;
        }
    }

    if (tag == LXB_TAG_OPTION) {
        if (slot ? webr_dom_get_option_selected(slot) : webr_dom_has_attr(el, "selected")) {
            states |= WEBR_STATE_SELECTED;
        }
    } else {
        webr_str_view_t as = webr_dom_get_attr(el, "aria-selected");
        if (as.ptr && ascii_ieq(as.ptr, as.len, "true")) {
            states |= WEBR_STATE_SELECTED;
        }
    }

    webr_str_view_t ae = webr_dom_get_attr(el, "aria-expanded");
    if (ae.ptr && ascii_ieq(ae.ptr, ae.len, "true")) {
        states |= WEBR_STATE_EXPANDED;
    } else if (tag == LXB_TAG_DETAILS && webr_dom_has_attr(el, "open")) {
        states |= WEBR_STATE_EXPANDED;
    } else if (tag == LXB_TAG_SUMMARY) {
        lxb_dom_node_t *p = lxb_dom_interface_node(el)->parent;
        if (p && p->type == LXB_DOM_NODE_TYPE_ELEMENT &&
            lxb_dom_node_tag_id(p) == LXB_TAG_DETAILS &&
            webr_dom_has_attr(lxb_dom_interface_element(p), "open")) {
            states |= WEBR_STATE_EXPANDED;
        }
    }

    if (doc->active_node_id != WEBR_NODE_ID_NULL) {
        webr_node_id_t my_id = webr_doc_id_for_lxb(doc, lxb_dom_interface_node(el));
        if (my_id != WEBR_NODE_ID_NULL && my_id == doc->active_node_id) {
            states |= WEBR_STATE_FOCUSED;
        }
    }

    webr_str_view_t ai = webr_dom_get_attr(el, "aria-invalid");
    if (ai.ptr && ai.len > 0 && !ascii_ieq(ai.ptr, ai.len, "false")) {
        states |= WEBR_STATE_INVALID;
    }

    return states;
}

static webr_str_view_t get_select_current_value(webr_document_t *doc, lxb_dom_element_t *select_el,
                                                webr_arena_t *arena) {
    webr_str_view_t empty     = { NULL, 0 };
    lxb_dom_node_t *first_opt = NULL;
    lxb_dom_node_t *sel_opt   = NULL;
    bool            is_mult   = webr_dom_has_attr(select_el, "multiple");

    lxb_dom_node_t *root = lxb_dom_interface_node(select_el);
    lxb_dom_node_t *cur  = root->first_child;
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
            if (is_s && !sel_opt) {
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
        return empty;
    }
    lxb_dom_element_t *cel = lxb_dom_interface_element(chosen);
    if (webr_dom_has_attr(cel, "value")) {
        webr_str_view_t v = webr_dom_get_attr(cel, "value");
        if (v.ptr && v.len > 0) {
            char *dup = webr_arena_strndup(arena, v.ptr, v.len);
            if (dup) {
                webr_str_view_t sv = { dup, v.len };
                return sv;
            }
        }
        return empty;
    }
    size_t      tlen = 0;
    lxb_char_t *txt  = lxb_dom_node_text_content(chosen, &tlen);
    if (!txt) {
        return empty;
    }
    webr_str_view_t norm = arena_normalize_ws(arena, (const char *)txt, tlen, 256u, NULL);
    (void)lxb_dom_document_destroy_text(chosen->owner_document, txt);
    return norm;
}

typedef struct el_class {
    bool        emit;
    bool        consume_text;
    bool        is_password;
    bool        skip_children;
    webr_role_t role;
    uint8_t     heading_level;
    uint16_t    actions;
    uint16_t    states;
} el_class_t;

static void classify_element(webr_document_t *doc, lxb_dom_element_t *el,
                             webr_node_slot_t *slot, bool parent_cursor_ptr,
                             el_class_t *out) {
    memset(out, 0, sizeof(*out));
    lxb_dom_node_t *node = lxb_dom_interface_node(el);
    lxb_tag_id_t    tag  = lxb_dom_node_tag_id(node);

    out->states = compute_states(doc, el, slot, tag);

    /* Interactivity signals (CRITICAL Rule — RFC-0003 §3.1 #2) */
    bool has_click    = (slot && (slot->flags & WEBR_NF_HAS_CLICK_LISTENER)) ||
                        webr_dom_has_attr(el, "onclick");
    bool has_tabindex = parse_nonneg_tabindex(el);
    bool is_editable  = is_contenteditable_el(el);
    bool self_cur_ptr = (slot && webr_style_is_cursor_pointer(doc, slot)) &&
                        !parent_cursor_ptr &&
                        has_visible_content_in_subtree(doc, node, 0);
    bool is_generic_interactive = has_click || has_tabindex || is_editable || self_cur_ptr;

    /* 1. Explicit ARIA role attribute */
    webr_str_view_t role_attr = webr_dom_get_attr(el, "role");
    bool            explicit_none = false;
    if (role_attr.ptr && role_attr.len > 0) {
        if (ascii_ieq(role_attr.ptr, role_attr.len, "none") ||
            ascii_ieq(role_attr.ptr, role_attr.len, "presentation")) {
            explicit_none = true;
        } else {
            webr_role_t r = WEBR_ROLE_DOCUMENT;
            if (webr_role_from_str(role_attr.ptr, role_attr.len, &r)) {
                out->emit = true;
                out->role = r;
                switch (r) {
                    case WEBR_ROLE_BUTTON:
                    case WEBR_ROLE_LINK:
                    case WEBR_ROLE_TAB:
                    case WEBR_ROLE_MENUITEM:
                        out->actions      = WEBR_ACT_CLICK | WEBR_ACT_FOCUS;
                        out->consume_text = !has_interactive_descendant(doc, node, 0);
                        break;
                    case WEBR_ROLE_CHECKBOX:
                    case WEBR_ROLE_RADIO:
                        out->actions      = WEBR_ACT_CHECK | WEBR_ACT_CLICK | WEBR_ACT_FOCUS;
                        out->consume_text = !has_interactive_descendant(doc, node, 0);
                        break;
                    case WEBR_ROLE_TEXTBOX:
                    case WEBR_ROLE_SEARCHBOX:
                        out->actions      = WEBR_ACT_FILL | WEBR_ACT_FOCUS;
                        out->consume_text = (tag == LXB_TAG_INPUT || tag == LXB_TAG_TEXTAREA);
                        break;
                    case WEBR_ROLE_PASSWORD:
                        out->actions      = WEBR_ACT_FILL | WEBR_ACT_FOCUS;
                        out->is_password  = true;
                        out->consume_text = true;
                        break;
                    case WEBR_ROLE_COMBOBOX:
                        out->actions = WEBR_ACT_SELECT | WEBR_ACT_FOCUS;
                        break;
                    case WEBR_ROLE_OPTION:
                        out->actions      = WEBR_ACT_SELECT;
                        out->consume_text = true;
                        break;
                    case WEBR_ROLE_FORM:
                        out->actions = WEBR_ACT_SUBMIT;
                        break;
                    case WEBR_ROLE_HEADING: {
                        out->heading_level = 2u;
                        webr_str_view_t lv = webr_dom_get_attr(el, "aria-level");
                        if (lv.ptr && lv.len == 1u && lv.ptr[0] >= '1' && lv.ptr[0] <= '6') {
                            out->heading_level = (uint8_t)(lv.ptr[0] - '0');
                        }
                        out->consume_text = !has_interactive_descendant(doc, node, 0);
                        break;
                    }
                    case WEBR_ROLE_IMG:
                        out->consume_text = true;
                        break;
                    case WEBR_ROLE_GENERIC_INTERACTIVE:
                        out->actions      = WEBR_ACT_CLICK | WEBR_ACT_FOCUS;
                        out->consume_text = !has_interactive_descendant(doc, node, 0);
                        break;
                    default:
                        break;
                }
                if (webr_dom_has_attr(el, "aria-expanded")) {
                    out->actions |= WEBR_ACT_EXPAND;
                }
                if (has_click || self_cur_ptr) {
                    out->actions |= WEBR_ACT_CLICK;
                }
                if (tag == LXB_TAG_INPUT) {
                    webr_str_view_t itype = webr_dom_get_attr(el, "type");
                    if (itype.ptr && ascii_ieq(itype.ptr, itype.len, "password")) {
                        out->is_password = true;
                    }
                }
                return;
            }
        }
    }

    /* 2. Native HTML tag mapping (unless explicitly marked role="none"/"presentation" and non-interactive) */
    if (!explicit_none || is_generic_interactive) {
        switch (tag) {
            case LXB_TAG_MAIN:
                out->emit = true;
                out->role = WEBR_ROLE_MAIN;
                break;
            case LXB_TAG_NAV:
                out->emit = true;
                out->role = WEBR_ROLE_NAVIGATION;
                break;
            case LXB_TAG_HEADER:
                out->emit = true;
                out->role = WEBR_ROLE_BANNER;
                break;
            case LXB_TAG_FOOTER:
                out->emit = true;
                out->role = WEBR_ROLE_CONTENTINFO;
                break;
            case LXB_TAG_SEARCH:
                out->emit = true;
                out->role = WEBR_ROLE_SEARCH;
                break;
            case LXB_TAG_FORM:
                out->emit    = true;
                out->role    = WEBR_ROLE_FORM;
                out->actions = WEBR_ACT_SUBMIT;
                break;
            case LXB_TAG_DIALOG:
                out->emit = true;
                out->role = WEBR_ROLE_DIALOG;
                break;
            case LXB_TAG_ARTICLE:
            case LXB_TAG_ASIDE:
            case LXB_TAG_FIELDSET:
                out->emit = true;
                out->role = WEBR_ROLE_REGION;
                break;
            case LXB_TAG_SECTION:
                if (section_has_heading_or_label(doc, el)) {
                    out->emit = true;
                    out->role = WEBR_ROLE_REGION;
                }
                break;
            case LXB_TAG_H1:
            case LXB_TAG_H2:
            case LXB_TAG_H3:
            case LXB_TAG_H4:
            case LXB_TAG_H5:
            case LXB_TAG_H6:
                out->emit          = true;
                out->role          = WEBR_ROLE_HEADING;
                out->heading_level = (uint8_t)(tag - LXB_TAG_H1 + 1u);
                out->consume_text  = !has_interactive_descendant(doc, node, 0);
                break;
            case LXB_TAG_P:
                out->emit = true;
                out->role = WEBR_ROLE_PARAGRAPH;
                break;
            case LXB_TAG_UL:
            case LXB_TAG_OL:
            case LXB_TAG_DL:
                out->emit = true;
                out->role = WEBR_ROLE_LIST;
                break;
            case LXB_TAG_LI:
                out->emit = true;
                out->role = WEBR_ROLE_LISTITEM;
                if (has_click || has_tabindex || self_cur_ptr) {
                    out->actions |= WEBR_ACT_CLICK | WEBR_ACT_FOCUS;
                }
                break;
            case LXB_TAG_MENU:
                out->emit = true;
                out->role = WEBR_ROLE_MENU;
                break;
            case LXB_TAG_TABLE:
                out->emit = true;
                out->role = WEBR_ROLE_TABLE;
                break;
            case LXB_TAG_TR:
                out->emit = true;
                out->role = WEBR_ROLE_ROW;
                break;
            case LXB_TAG_TH:
                out->emit         = true;
                out->role         = WEBR_ROLE_COLUMNHEADER;
                out->consume_text = !has_interactive_descendant(doc, node, 0);
                break;
            case LXB_TAG_TD:
                out->emit         = true;
                out->role         = WEBR_ROLE_CELL;
                out->consume_text = !has_interactive_descendant(doc, node, 0);
                break;
            case LXB_TAG_IMG: {
                webr_str_view_t alt = webr_dom_get_attr(el, "alt");
                webr_str_view_t al  = webr_dom_get_attr(el, "aria-label");
                webr_str_view_t alb = webr_dom_get_attr(el, "aria-labelledby");
                webr_str_view_t ttl = webr_dom_get_attr(el, "title");
                /* Skip purely decorative <img alt=""> unless labeled or interactive */
                bool has_explicit_empty_alt = webr_dom_has_attr(el, "alt") && alt.len == 0;
                if (!has_explicit_empty_alt || al.len > 0 || alb.len > 0 ||
                    ttl.len > 0 || is_generic_interactive) {
                    out->emit         = true;
                    out->role         = WEBR_ROLE_IMG;
                    out->consume_text = true;
                }
                out->skip_children = true;
                break;
            }
            case LXB_TAG_SVG: {
                webr_str_view_t al  = webr_dom_get_attr(el, "aria-label");
                webr_str_view_t alb = webr_dom_get_attr(el, "aria-labelledby");
                bool            has_title = false;
                for (lxb_dom_node_t *sc = node->first_child; sc != NULL; sc = sc->next) {
                    if (sc->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                        lxb_dom_node_tag_id(sc) == LXB_TAG_TITLE) {
                        has_title = true;
                        break;
                    }
                }
                if (has_interactive_descendant(doc, node, 0)) {
                    out->emit = true;
                    out->role = WEBR_ROLE_REGION;
                } else if (is_generic_interactive) {
                    out->emit          = true;
                    out->role          = WEBR_ROLE_GENERIC_INTERACTIVE;
                    out->actions       = WEBR_ACT_CLICK | WEBR_ACT_FOCUS;
                    out->consume_text  = true;
                    out->skip_children = true;
                } else if (al.len > 0 || alb.len > 0 || has_title) {
                    out->emit          = true;
                    out->role          = WEBR_ROLE_IMG;
                    out->consume_text  = true;
                    out->skip_children = true;
                } else {
                    /* Purely decorative <svg>: prune geometry children */
                    out->emit          = false;
                    out->skip_children = true;
                }
                break;
            }
            case LXB_TAG_A:
                if (webr_dom_has_attr(el, "href")) {
                    out->emit         = true;
                    out->role         = WEBR_ROLE_LINK;
                    out->actions      = WEBR_ACT_CLICK | WEBR_ACT_FOCUS;
                    out->consume_text = !has_interactive_descendant(doc, node, 0);
                }
                break;
            case LXB_TAG_BUTTON:
                out->emit         = true;
                out->role         = WEBR_ROLE_BUTTON;
                out->actions      = WEBR_ACT_CLICK | WEBR_ACT_FOCUS;
                out->consume_text = true;
                break;
            case LXB_TAG_SUMMARY:
                out->emit         = true;
                out->role         = WEBR_ROLE_BUTTON;
                out->actions      = WEBR_ACT_CLICK | WEBR_ACT_EXPAND | WEBR_ACT_FOCUS;
                out->consume_text = true;
                break;
            case LXB_TAG_TEXTAREA:
                out->emit         = true;
                out->role         = WEBR_ROLE_TEXTBOX;
                out->actions      = WEBR_ACT_FILL | WEBR_ACT_FOCUS;
                out->consume_text = true;
                break;
            case LXB_TAG_SELECT:
                out->emit    = true;
                out->role    = WEBR_ROLE_COMBOBOX;
                out->actions = WEBR_ACT_SELECT | WEBR_ACT_FOCUS;
                break;
            case LXB_TAG_OPTION:
                out->emit         = true;
                out->role         = WEBR_ROLE_OPTION;
                out->actions      = WEBR_ACT_SELECT;
                out->consume_text = true;
                break;
            case LXB_TAG_INPUT: {
                webr_str_view_t itype = webr_dom_get_attr(el, "type");
                if (itype.ptr && ascii_ieq(itype.ptr, itype.len, "hidden")) {
                    out->emit          = false;
                    out->skip_children = true;
                    return;
                }
                out->emit         = true;
                out->consume_text = true;
                if (itype.ptr && ascii_ieq(itype.ptr, itype.len, "password")) {
                    out->role        = WEBR_ROLE_PASSWORD;
                    out->actions     = WEBR_ACT_FILL | WEBR_ACT_FOCUS;
                    out->is_password = true;
                } else if (itype.ptr && ascii_ieq(itype.ptr, itype.len, "checkbox")) {
                    out->role    = WEBR_ROLE_CHECKBOX;
                    out->actions = WEBR_ACT_CHECK | WEBR_ACT_CLICK | WEBR_ACT_FOCUS;
                } else if (itype.ptr && ascii_ieq(itype.ptr, itype.len, "radio")) {
                    out->role    = WEBR_ROLE_RADIO;
                    out->actions = WEBR_ACT_CHECK | WEBR_ACT_CLICK | WEBR_ACT_FOCUS;
                } else if (itype.ptr && ascii_ieq(itype.ptr, itype.len, "search")) {
                    out->role    = WEBR_ROLE_SEARCHBOX;
                    out->actions = WEBR_ACT_FILL | WEBR_ACT_FOCUS;
                } else if (itype.ptr && (ascii_ieq(itype.ptr, itype.len, "submit") ||
                                         ascii_ieq(itype.ptr, itype.len, "button") ||
                                         ascii_ieq(itype.ptr, itype.len, "reset") ||
                                         ascii_ieq(itype.ptr, itype.len, "image"))) {
                    out->role    = WEBR_ROLE_BUTTON;
                    out->actions = WEBR_ACT_CLICK | WEBR_ACT_FOCUS;
                } else {
                    out->role    = WEBR_ROLE_TEXTBOX;
                    out->actions = WEBR_ACT_FILL | WEBR_ACT_FOCUS;
                }
                break;
            }
            default:
                break;
        }
    }

    /* 3. NEVER collapse interactive generic containers (<div>/<span>/etc.) */
    if (!out->emit && is_generic_interactive) {
        out->emit = true;
        if (is_editable) {
            out->role         = WEBR_ROLE_TEXTBOX;
            out->actions      = WEBR_ACT_FILL | WEBR_ACT_CLICK | WEBR_ACT_FOCUS;
            out->consume_text = !has_interactive_descendant(doc, node, 0);
        } else {
            out->role         = WEBR_ROLE_GENERIC_INTERACTIVE;
            out->actions      = WEBR_ACT_CLICK | WEBR_ACT_FOCUS;
            out->consume_text = !has_interactive_descendant(doc, node, 0);
        }
    }

    /* 4. Generic element with explicit landmark label (aria-label / aria-labelledby) */
    if (!out->emit && !explicit_none) {
        webr_str_view_t al  = webr_dom_get_attr(el, "aria-label");
        webr_str_view_t alb = webr_dom_get_attr(el, "aria-labelledby");
        if (al.len > 0 || alb.len > 0) {
            out->emit = true;
            out->role = WEBR_ROLE_REGION;
        }
    }

    if (out->emit) {
        if (webr_dom_has_attr(el, "aria-expanded")) {
            out->actions |= WEBR_ACT_EXPAND;
        }
        if ((has_click || self_cur_ptr) && !(out->actions & WEBR_ACT_CLICK)) {
            out->actions |= WEBR_ACT_CLICK | WEBR_ACT_FOCUS;
        }
    }
}

/* ==========================================================================
 * 4. Semantic Folding DFS
 * ========================================================================== */

static void apir_walk_dom(apir_builder_t *b, lxb_dom_node_t *node, uint32_t parent_idx,
                          bool parent_el_visible, bool parent_cursor_ptr) {
    if (!node || b->oom) {
        return;
    }

    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        lxb_tag_id_t tag = lxb_dom_node_tag_id(node);
        if (tag == LXB_TAG_SCRIPT || tag == LXB_TAG_STYLE || tag == LXB_TAG_NOSCRIPT ||
            tag == LXB_TAG_TEMPLATE || tag == LXB_TAG_HEAD || tag == LXB_TAG_TITLE ||
            tag == LXB_TAG_META || tag == LXB_TAG_LINK || tag == LXB_TAG_BASE ||
            tag == LXB_TAG_PARAM || tag == LXB_TAG_SOURCE || tag == LXB_TAG_TRACK) {
            return;
        }

        lxb_dom_element_t *el   = lxb_dom_interface_element(node);
        webr_node_slot_t  *slot = webr_doc_slot_for_lxb(b->doc, node);

        /* Immediately prune subtrees where display:none / [hidden] / aria-hidden / inert */
        if (slot) {
            if (webr_style_is_subtree_pruned(b->doc, slot)) {
                return;
            }
        } else {
            if (webr_dom_has_attr(el, "hidden") || webr_dom_is_inert(el)) {
                return;
            }
            webr_str_view_t ah = webr_dom_get_attr(el, "aria-hidden");
            if (ah.ptr && ascii_ieq(ah.ptr, ah.len, "true")) {
                return;
            }
        }

        /* Reader mode prunes chrome landmarks */
        if (b->mode == APIR_MODE_READER) {
            if (tag == LXB_TAG_NAV || tag == LXB_TAG_FOOTER || tag == LXB_TAG_ASIDE) {
                return;
            }
            webr_str_view_t r = webr_dom_get_attr(el, "role");
            if (r.ptr && (ascii_ieq(r.ptr, r.len, "navigation") ||
                          ascii_ieq(r.ptr, r.len, "contentinfo") ||
                          ascii_ieq(r.ptr, r.len, "complementary") ||
                          ascii_ieq(r.ptr, r.len, "banner"))) {
                return;
            }
        }

        /* visibility: hidden (NOT pruned): skip emitting self, but continue recursing children */
        bool self_visible = slot ? webr_style_is_visible(b->doc, slot) : true;
        bool cur_ptr_here = slot ? webr_style_is_cursor_pointer(b->doc, slot) : false;

        if (!self_visible) {
            for (lxb_dom_node_t *ch = node->first_child; ch != NULL; ch = ch->next) {
                apir_walk_dom(b, ch, parent_idx, false, cur_ptr_here);
            }
            return;
        }

        /* Closed <details>: only direct <summary> child is visible */
        if (tag == LXB_TAG_DETAILS && !webr_dom_has_attr(el, "open")) {
            for (lxb_dom_node_t *ch = node->first_child; ch != NULL; ch = ch->next) {
                if (ch->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                    lxb_dom_node_tag_id(ch) == LXB_TAG_SUMMARY) {
                    apir_walk_dom(b, ch, parent_idx, true, cur_ptr_here);
                    break;
                }
            }
            return;
        }

        el_class_t cls;
        classify_element(b->doc, el, slot, parent_cursor_ptr, &cls);

        if (cls.skip_children && !cls.emit) {
            return;
        }

        bool should_emit = cls.emit;
        if (should_emit && b->mode == APIR_MODE_INTERACTIVE_ONLY && cls.actions == WEBR_ACT_NONE) {
            should_emit = false;
        }

        uint32_t next_parent = parent_idx;
        if (should_emit) {
            webr_agent_node_t anode;
            memset(&anode, 0, sizeof(anode));
            anode.source_node   = webr_doc_id_for_lxb(b->doc, node);
            anode.role          = cls.role;
            anode.heading_level = cls.heading_level;
            anode.actions       = cls.actions;
            anode.states        = cls.states;
            anode.is_password   = cls.is_password;

            if (slot && webr_accname_compute(b->doc, slot, &b->acc_scratch) &&
                b->acc_scratch.len > 0) {
                char *dup = webr_arena_strndup(&b->snap->arena, b->acc_scratch.data,
                                               b->acc_scratch.len);
                if (dup) {
                    anode.name.ptr = dup;
                    anode.name.len = b->acc_scratch.len;
                }
            }

            /* Link href or form control current value (password NEVER exposed!) */
            if (cls.is_password) {
                anode.value.ptr = NULL;
                anode.value.len = 0;
            } else if (tag == LXB_TAG_A || cls.role == WEBR_ROLE_LINK) {
                webr_str_view_t href = webr_dom_get_attr(el, "href");
                if (href.ptr && href.len > 0) {
                    char *resolved = resolve_url_into_arena(&b->snap->arena, href, b->snap->url);
                    if (resolved) {
                        anode.value.ptr = resolved;
                        anode.value.len = strlen(resolved);
                    }
                }
            } else if ((tag == LXB_TAG_INPUT && cls.role != WEBR_ROLE_BUTTON &&
                        cls.role != WEBR_ROLE_CHECKBOX && cls.role != WEBR_ROLE_RADIO) ||
                       tag == LXB_TAG_TEXTAREA) {
                if (slot) {
                    webr_str_view_t val = webr_dom_get_input_value(b->doc, slot);
                    if (val.ptr && val.len > 0) {
                        char *dup = webr_arena_strndup(&b->snap->arena, val.ptr, val.len);
                        if (dup) {
                            anode.value.ptr = dup;
                            anode.value.len = val.len;
                        }
                    }
                }
            } else if (is_contenteditable_el(el)) {
                size_t      tlen = 0;
                lxb_char_t *txt  = lxb_dom_node_text_content(node, &tlen);
                if (txt) {
                    if (tlen > 0) {
                        anode.value = arena_normalize_ws(&b->snap->arena, (const char *)txt,
                                                         tlen, 1024u, NULL);
                    }
                    (void)lxb_dom_document_destroy_text(node->owner_document, txt);
                }
            } else if (tag == LXB_TAG_SELECT) {
                anode.value = get_select_current_value(b->doc, el, &b->snap->arena);
            } else if (tag == LXB_TAG_OPTION) {
                if (webr_dom_has_attr(el, "value")) {
                    webr_str_view_t ov = webr_dom_get_attr(el, "value");
                    if (ov.ptr && ov.len > 0) {
                        char *dup = webr_arena_strndup(&b->snap->arena, ov.ptr, ov.len);
                        if (dup) {
                            anode.value.ptr = dup;
                            anode.value.len = ov.len;
                        }
                    }
                } else if (anode.name.ptr && anode.name.len > 0) {
                    anode.value = anode.name;
                }
            }

            uint32_t new_idx = parent_idx;
            if (!builder_push_node(b, parent_idx, &anode, &new_idx)) {
                return;
            }
            b->trailing_ws = false;
            next_parent    = new_idx;

            if (cls.consume_text || cls.skip_children) {
                return;
            }
        } else if (cls.skip_children) {
            return;
        }

        /* Block-level transparent wrappers separate adjacent text runs with space */
        bool is_blk_wrap = !should_emit && (tag == LXB_TAG_DIV || tag == LXB_TAG_BR);
        if (is_blk_wrap) {
            b->trailing_ws = true;
        }

        bool child_cur_ptr = cur_ptr_here || (cls.emit && cls.role == WEBR_ROLE_GENERIC_INTERACTIVE);
        for (lxb_dom_node_t *ch = node->first_child; ch != NULL; ch = ch->next) {
            apir_walk_dom(b, ch, next_parent, true, child_cur_ptr);
        }

        if (is_blk_wrap) {
            b->trailing_ws = true;
        }
        return;
    }

    if (node->type == LXB_DOM_NODE_TYPE_TEXT) {
        if (b->mode == APIR_MODE_INTERACTIVE_ONLY || !parent_el_visible) {
            return;
        }
        lxb_dom_character_data_t *ch = lxb_dom_interface_character_data(node);
        if (!ch->data.data || ch->data.length == 0) {
            return;
        }

        const char *raw_ptr = (const char *)ch->data.data;
        size_t      raw_len = ch->data.length;
        bool        lead_ws = is_ascii_ws((unsigned char)raw_ptr[0]);
        bool        trail_w = is_ascii_ws((unsigned char)raw_ptr[raw_len - 1u]);

        /* Check if pure whitespace */
        bool all_ws = true;
        for (size_t i = 0; i < raw_len; i++) {
            if (!is_ascii_ws((unsigned char)raw_ptr[i])) {
                all_ws = false;
                break;
            }
        }
        if (all_ws) {
            b->trailing_ws = true;
            return;
        }

        if (b->emitted_text_chars >= b->max_text_chars) {
            b->snap->truncated = true;
            b->snap->omitted_nodes++;
            return;
        }

        size_t rem      = (size_t)(b->max_text_chars - b->emitted_text_chars);
        bool   was_clip = false;
        webr_str_view_t norm = arena_normalize_ws(&b->snap->arena, raw_ptr, raw_len, rem, &was_clip);
        if (norm.len == 0) {
            return;
        }
        if (was_clip) {
            b->snap->truncated = true;
        }

        /* Merge into preceding sibling TEXT node under the same semantic parent */
        uint32_t tail_idx = (parent_idx != WEBR_INDEX_NONE && parent_idx < b->snap->node_count)
                                ? b->last_child[parent_idx]
                                : WEBR_INDEX_NONE;
        if (tail_idx != WEBR_INDEX_NONE && b->snap->nodes[tail_idx].role == WEBR_ROLE_TEXT &&
            b->snap->nodes[tail_idx].text.ptr && b->snap->nodes[tail_idx].text.len > 0) {
            webr_agent_node_t *prev      = &b->snap->nodes[tail_idx];
            bool               add_space = b->trailing_ws || lead_ws;
            size_t             sep_len   = add_space ? 1u : 0u;
            size_t             add_len   = norm.len;
            if (sep_len + add_len > rem) {
                add_len            = (rem > sep_len) ? (rem - sep_len) : 0u;
                add_len            = utf8_clamp_len(norm.ptr, norm.len, add_len);
                b->snap->truncated = true;
            }
            if (add_len > 0) {
                size_t merged_len = prev->text.len + sep_len + add_len;
                char  *merged     = (char *)webr_arena_alloc_aligned(&b->snap->arena, merged_len + 1u, 1u);
                if (!merged) {
                    b->oom = true;
                    return;
                }
                memcpy(merged, prev->text.ptr, prev->text.len);
                if (add_space) {
                    merged[prev->text.len] = ' ';
                }
                memcpy(merged + prev->text.len + sep_len, norm.ptr, add_len);
                merged[merged_len]   = '\0';
                prev->text.ptr       = merged;
                prev->text.len       = merged_len;
                b->emitted_text_chars += (uint32_t)(sep_len + add_len);
            }
            b->trailing_ws = trail_w;
            return;
        }

        webr_agent_node_t tnode;
        memset(&tnode, 0, sizeof(tnode));
        tnode.source_node = webr_doc_id_for_lxb(b->doc, node);
        tnode.role        = WEBR_ROLE_TEXT;
        tnode.text        = norm;
        if (builder_push_node(b, parent_idx, &tnode, NULL)) {
            b->emitted_text_chars += (uint32_t)norm.len;
            b->trailing_ws         = trail_w;
        }
        return;
    }

    /* Document / fragment / other containers */
    for (lxb_dom_node_t *ch = node->first_child; ch != NULL; ch = ch->next) {
        apir_walk_dom(b, ch, parent_idx, parent_el_visible, parent_cursor_ptr);
    }
}

/* ==========================================================================
 * 5. Metadata Extraction & Scope Resolution Helpers
 * ========================================================================== */

static const char *extract_canonical_url(webr_document_t *doc, const char *base_url,
                                         webr_arena_t *arena) {
    if (!doc || !doc->lxb_doc) {
        return NULL;
    }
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
            if (tag == LXB_TAG_LINK) {
                lxb_dom_element_t *el  = lxb_dom_interface_element(cur);
                webr_str_view_t    rel = webr_dom_get_attr(el, "rel");
                if (rel_contains_token(rel, "canonical")) {
                    webr_str_view_t href = webr_dom_get_attr(el, "href");
                    if (href.ptr && href.len > 0) {
                        return resolve_url_into_arena(arena, href, base_url);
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
    return NULL;
}

static lxb_dom_node_t *find_reader_root(webr_document_t *doc) {
    if (!doc || !doc->lxb_doc) {
        return NULL;
    }
    lxb_html_body_element_t *body    = lxb_html_document_body_element(doc->lxb_doc);
    lxb_dom_node_t          *start   = body ? lxb_dom_interface_node(body)
                                            : lxb_dom_interface_node(doc->lxb_doc);
    lxb_dom_node_t          *article = NULL;
    lxb_dom_node_t          *cur     = start;

    while (cur) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_tag_id_t      tag  = lxb_dom_node_tag_id(cur);
            webr_node_slot_t *slot = webr_doc_slot_for_lxb(doc, cur);
            if (tag == LXB_TAG_TEMPLATE || (slot && webr_style_is_subtree_pruned(doc, slot))) {
                while (cur && cur != start && !cur->next) {
                    cur = cur->parent;
                }
                if (cur && cur != start) {
                    cur = cur->next;
                } else {
                    break;
                }
                continue;
            }
            lxb_dom_element_t *el = lxb_dom_interface_element(cur);
            webr_str_view_t    r  = webr_dom_get_attr(el, "role");
            if (tag == LXB_TAG_MAIN || (r.ptr && ascii_ieq(r.ptr, r.len, "main"))) {
                return cur;
            }
            if (!article && tag == LXB_TAG_ARTICLE) {
                article = cur;
            }
        }
        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur && cur != start && !cur->next) {
                cur = cur->parent;
            }
            if (cur && cur != start) {
                cur = cur->next;
            } else {
                break;
            }
        }
    }
    return article ? article : start;
}

/* ==========================================================================
 * 6. Public APIR Builder: webr_apir_build
 * ========================================================================== */

webr_status_t webr_apir_build(webr_document_t *doc, const char *page_url,
                              int32_t http_status, uint8_t tier,
                              const webr_snapshot_opts_t *opts,
                              webr_snapshot_t **out_snap) {
    if (!doc || !out_snap) {
        return WEBR_ERR_INVALID_ARG;
    }
    *out_snap = NULL;

    webr_snapshot_opts_t effective;
    memset(&effective, 0, sizeof(effective));
    if (opts) {
        if (opts->struct_size != 0 && opts->struct_size != (uint32_t)sizeof(webr_snapshot_opts_t)) {
            return WEBR_ERR_INVALID_ARG;
        }
        effective = *opts;
    } else {
        effective.mode                    = "full";
        effective.max_nodes               = WEBR_APIR_DEFAULT_MAX_NODES;
        effective.max_text_chars          = WEBR_APIR_DEFAULT_MAX_TEXT_CHARS;
        effective.include_forms           = true;
        effective.include_structured_data = true;
        effective.include_tools           = true;
    }

    if (effective.max_nodes == 0) {
        effective.max_nodes = WEBR_APIR_DEFAULT_MAX_NODES;
    }
    if (effective.max_text_chars == 0) {
        effective.max_text_chars = WEBR_APIR_DEFAULT_MAX_TEXT_CHARS;
    }

    apir_mode_t mode = APIR_MODE_FULL;
    if (effective.mode && effective.mode[0] != '\0') {
        if (strcmp(effective.mode, "interactive_only") == 0) {
            mode = APIR_MODE_INTERACTIVE_ONLY;
        } else if (strcmp(effective.mode, "reader") == 0) {
            mode = APIR_MODE_READER;
        } else if (strcmp(effective.mode, "full") != 0) {
            return WEBR_ERR_INVALID_ARG;
        }
    }

    /* Resolve optional scope_ref before allocating final snapshot */
    lxb_dom_node_t *scope_node = NULL;
    if (effective.scope_ref && effective.scope_ref[0] != '\0') {
        uint32_t target_ref = 0;
        if (webr_parse_ref_str(effective.scope_ref, &target_ref)) {
            if (target_ref > 1u) {
                webr_snapshot_opts_t full_opts;
                memset(&full_opts, 0, sizeof(full_opts));
                full_opts.mode           = "full";
                full_opts.max_nodes      = (target_ref > 4096u) ? target_ref : 4096u;
                full_opts.max_text_chars = WEBR_APIR_DEFAULT_MAX_TEXT_CHARS;
                webr_snapshot_t *ref_snap = NULL;
                webr_status_t    rst = webr_apir_build(doc, page_url, http_status, tier,
                                                       &full_opts, &ref_snap);
                if (rst != WEBR_OK) {
                    return rst;
                }
                size_t idx = webr_snapshot_find_by_ref(ref_snap, target_ref);
                if (idx == SIZE_MAX || idx >= ref_snap->node_count) {
                    snap_free_internal(ref_snap);
                    return WEBR_ERR_NOT_FOUND;
                }
                webr_node_id_t    nid  = ref_snap->nodes[idx].source_node;
                webr_node_slot_t *slot = webr_doc_resolve_id(doc, nid);
                snap_free_internal(ref_snap);
                if (!slot || !slot->lxb_node) {
                    return WEBR_ERR_STALE_NODE;
                }
                scope_node = slot->lxb_node;
            }
        } else {
            webr_node_id_t nid = WEBR_NODE_ID_NULL;
            webr_status_t  qst = webr_dom_query_selector(doc, NULL, effective.scope_ref,
                                                         strlen(effective.scope_ref), &nid);
            if (qst != WEBR_OK) {
                return qst;
            }
            webr_node_slot_t *slot = webr_doc_resolve_id(doc, nid);
            if (!slot || !slot->lxb_node) {
                return WEBR_ERR_STALE_NODE;
            }
            scope_node = slot->lxb_node;
        }
    }

    webr_snapshot_t *snap = (webr_snapshot_t *)calloc(1u, sizeof(*snap));
    if (!snap) {
        return WEBR_ERR_OOM;
    }
    webr_budget_init(&snap->budget, WEBR_APIR_SNAP_BUDGET_BYTES);
    webr_arena_init(&snap->arena, WEBR_ARENA_DEFAULT_CHUNK_SIZE, &snap->budget);

    snap->dom_epoch         = doc->dom_epoch;
    snap->http_status       = http_status;
    snap->tier              = tier;
    snap->encoding_fallback = doc->encoding_fallback;
    if (doc->encoding_name[0] != '\0') {
        snap->encoding_name = webr_arena_strdup(&snap->arena, doc->encoding_name);
    }

    const char *eff_url = (page_url && page_url[0] != '\0')
                              ? page_url
                              : ((doc->base_url && doc->base_url[0] != '\0') ? doc->base_url : "about:blank");
    snap->url = webr_arena_strdup(&snap->arena, eff_url);
    if (!snap->url) {
        snap_free_internal(snap);
        return WEBR_ERR_OOM;
    }

    /* Fast-path delta short-circuit: since_epoch == dom_epoch */
    if (effective.since_epoch > 0 && effective.since_epoch == doc->dom_epoch) {
        snap->unchanged = true;
        *out_snap       = snap;
        return WEBR_OK;
    }

    /* Page metadata: <title>, <html lang>, <link rel="canonical"> */
    if (doc->lxb_doc) {
        size_t            tlen = 0;
        const lxb_char_t *tptr = lxb_html_document_title(doc->lxb_doc, &tlen);
        if (tptr && tlen > 0) {
            webr_str_view_t nt = arena_normalize_ws(&snap->arena, (const char *)tptr, tlen, 512u, NULL);
            snap->title = nt.ptr ? nt.ptr : webr_arena_strdup(&snap->arena, "");
        } else {
            snap->title = webr_arena_strdup(&snap->arena, "");
        }

        lxb_dom_element_t *html_el = lxb_dom_document_element(&doc->lxb_doc->dom_document);
        if (html_el) {
            webr_str_view_t lang = webr_dom_get_attr(html_el, "lang");
            if (lang.ptr && lang.len > 0) {
                webr_str_view_t nl = arena_normalize_ws(&snap->arena, lang.ptr, lang.len, 64u, NULL);
                snap->lang = nl.ptr;
            }
        }

        snap->canonical_url = extract_canonical_url(doc, snap->url, &snap->arena);
    } else {
        snap->title = webr_arena_strdup(&snap->arena, "");
    }

    apir_builder_t b;
    memset(&b, 0, sizeof(b));
    b.doc            = doc;
    b.snap           = snap;
    b.mode           = mode;
    b.max_nodes      = effective.max_nodes;
    b.max_text_chars = effective.max_text_chars;
    webr_sbuf_init(&b.acc_scratch, NULL);

    /* Emit root DOCUMENT node at index 0 (ref "n1") */
    webr_agent_node_t doc_node;
    memset(&doc_node, 0, sizeof(doc_node));
    if (doc->lxb_doc) {
        lxb_dom_node_t *droot = lxb_dom_interface_node(doc->lxb_doc);
        doc_node.source_node  = webr_doc_id_for_lxb(doc, droot);
    }
    doc_node.role = WEBR_ROLE_DOCUMENT;
    if (snap->title && snap->title[0] != '\0') {
        doc_node.name.ptr = snap->title;
        doc_node.name.len = strlen(snap->title);
    }

    uint32_t root_idx = 0;
    if (!builder_push_node(&b, WEBR_INDEX_NONE, &doc_node, &root_idx)) {
        free(b.last_child);
        webr_sbuf_free(&b.acc_scratch);
        snap_free_internal(snap);
        return WEBR_ERR_OOM;
    }

    /* Run Semantic Folding DFS */
    if (doc->lxb_doc) {
        if (scope_node) {
            apir_walk_dom(&b, scope_node, root_idx, true, false);
        } else if (mode == APIR_MODE_READER) {
            lxb_dom_node_t *rroot = find_reader_root(doc);
            if (rroot) {
                if (rroot->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                    lxb_dom_node_tag_id(rroot) != LXB_TAG_BODY) {
                    apir_walk_dom(&b, rroot, root_idx, true, false);
                } else {
                    for (lxb_dom_node_t *ch = rroot->first_child; ch != NULL; ch = ch->next) {
                        apir_walk_dom(&b, ch, root_idx, true, false);
                    }
                }
            }
        } else {
            lxb_html_body_element_t *body  = lxb_html_document_body_element(doc->lxb_doc);
            lxb_dom_node_t          *start = body ? lxb_dom_interface_node(body)
                                                  : lxb_dom_interface_node(doc->lxb_doc);
            for (lxb_dom_node_t *ch = start->first_child; ch != NULL; ch = ch->next) {
                apir_walk_dom(&b, ch, root_idx, true, false);
            }
        }
    }

    free(b.last_child);
    webr_sbuf_free(&b.acc_scratch);

    if (b.oom) {
        snap_free_internal(snap);
        return WEBR_ERR_OOM;
    }

    /* Attach multi-source protocol extractors */
    if (effective.include_forms) {
        snap->forms_json = webr_extract_forms_json(doc, snap, snap->url, &snap->arena);
    }
    if (effective.include_structured_data) {
        snap->structured_json = webr_extract_structured_json(doc, snap->url, &snap->arena);
    }
    if (mode == APIR_MODE_READER) {
        webr_reader_result_t rres;
        if (webr_reader_extract(doc, snap->url, NULL, &snap->arena, &rres) == WEBR_OK) {
            snap->reader_json = webr_reader_to_json(&rres, &snap->arena);
        }
    }

    *out_snap = snap;
    return WEBR_OK;
}

/* ==========================================================================
 * 7. APIR v1 JSON Serializer: webr_apir_serialize_json (RFC-0003 §2.2)
 * ========================================================================== */

webr_status_t webr_apir_serialize_json(const webr_snapshot_t *snap, webr_buf_t *out_json) {
    if (!snap || !out_json) {
        return WEBR_ERR_INVALID_ARG;
    }
    out_json->data = NULL;
    out_json->len  = 0;

    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!jdoc) {
        return WEBR_ERR_OOM;
    }

    yyjson_mut_val *root = yyjson_mut_obj(jdoc);
    yyjson_mut_doc_set_root(jdoc, root);
    yyjson_mut_obj_add_str(jdoc, root, "apir_version", "1.0");

    /* Unchanged delta fast-path */
    if (snap->unchanged) {
        yyjson_mut_obj_add_bool(jdoc, root, "unchanged", true);
        yyjson_mut_obj_add_uint(jdoc, root, "dom_epoch", snap->dom_epoch);

        size_t jlen = 0;
        char  *jstr = yyjson_mut_write(jdoc, 0, &jlen);
        yyjson_mut_doc_free(jdoc);
        if (!jstr) {
            return WEBR_ERR_OOM;
        }
        out_json->data = jstr;
        out_json->len  = jlen;
        return WEBR_OK;
    }

    /* page metadata object */
    yyjson_mut_val *page_obj = yyjson_mut_obj(jdoc);
    yyjson_mut_obj_add_str(jdoc, page_obj, "url", snap->url ? snap->url : "about:blank");
    if (snap->canonical_url && snap->canonical_url[0] != '\0') {
        yyjson_mut_obj_add_str(jdoc, page_obj, "canonical_url", snap->canonical_url);
    }
    yyjson_mut_obj_add_str(jdoc, page_obj, "title", snap->title ? snap->title : "");
    if (snap->lang && snap->lang[0] != '\0') {
        yyjson_mut_obj_add_str(jdoc, page_obj, "lang", snap->lang);
    }
    yyjson_mut_obj_add_sint(jdoc, page_obj, "http_status", (int64_t)snap->http_status);
    yyjson_mut_obj_add_uint(jdoc, page_obj, "tier", (uint64_t)snap->tier);
    yyjson_mut_obj_add_uint(jdoc, page_obj, "dom_epoch", snap->dom_epoch);
    if (snap->focused_ref_id > 0) {
        char fbuf[24];
        (void)snprintf(fbuf, sizeof(fbuf), "n%u", snap->focused_ref_id);
        yyjson_mut_obj_add_strcpy(jdoc, page_obj, "focused_ref", fbuf);
    }
    yyjson_mut_obj_add_str(jdoc, page_obj, "content_origin", "untrusted_web");
    yyjson_mut_obj_add_val(jdoc, root, "page", page_obj);

    /* Feed snapshot (RSS / Atom / Sitemap) */
    if (snap->is_feed) {
        if (snap->feed_json) {
            yyjson_mut_val *raw_feed = yyjson_mut_raw(jdoc, snap->feed_json);
            if (raw_feed) {
                yyjson_mut_obj_add_val(jdoc, root, "feed", raw_feed);
            }
        }
        yyjson_mut_val *diag = yyjson_mut_obj(jdoc);
        yyjson_mut_obj_add_bool(jdoc, diag, "truncated", snap->truncated);
        yyjson_mut_obj_add_uint(jdoc, diag, "omitted_nodes", (uint64_t)snap->omitted_nodes);
        yyjson_mut_obj_add_val(jdoc, diag, "js_errors", yyjson_mut_arr(jdoc));
        yyjson_mut_obj_add_val(jdoc, diag, "missing_api_hits", yyjson_mut_obj(jdoc));
        yyjson_mut_obj_add_null(jdoc, diag, "escalation");
        yyjson_mut_obj_add_val(jdoc, root, "diagnostics", diag);

        size_t jlen = 0;
        char  *jstr = yyjson_mut_write(jdoc, 0, &jlen);
        yyjson_mut_doc_free(jdoc);
        if (!jstr) {
            return WEBR_ERR_OOM;
        }
        out_json->data = jstr;
        out_json->len  = jlen;
        return WEBR_OK;
    }

    /* nodes array */
    yyjson_mut_val *nodes_arr = yyjson_mut_arr(jdoc);
    char            ref_buf[24];
    for (size_t i = 0; i < snap->node_count; i++) {
        const webr_agent_node_t *n    = &snap->nodes[i];
        yyjson_mut_val          *nobj = yyjson_mut_obj(jdoc);

        (void)snprintf(ref_buf, sizeof(ref_buf), "n%u", n->ref_id);
        yyjson_mut_obj_add_strcpy(jdoc, nobj, "ref", ref_buf);
        yyjson_mut_obj_add_str(jdoc, nobj, "role", webr_role_to_str(n->role));

        if (n->role == WEBR_ROLE_HEADING && n->heading_level > 0) {
            yyjson_mut_obj_add_uint(jdoc, nobj, "level", (uint64_t)n->heading_level);
        }
        if (n->name.ptr && n->name.len > 0) {
            yyjson_mut_obj_add_strn(jdoc, nobj, "name", n->name.ptr, n->name.len);
        }
        if (n->is_password || n->role == WEBR_ROLE_PASSWORD) {
            yyjson_mut_obj_add_bool(jdoc, nobj, "masked", true);
        } else if (n->value.ptr && n->value.len > 0) {
            const char *field = (n->role == WEBR_ROLE_LINK) ? "href" : "value";
            yyjson_mut_obj_add_strn(jdoc, nobj, field, n->value.ptr, n->value.len);
        }
        if (n->text.ptr && n->text.len > 0) {
            yyjson_mut_obj_add_strn(jdoc, nobj, "text", n->text.ptr, n->text.len);
        }

        if (n->actions != WEBR_ACT_NONE) {
            yyjson_mut_val *acts = yyjson_mut_arr(jdoc);
            if (n->actions & WEBR_ACT_CLICK)  { yyjson_mut_arr_add_str(jdoc, acts, "click"); }
            if (n->actions & WEBR_ACT_FILL)   { yyjson_mut_arr_add_str(jdoc, acts, "fill"); }
            if (n->actions & WEBR_ACT_SELECT) { yyjson_mut_arr_add_str(jdoc, acts, "select"); }
            if (n->actions & WEBR_ACT_CHECK)  { yyjson_mut_arr_add_str(jdoc, acts, "check"); }
            if (n->actions & WEBR_ACT_SUBMIT) { yyjson_mut_arr_add_str(jdoc, acts, "submit"); }
            if (n->actions & WEBR_ACT_FOCUS)  { yyjson_mut_arr_add_str(jdoc, acts, "focus"); }
            if (n->actions & WEBR_ACT_EXPAND) { yyjson_mut_arr_add_str(jdoc, acts, "expand"); }
            yyjson_mut_obj_add_val(jdoc, nobj, "actions", acts);
        }

        if (n->states != WEBR_STATE_NONE) {
            yyjson_mut_val *sts = yyjson_mut_arr(jdoc);
            if (n->states & WEBR_STATE_DISABLED)  { yyjson_mut_arr_add_str(jdoc, sts, "disabled"); }
            if (n->states & WEBR_STATE_READONLY)  { yyjson_mut_arr_add_str(jdoc, sts, "readonly"); }
            if (n->states & WEBR_STATE_REQUIRED)  { yyjson_mut_arr_add_str(jdoc, sts, "required"); }
            if (n->states & WEBR_STATE_CHECKED)   { yyjson_mut_arr_add_str(jdoc, sts, "checked"); }
            if (n->states & WEBR_STATE_SELECTED)  { yyjson_mut_arr_add_str(jdoc, sts, "selected"); }
            if (n->states & WEBR_STATE_EXPANDED)  { yyjson_mut_arr_add_str(jdoc, sts, "expanded"); }
            if (n->states & WEBR_STATE_FOCUSED)   { yyjson_mut_arr_add_str(jdoc, sts, "focused"); }
            if (n->states & WEBR_STATE_INVALID)   { yyjson_mut_arr_add_str(jdoc, sts, "invalid"); }
            if (n->states & WEBR_STATE_UNTRUSTED) { yyjson_mut_arr_add_str(jdoc, sts, "untrusted"); }
            yyjson_mut_obj_add_val(jdoc, nobj, "states", sts);
        }

        if (n->first_child != WEBR_INDEX_NONE) {
            yyjson_mut_val *ch_arr = yyjson_mut_arr(jdoc);
            uint32_t        cidx   = n->first_child;
            while (cidx != WEBR_INDEX_NONE && cidx < snap->node_count) {
                (void)snprintf(ref_buf, sizeof(ref_buf), "n%u", snap->nodes[cidx].ref_id);
                yyjson_mut_arr_add_strcpy(jdoc, ch_arr, ref_buf);
                cidx = snap->nodes[cidx].next_sibling;
            }
            yyjson_mut_obj_add_val(jdoc, nobj, "children", ch_arr);
        }

        yyjson_mut_arr_add_val(nodes_arr, nobj);
    }
    yyjson_mut_obj_add_val(jdoc, root, "nodes", nodes_arr);

    /* Optional extracted sections */
    if (snap->forms_json) {
        yyjson_mut_val *raw_forms = yyjson_mut_raw(jdoc, snap->forms_json);
        if (raw_forms) {
            yyjson_mut_obj_add_val(jdoc, root, "forms", raw_forms);
        }
    }
    if (snap->tools_json) {
        yyjson_mut_val *raw_tools = yyjson_mut_raw(jdoc, snap->tools_json);
        if (raw_tools) {
            yyjson_mut_obj_add_val(jdoc, root, "tools", raw_tools);
        }
    }
    if (snap->structured_json) {
        yyjson_mut_val *raw_sd = yyjson_mut_raw(jdoc, snap->structured_json);
        if (raw_sd) {
            yyjson_mut_obj_add_val(jdoc, root, "structured_data", raw_sd);
        }
    }
    if (snap->reader_json) {
        yyjson_mut_val *raw_rd = yyjson_mut_raw(jdoc, snap->reader_json);
        if (raw_rd) {
            yyjson_mut_obj_add_val(jdoc, root, "reader", raw_rd);
        }
    }

    /* diagnostics */
    yyjson_mut_val *diag = yyjson_mut_obj(jdoc);
    yyjson_mut_obj_add_bool(jdoc, diag, "truncated", snap->truncated);
    yyjson_mut_obj_add_uint(jdoc, diag, "omitted_nodes", (uint64_t)snap->omitted_nodes);
    if (snap->encoding_fallback) {
        yyjson_mut_obj_add_bool(jdoc, diag, "encoding_fallback", true);
    }
    yyjson_mut_obj_add_val(jdoc, diag, "js_errors", yyjson_mut_arr(jdoc));
    yyjson_mut_obj_add_val(jdoc, diag, "missing_api_hits", yyjson_mut_obj(jdoc));
    yyjson_mut_obj_add_null(jdoc, diag, "escalation");
    yyjson_mut_obj_add_val(jdoc, root, "diagnostics", diag);

    size_t jlen = 0;
    char  *jstr = yyjson_mut_write(jdoc, 0, &jlen);
    yyjson_mut_doc_free(jdoc);
    if (!jstr) {
        return WEBR_ERR_OOM;
    }

    out_json->data = jstr;
    out_json->len  = jlen;
    return WEBR_OK;
}
