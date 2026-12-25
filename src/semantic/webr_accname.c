#include "semantic/webr_semantic.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * WebR Simplified AccName 1.2 & Role Conversions (RFC-0003 §2.1, §3.2)
 * ========================================================================== */

#define WEBR_ACCNAME_MAX_DEPTH 8u
#define WEBR_ACCNAME_MAX_BYTES 256u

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

static bool str_view_eq(webr_str_view_t a, const char *b, size_t b_len) {
    if (a.len != b_len) {
        return false;
    }
    if (b_len == 0) {
        return true;
    }
    if (!a.ptr || !b) {
        return false;
    }
    return memcmp(a.ptr, b, b_len) == 0;
}

/* ==========================================================================
 * 1. APIR Role String Conversions
 * ========================================================================== */

const char *webr_role_to_str(webr_role_t role) {
    switch (role) {
        case WEBR_ROLE_DOCUMENT:            return "document";
        case WEBR_ROLE_MAIN:                return "main";
        case WEBR_ROLE_NAVIGATION:          return "navigation";
        case WEBR_ROLE_BANNER:              return "banner";
        case WEBR_ROLE_CONTENTINFO:         return "contentinfo";
        case WEBR_ROLE_REGION:              return "region";
        case WEBR_ROLE_SEARCH:              return "search";
        case WEBR_ROLE_FORM:                return "form";
        case WEBR_ROLE_DIALOG:              return "dialog";
        case WEBR_ROLE_ALERT:               return "alert";
        case WEBR_ROLE_HEADING:             return "heading";
        case WEBR_ROLE_PARAGRAPH:           return "paragraph";
        case WEBR_ROLE_TEXT:                return "text";
        case WEBR_ROLE_LIST:                return "list";
        case WEBR_ROLE_LISTITEM:            return "listitem";
        case WEBR_ROLE_TABLE:               return "table";
        case WEBR_ROLE_ROW:                 return "row";
        case WEBR_ROLE_CELL:                return "cell";
        case WEBR_ROLE_COLUMNHEADER:        return "columnheader";
        case WEBR_ROLE_LINK:                return "link";
        case WEBR_ROLE_BUTTON:              return "button";
        case WEBR_ROLE_TEXTBOX:             return "textbox";
        case WEBR_ROLE_SEARCHBOX:           return "searchbox";
        case WEBR_ROLE_PASSWORD:            return "password";
        case WEBR_ROLE_CHECKBOX:            return "checkbox";
        case WEBR_ROLE_RADIO:               return "radio";
        case WEBR_ROLE_COMBOBOX:            return "combobox";
        case WEBR_ROLE_OPTION:              return "option";
        case WEBR_ROLE_TAB:                 return "tab";
        case WEBR_ROLE_TABPANEL:            return "tabpanel";
        case WEBR_ROLE_MENU:                return "menu";
        case WEBR_ROLE_MENUITEM:            return "menuitem";
        case WEBR_ROLE_IMG:                 return "img";
        case WEBR_ROLE_GENERIC_INTERACTIVE: return "generic_interactive";
        default:                            return "generic";
    }
}

typedef struct role_entry {
    const char *name;
    webr_role_t role;
} role_entry_t;

static const role_entry_t k_role_table[] = {
    { "document",            WEBR_ROLE_DOCUMENT },
    { "main",                WEBR_ROLE_MAIN },
    { "navigation",          WEBR_ROLE_NAVIGATION },
    { "banner",              WEBR_ROLE_BANNER },
    { "contentinfo",         WEBR_ROLE_CONTENTINFO },
    { "region",              WEBR_ROLE_REGION },
    { "article",             WEBR_ROLE_REGION },
    { "complementary",       WEBR_ROLE_REGION },
    { "search",              WEBR_ROLE_SEARCH },
    { "form",                WEBR_ROLE_FORM },
    { "dialog",              WEBR_ROLE_DIALOG },
    { "alertdialog",         WEBR_ROLE_DIALOG },
    { "alert",               WEBR_ROLE_ALERT },
    { "status",              WEBR_ROLE_ALERT },
    { "heading",             WEBR_ROLE_HEADING },
    { "paragraph",           WEBR_ROLE_PARAGRAPH },
    { "text",                WEBR_ROLE_TEXT },
    { "list",                WEBR_ROLE_LIST },
    { "listitem",            WEBR_ROLE_LISTITEM },
    { "table",               WEBR_ROLE_TABLE },
    { "grid",                WEBR_ROLE_TABLE },
    { "treegrid",            WEBR_ROLE_TABLE },
    { "row",                 WEBR_ROLE_ROW },
    { "cell",                WEBR_ROLE_CELL },
    { "gridcell",            WEBR_ROLE_CELL },
    { "columnheader",        WEBR_ROLE_COLUMNHEADER },
    { "rowheader",           WEBR_ROLE_COLUMNHEADER },
    { "link",                WEBR_ROLE_LINK },
    { "button",              WEBR_ROLE_BUTTON },
    { "textbox",             WEBR_ROLE_TEXTBOX },
    { "searchbox",           WEBR_ROLE_SEARCHBOX },
    { "password",            WEBR_ROLE_PASSWORD },
    { "checkbox",            WEBR_ROLE_CHECKBOX },
    { "switch",              WEBR_ROLE_CHECKBOX },
    { "radio",               WEBR_ROLE_RADIO },
    { "combobox",            WEBR_ROLE_COMBOBOX },
    { "listbox",             WEBR_ROLE_COMBOBOX },
    { "option",              WEBR_ROLE_OPTION },
    { "tab",                 WEBR_ROLE_TAB },
    { "tabpanel",            WEBR_ROLE_TABPANEL },
    { "menu",                WEBR_ROLE_MENU },
    { "menubar",             WEBR_ROLE_MENU },
    { "menuitem",            WEBR_ROLE_MENUITEM },
    { "menuitemcheckbox",    WEBR_ROLE_MENUITEM },
    { "menuitemradio",       WEBR_ROLE_MENUITEM },
    { "img",                 WEBR_ROLE_IMG },
    { "image",               WEBR_ROLE_IMG },
    { "generic_interactive", WEBR_ROLE_GENERIC_INTERACTIVE }
};

bool webr_role_from_str(const char *s, size_t len, webr_role_t *out_role) {
    if (!s || len == 0) {
        return false;
    }

    size_t start = 0;
    size_t end   = len;
    while (start < end && is_ascii_ws((unsigned char)s[start])) {
        start++;
    }
    while (end > start && is_ascii_ws((unsigned char)s[end - 1u])) {
        end--;
    }
    size_t trimmed_len = end - start;
    if (trimmed_len == 0) {
        return false;
    }

    const char *trimmed = s + start;
    size_t      count   = sizeof(k_role_table) / sizeof(k_role_table[0]);
    for (size_t i = 0; i < count; i++) {
        if (ascii_ieq(trimmed, trimmed_len, k_role_table[i].name)) {
            if (out_role) {
                *out_role = k_role_table[i].role;
            }
            return true;
        }
    }
    return false;
}

/* ==========================================================================
 * 2. UTF-8 Safe Normalization & Capping Helpers
 * ========================================================================== */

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

/* Collapses whitespace runs to single ASCII space; preserves a single trailing
 * space so adjacent inline nodes (e.g. "Submit <span>Order</span>") keep word
 * boundaries. Caller trims trailing space once at the end via sbuf_trim_and_cap. */
static bool append_collapsed_ws(webr_sbuf_t *dst, const char *src, size_t len, size_t max_bytes) {
    if (!dst || !src || len == 0 || max_bytes == 0) {
        return false;
    }

    size_t before = dst->len;
    bool   in_ws  = (dst->len == 0) || (dst->data && dst->data[dst->len - 1u] == ' ');

    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)src[i];
        if (is_ascii_ws(c)) {
            if (!in_ws) {
                if (dst->len >= max_bytes) {
                    break;
                }
                if (!webr_sbuf_append_char(dst, ' ')) {
                    return false;
                }
                in_ws = true;
            }
        } else {
            if (dst->len >= max_bytes) {
                break;
            }
            if (!webr_sbuf_append_char(dst, (char)c)) {
                return false;
            }
            in_ws = false;
        }
    }

    return dst->len > before;
}

static bool append_normalized_ws(webr_sbuf_t *dst, const char *src, size_t len, size_t max_bytes) {
    if (!dst || !src || len == 0 || max_bytes == 0) {
        return false;
    }

    size_t before = dst->len;
    (void)append_collapsed_ws(dst, src, len, max_bytes);

    /* Trim trailing whitespace and clamp cleanly on UTF-8 boundary */
    if (dst->data && dst->len > 0) {
        size_t clamped = utf8_clamp_len(dst->data, dst->len, max_bytes);
        while (clamped > 0 && is_ascii_ws((unsigned char)dst->data[clamped - 1u])) {
            clamped--;
        }
        dst->len           = clamped;
        dst->data[clamped] = '\0';
    }
    return dst->len > before;
}

static void sbuf_trim_and_cap(webr_sbuf_t *sb, size_t max_bytes) {
    if (!sb || !sb->data || sb->len == 0) {
        return;
    }
    size_t n = utf8_clamp_len(sb->data, sb->len, max_bytes);
    while (n > 0 && is_ascii_ws((unsigned char)sb->data[n - 1u])) {
        n--;
    }
    sb->len       = n;
    sb->data[n]   = '\0';
}

/* ==========================================================================
 * 3. DOM Lookup & Tag Classification Helpers
 * ========================================================================== */

static bool is_skip_content_tag(lxb_tag_id_t tag) {
    return tag == LXB_TAG_SCRIPT || tag == LXB_TAG_STYLE ||
           tag == LXB_TAG_NOSCRIPT || tag == LXB_TAG_TEMPLATE;
}

static bool is_block_separator_tag(lxb_tag_id_t tag) {
    switch (tag) {
        case LXB_TAG_DIV:
        case LXB_TAG_P:
        case LXB_TAG_BR:
        case LXB_TAG_LI:
        case LXB_TAG_TR:
        case LXB_TAG_TD:
        case LXB_TAG_TH:
        case LXB_TAG_H1:
        case LXB_TAG_H2:
        case LXB_TAG_H3:
        case LXB_TAG_H4:
        case LXB_TAG_H5:
        case LXB_TAG_H6:
        case LXB_TAG_SECTION:
        case LXB_TAG_ARTICLE:
        case LXB_TAG_HEADER:
        case LXB_TAG_FOOTER:
        case LXB_TAG_BLOCKQUOTE:
            return true;
        default:
            return false;
    }
}

static bool is_labelable_control(lxb_tag_id_t tag, const lxb_dom_element_t *el) {
    switch (tag) {
        case LXB_TAG_TEXTAREA:
        case LXB_TAG_SELECT:
        case LXB_TAG_BUTTON:
        case LXB_TAG_METER:
        case LXB_TAG_OUTPUT:
        case LXB_TAG_PROGRESS:
            return true;
        case LXB_TAG_INPUT: {
            webr_str_view_t t = webr_dom_get_attr(el, "type");
            if (t.ptr && ascii_ieq(t.ptr, t.len, "hidden")) {
                return false;
            }
            return true;
        }
        default:
            return false;
    }
}

static bool is_form_control_for_label_skip(lxb_tag_id_t tag) {
    return tag == LXB_TAG_INPUT || tag == LXB_TAG_SELECT ||
           tag == LXB_TAG_TEXTAREA || tag == LXB_TAG_BUTTON;
}

static bool supports_name_from_content(webr_document_t *doc, lxb_dom_element_t *el, webr_node_slot_t *slot) {
    lxb_tag_id_t tag = lxb_dom_node_tag_id(lxb_dom_interface_node(el));
    switch (tag) {
        case LXB_TAG_BUTTON:
        case LXB_TAG_A:
        case LXB_TAG_H1:
        case LXB_TAG_H2:
        case LXB_TAG_H3:
        case LXB_TAG_H4:
        case LXB_TAG_H5:
        case LXB_TAG_H6:
        case LXB_TAG_OPTION:
        case LXB_TAG_TH:
        case LXB_TAG_TD:
        case LXB_TAG_SUMMARY:
        case LXB_TAG_LABEL:
        case LXB_TAG_LEGEND:
        case LXB_TAG_CAPTION:
            return true;
        default:
            break;
    }

    webr_str_view_t role_attr = webr_dom_get_attr(el, "role");
    if (role_attr.ptr && role_attr.len > 0) {
        webr_role_t r = WEBR_ROLE_DOCUMENT;
        if (webr_role_from_str(role_attr.ptr, role_attr.len, &r)) {
            switch (r) {
                case WEBR_ROLE_TAB:
                case WEBR_ROLE_MENUITEM:
                case WEBR_ROLE_BUTTON:
                case WEBR_ROLE_LINK:
                case WEBR_ROLE_OPTION:
                case WEBR_ROLE_HEADING:
                case WEBR_ROLE_CHECKBOX:
                case WEBR_ROLE_RADIO:
                case WEBR_ROLE_CELL:
                case WEBR_ROLE_COLUMNHEADER:
                case WEBR_ROLE_GENERIC_INTERACTIVE:
                    return true;
                default:
                    break;
            }
        }
    }

    /* Interactive generic containers (onclick, tabindex >= 0, cursor: pointer) */
    if (slot && (slot->flags & WEBR_NF_HAS_CLICK_LISTENER)) {
        return true;
    }
    if (webr_dom_has_attr(el, "onclick")) {
        return true;
    }
    webr_str_view_t ti = webr_dom_get_attr(el, "tabindex");
    if (ti.ptr && ti.len > 0) {
        char   tmp[32];
        size_t copy_len = (ti.len < sizeof(tmp) - 1u) ? ti.len : (sizeof(tmp) - 1u);
        memcpy(tmp, ti.ptr, copy_len);
        tmp[copy_len] = '\0';
        char *endp    = NULL;
        long  val     = strtol(tmp, &endp, 10);
        if (endp != tmp && val >= 0) {
            return true;
        }
    }
    if (slot && webr_style_is_cursor_pointer(doc, slot)) {
        return true;
    }

    return false;
}

static lxb_dom_element_t *find_element_by_id(lxb_html_document_t *lxb_doc, const char *id_ptr, size_t id_len) {
    if (!lxb_doc || !id_ptr || id_len == 0) {
        return NULL;
    }
    lxb_dom_node_t *cur = lxb_dom_interface_node(lxb_doc);
    while (cur) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_tag_id_t tag = lxb_dom_node_tag_id(cur);
            if (tag == LXB_TAG_TEMPLATE) {
                /* Skip inert template contents when resolving document IDs */
                while (cur && !cur->next) {
                    cur = cur->parent;
                }
                if (cur) {
                    cur = cur->next;
                }
                continue;
            }
            lxb_dom_element_t *el = lxb_dom_interface_element(cur);
            webr_str_view_t    id = webr_dom_get_attr(el, "id");
            if (str_view_eq(id, id_ptr, id_len)) {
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

/* ==========================================================================
 * 4. Subtree Text Collection (Visibility-Aware & Cycle-Guarded)
 * ========================================================================== */

typedef struct acc_ctx {
    webr_document_t *doc;
    lxb_dom_node_t  *visited[WEBR_ACCNAME_MAX_DEPTH + 1u];
    uint32_t         depth;
} acc_ctx_t;

static bool acc_is_visited(const acc_ctx_t *ctx, const lxb_dom_node_t *node) {
    for (uint32_t i = 0; i < ctx->depth; i++) {
        if (ctx->visited[i] == node) {
            return true;
        }
    }
    return false;
}

static void append_space_sep(webr_sbuf_t *out) {
    if (out->len > 0 && out->len < WEBR_ACCNAME_MAX_BYTES &&
        out->data && out->data[out->len - 1u] != ' ') {
        (void)webr_sbuf_append_char(out, ' ');
    }
}

static void collect_subtree_text(acc_ctx_t *ctx, lxb_dom_node_t *root,
                                 bool include_hidden,
                                 const lxb_dom_node_t *exclude_node,
                                 bool skip_embedded_controls,
                                 bool parent_visible,
                                 webr_sbuf_t *out) {
    if (!root || !out || out->len >= WEBR_ACCNAME_MAX_BYTES) {
        return;
    }

    for (lxb_dom_node_t *child = root->first_child; child != NULL; child = child->next) {
        if (out->len >= WEBR_ACCNAME_MAX_BYTES) {
            break;
        }
        if (child == exclude_node) {
            continue;
        }

        if (child->type == LXB_DOM_NODE_TYPE_TEXT) {
            if (!include_hidden && !parent_visible) {
                continue;
            }
            lxb_dom_character_data_t *ch = lxb_dom_interface_character_data(child);
            if (ch->data.data && ch->data.length > 0) {
                (void)append_collapsed_ws(out, (const char *)ch->data.data,
                                          ch->data.length, WEBR_ACCNAME_MAX_BYTES);
            }
            continue;
        }

        if (child->type != LXB_DOM_NODE_TYPE_ELEMENT) {
            continue;
        }

        lxb_tag_id_t tag = lxb_dom_node_tag_id(child);
        if (is_skip_content_tag(tag)) {
            continue;
        }

        lxb_dom_element_t *el   = lxb_dom_interface_element(child);
        webr_node_slot_t  *slot = webr_doc_slot_for_lxb(ctx->doc, child);

        if (!include_hidden && slot && webr_style_is_subtree_pruned(ctx->doc, slot)) {
            continue;
        }

        bool child_vis = include_hidden ? true : (slot ? webr_style_is_visible(ctx->doc, slot) : true);

        if (skip_embedded_controls && is_form_control_for_label_skip(tag)) {
            /* When computing text for a wrapping <label>, skip embedded form controls */
            continue;
        }

        if (tag == LXB_TAG_BR) {
            if (child_vis) {
                append_space_sep(out);
            }
            continue;
        }

        bool is_block = is_block_separator_tag(tag);
        if (is_block && child_vis) {
            append_space_sep(out);
        }

        if (child_vis) {
            if (tag == LXB_TAG_IMG) {
                webr_str_view_t alt = webr_dom_get_attr(el, "aria-label");
                if (!alt.ptr || alt.len == 0) {
                    alt = webr_dom_get_attr(el, "alt");
                }
                if (alt.ptr && alt.len > 0) {
                    append_space_sep(out);
                    (void)append_normalized_ws(out, alt.ptr, alt.len, WEBR_ACCNAME_MAX_BYTES);
                }
                continue;
            }

            if (tag == LXB_TAG_SVG) {
                webr_str_view_t svg_lbl = webr_dom_get_attr(el, "aria-label");
                if (svg_lbl.ptr && svg_lbl.len > 0) {
                    append_space_sep(out);
                    (void)append_normalized_ws(out, svg_lbl.ptr, svg_lbl.len, WEBR_ACCNAME_MAX_BYTES);
                    continue;
                }
                /* Check direct <title> child inside <svg> */
                for (lxb_dom_node_t *sc = child->first_child; sc != NULL; sc = sc->next) {
                    if (sc->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                        lxb_dom_node_tag_id(sc) == LXB_TAG_TITLE) {
                        append_space_sep(out);
                        collect_subtree_text(ctx, sc, true, NULL, false, true, out);
                        break;
                    }
                }
                continue;
            }

            webr_str_view_t child_aria = webr_dom_get_attr(el, "aria-label");
            if (child_aria.ptr && child_aria.len > 0) {
                append_space_sep(out);
                (void)append_normalized_ws(out, child_aria.ptr, child_aria.len, WEBR_ACCNAME_MAX_BYTES);
                continue;
            }
        }

        /* Even if visibility:hidden (child_vis == false), recurse so visible descendants are picked up */
        collect_subtree_text(ctx, child, include_hidden, exclude_node,
                             skip_embedded_controls, child_vis, out);

        if (is_block && child_vis) {
            append_space_sep(out);
        }
    }
}

static bool accname_compute_inner(acc_ctx_t *ctx, lxb_dom_node_t *node,
                                  bool in_labelledby, webr_sbuf_t *out) {
    if (!ctx || !ctx->doc || !node || !out) {
        return false;
    }
    if (ctx->depth >= WEBR_ACCNAME_MAX_DEPTH || acc_is_visited(ctx, node)) {
        return false;
    }
    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT) {
        return false;
    }

    ctx->visited[ctx->depth++] = node;

    lxb_dom_element_t *el   = lxb_dom_interface_element(node);
    lxb_tag_id_t       tag  = lxb_dom_node_tag_id(node);
    webr_node_slot_t  *slot = webr_doc_slot_for_lxb(ctx->doc, node);

    /* ----------------------------------------------------------------------
     * Step 1: aria-labelledby (space-separated element IDs; resolves even if
     * referenced elements are display:none / [hidden])
     * ---------------------------------------------------------------------- */
    if (!in_labelledby) {
        webr_str_view_t lb = webr_dom_get_attr(el, "aria-labelledby");
        if (lb.ptr && lb.len > 0 && ctx->doc->lxb_doc) {
            webr_sbuf_t tmp;
            webr_sbuf_init(&tmp, NULL);

            size_t pos = 0;
            while (pos < lb.len && tmp.len < WEBR_ACCNAME_MAX_BYTES) {
                while (pos < lb.len && is_ascii_ws((unsigned char)lb.ptr[pos])) {
                    pos++;
                }
                size_t tok_start = pos;
                while (pos < lb.len && !is_ascii_ws((unsigned char)lb.ptr[pos])) {
                    pos++;
                }
                size_t tok_len = pos - tok_start;
                if (tok_len == 0) {
                    continue;
                }

                lxb_dom_element_t *ref_el = find_element_by_id(ctx->doc->lxb_doc,
                                                               lb.ptr + tok_start, tok_len);
                if (!ref_el) {
                    continue;
                }
                lxb_dom_node_t *ref_node = lxb_dom_interface_node(ref_el);
                if (acc_is_visited(ctx, ref_node)) {
                    continue;
                }

                webr_sbuf_t part;
                webr_sbuf_init(&part, NULL);

                /* Referenced element: aria-label first, else full subtree text (even if hidden) */
                webr_str_view_t ref_al = webr_dom_get_attr(ref_el, "aria-label");
                if (ref_al.ptr && ref_al.len > 0) {
                    (void)append_normalized_ws(&part, ref_al.ptr, ref_al.len, WEBR_ACCNAME_MAX_BYTES);
                } else {
                    if (ctx->depth < WEBR_ACCNAME_MAX_DEPTH) {
                        ctx->visited[ctx->depth++] = ref_node;
                        collect_subtree_text(ctx, ref_node, true, NULL, false, true, &part);
                        ctx->depth--;
                    }
                    sbuf_trim_and_cap(&part, WEBR_ACCNAME_MAX_BYTES);
                }

                if (part.len > 0) {
                    append_space_sep(&tmp);
                    (void)append_normalized_ws(&tmp, part.data, part.len, WEBR_ACCNAME_MAX_BYTES);
                }
                webr_sbuf_free(&part);
            }

            sbuf_trim_and_cap(&tmp, WEBR_ACCNAME_MAX_BYTES);
            if (tmp.len > 0) {
                (void)webr_sbuf_append(out, tmp.data, tmp.len);
                webr_sbuf_free(&tmp);
                ctx->depth--;
                return true;
            }
            webr_sbuf_free(&tmp);
        }
    }

    /* ----------------------------------------------------------------------
     * Step 2: aria-label
     * ---------------------------------------------------------------------- */
    webr_str_view_t aria_label = webr_dom_get_attr(el, "aria-label");
    if (aria_label.ptr && aria_label.len > 0) {
        if (append_normalized_ws(out, aria_label.ptr, aria_label.len, WEBR_ACCNAME_MAX_BYTES)) {
            ctx->depth--;
            return true;
        }
    }

    /* ----------------------------------------------------------------------
     * Step 3: Native label associations
     *   - <label for="id"> or wrapping ancestor <label> for form controls
     *   - <input type="submit|button|reset"> value attribute
     *   - <img> / <area> / <input type="image"> alt attribute
     *   - <fieldset> first <legend>
     *   - <table> first <caption>
     *   - <svg> first <title>
     * ---------------------------------------------------------------------- */
    if (is_labelable_control(tag, el) && ctx->doc->lxb_doc) {
        webr_sbuf_t lbl_buf;
        webr_sbuf_init(&lbl_buf, NULL);

        /* 3a. <label for="id"> */
        webr_str_view_t my_id = webr_dom_get_attr(el, "id");
        if (my_id.ptr && my_id.len > 0) {
            lxb_dom_node_t *cur = lxb_dom_interface_node(ctx->doc->lxb_doc);
            while (cur && lbl_buf.len < WEBR_ACCNAME_MAX_BYTES) {
                if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
                    lxb_tag_id_t ctag = lxb_dom_node_tag_id(cur);
                    if (ctag == LXB_TAG_TEMPLATE) {
                        while (cur && !cur->next) {
                            cur = cur->parent;
                        }
                        if (cur) {
                            cur = cur->next;
                        }
                        continue;
                    }
                    if (ctag == LXB_TAG_LABEL) {
                        lxb_dom_element_t *lel  = lxb_dom_interface_element(cur);
                        webr_str_view_t    forv = webr_dom_get_attr(lel, "for");
                        if (str_view_eq(forv, my_id.ptr, my_id.len)) {
                            webr_node_slot_t *lslot = webr_doc_slot_for_lxb(ctx->doc, cur);
                            if (!lslot || !webr_style_is_subtree_pruned(ctx->doc, lslot)) {
                                webr_sbuf_t one;
                                webr_sbuf_init(&one, NULL);
                                bool lvis = lslot ? webr_style_is_visible(ctx->doc, lslot) : true;
                                collect_subtree_text(ctx, cur, false, node, true, lvis, &one);
                                sbuf_trim_and_cap(&one, WEBR_ACCNAME_MAX_BYTES);
                                if (one.len > 0) {
                                    append_space_sep(&lbl_buf);
                                    (void)append_normalized_ws(&lbl_buf, one.data, one.len,
                                                               WEBR_ACCNAME_MAX_BYTES);
                                }
                                webr_sbuf_free(&one);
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

        /* 3b. Wrapping ancestor <label> (if no <label for="id"> matched) */
        if (lbl_buf.len == 0) {
            for (lxb_dom_node_t *anc = node->parent; anc != NULL; anc = anc->parent) {
                if (anc->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                    lxb_dom_node_tag_id(anc) == LXB_TAG_LABEL) {
                    lxb_dom_element_t *lel  = lxb_dom_interface_element(anc);
                    webr_str_view_t    forv = webr_dom_get_attr(lel, "for");
                    /* If <label> specifies for="other_id", it does not label this control */
                    if (forv.ptr && forv.len > 0 && !str_view_eq(forv, my_id.ptr, my_id.len)) {
                        break;
                    }
                    webr_node_slot_t *lslot = webr_doc_slot_for_lxb(ctx->doc, anc);
                    bool              lvis  = lslot ? webr_style_is_visible(ctx->doc, lslot) : true;
                    collect_subtree_text(ctx, anc, false, node, true, lvis, &lbl_buf);
                    sbuf_trim_and_cap(&lbl_buf, WEBR_ACCNAME_MAX_BYTES);
                    break;
                }
            }
        }

        sbuf_trim_and_cap(&lbl_buf, WEBR_ACCNAME_MAX_BYTES);
        if (lbl_buf.len > 0) {
            (void)webr_sbuf_append(out, lbl_buf.data, lbl_buf.len);
            webr_sbuf_free(&lbl_buf);
            ctx->depth--;
            return true;
        }
        webr_sbuf_free(&lbl_buf);
    }

    /* Native input button value / image alt */
    if (tag == LXB_TAG_INPUT) {
        webr_str_view_t itype = webr_dom_get_attr(el, "type");
        if (itype.ptr && ascii_ieq(itype.ptr, itype.len, "image")) {
            webr_str_view_t alt = webr_dom_get_attr(el, "alt");
            if (alt.ptr && alt.len > 0 &&
                append_normalized_ws(out, alt.ptr, alt.len, WEBR_ACCNAME_MAX_BYTES)) {
                ctx->depth--;
                return true;
            }
        } else if (itype.ptr && (ascii_ieq(itype.ptr, itype.len, "submit") ||
                                 ascii_ieq(itype.ptr, itype.len, "button") ||
                                 ascii_ieq(itype.ptr, itype.len, "reset"))) {
            webr_str_view_t val = webr_dom_get_attr(el, "value");
            if (val.ptr && val.len > 0 &&
                append_normalized_ws(out, val.ptr, val.len, WEBR_ACCNAME_MAX_BYTES)) {
                ctx->depth--;
                return true;
            }
        }
    }

    if (tag == LXB_TAG_IMG || tag == LXB_TAG_AREA) {
        webr_str_view_t alt = webr_dom_get_attr(el, "alt");
        if (alt.ptr && alt.len > 0 &&
            append_normalized_ws(out, alt.ptr, alt.len, WEBR_ACCNAME_MAX_BYTES)) {
            ctx->depth--;
            return true;
        }
    }

    if (tag == LXB_TAG_FIELDSET) {
        for (lxb_dom_node_t *ch = node->first_child; ch != NULL; ch = ch->next) {
            if (ch->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                lxb_dom_node_tag_id(ch) == LXB_TAG_LEGEND) {
                webr_node_slot_t *lslot = webr_doc_slot_for_lxb(ctx->doc, ch);
                if (!lslot || !webr_style_is_subtree_pruned(ctx->doc, lslot)) {
                    bool lvis = lslot ? webr_style_is_visible(ctx->doc, lslot) : true;
                    collect_subtree_text(ctx, ch, false, NULL, false, lvis, out);
                    sbuf_trim_and_cap(out, WEBR_ACCNAME_MAX_BYTES);
                    if (out->len > 0) {
                        ctx->depth--;
                        return true;
                    }
                }
                break;
            }
        }
    }

    if (tag == LXB_TAG_TABLE) {
        for (lxb_dom_node_t *ch = node->first_child; ch != NULL; ch = ch->next) {
            if (ch->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                lxb_dom_node_tag_id(ch) == LXB_TAG_CAPTION) {
                webr_node_slot_t *cslot = webr_doc_slot_for_lxb(ctx->doc, ch);
                if (!cslot || !webr_style_is_subtree_pruned(ctx->doc, cslot)) {
                    bool cvis = cslot ? webr_style_is_visible(ctx->doc, cslot) : true;
                    collect_subtree_text(ctx, ch, false, NULL, false, cvis, out);
                    sbuf_trim_and_cap(out, WEBR_ACCNAME_MAX_BYTES);
                    if (out->len > 0) {
                        ctx->depth--;
                        return true;
                    }
                }
                break;
            }
        }
    }

    if (tag == LXB_TAG_SVG) {
        for (lxb_dom_node_t *ch = node->first_child; ch != NULL; ch = ch->next) {
            if (ch->type == LXB_DOM_NODE_TYPE_ELEMENT &&
                lxb_dom_node_tag_id(ch) == LXB_TAG_TITLE) {
                collect_subtree_text(ctx, ch, true, NULL, false, true, out);
                sbuf_trim_and_cap(out, WEBR_ACCNAME_MAX_BYTES);
                if (out->len > 0) {
                    ctx->depth--;
                    return true;
                }
                break;
            }
        }
    }

    /* ----------------------------------------------------------------------
     * Step 4: placeholder / title fallback
     * ---------------------------------------------------------------------- */
    if (tag == LXB_TAG_INPUT || tag == LXB_TAG_TEXTAREA) {
        webr_str_view_t ph = webr_dom_get_attr(el, "placeholder");
        if (ph.ptr && ph.len > 0 &&
            append_normalized_ws(out, ph.ptr, ph.len, WEBR_ACCNAME_MAX_BYTES)) {
            ctx->depth--;
            return true;
        }
    }

    webr_str_view_t title_attr = webr_dom_get_attr(el, "title");
    if (title_attr.ptr && title_attr.len > 0 &&
        append_normalized_ws(out, title_attr.ptr, title_attr.len, WEBR_ACCNAME_MAX_BYTES)) {
        ctx->depth--;
        return true;
    }

    /* ----------------------------------------------------------------------
     * Step 5: Visible subtree text concatenation for name-from-content roles
     * ---------------------------------------------------------------------- */
    if (supports_name_from_content(ctx->doc, el, slot)) {
        bool self_vis = slot ? webr_style_is_visible(ctx->doc, slot) : true;
        collect_subtree_text(ctx, node, false, NULL, false, self_vis, out);
        sbuf_trim_and_cap(out, WEBR_ACCNAME_MAX_BYTES);
        if (out->len > 0) {
            ctx->depth--;
            return true;
        }
    }

    /* Default HTML-AAM button label for <input type="submit|reset"> with no value/title */
    if (tag == LXB_TAG_INPUT) {
        webr_str_view_t itype = webr_dom_get_attr(el, "type");
        if (itype.ptr && ascii_ieq(itype.ptr, itype.len, "submit")) {
            (void)webr_sbuf_append_str(out, "Submit");
            ctx->depth--;
            return true;
        }
        if (itype.ptr && ascii_ieq(itype.ptr, itype.len, "reset")) {
            (void)webr_sbuf_append_str(out, "Reset");
            ctx->depth--;
            return true;
        }
    }

    ctx->depth--;
    return false;
}

bool webr_accname_compute(webr_document_t *doc, webr_node_slot_t *slot, webr_sbuf_t *out_name) {
    if (!out_name) {
        return false;
    }
    webr_sbuf_clear(out_name);
    if (!doc || !slot || !slot->lxb_node) {
        return false;
    }

    acc_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.doc = doc;

    return accname_compute_inner(&ctx, slot->lxb_node, false, out_name);
}
