#ifndef WEBR_DOM_H
#define WEBR_DOM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <lexbor/dom/dom.h>
#include <lexbor/html/html.h>

#include "base/webr_base.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * WebR Canonical Live DOM, Generational Node Table & Min-Style (RFC-0002)
 * ========================================================================== */

#define WEBR_DOM_MAX_NODES          100000u
#define WEBR_DOM_JOURNAL_CAP        2048u
#define WEBR_STYLE_MAX_SHEET_BYTES  (512u * 1024u)
#define WEBR_STYLE_MAX_RULES        16384u

/* Node slot flags (webr_node_slot_t.flags) */
enum {
    WEBR_NF_IN_TREE            = 1u << 0,
    WEBR_NF_DIRTY_VALUE        = 1u << 1,
    WEBR_NF_DIRTY_CHECKED      = 1u << 2,
    WEBR_NF_CHECKED            = 1u << 3,
    WEBR_NF_DIRTY_SELECTED     = 1u << 4,
    WEBR_NF_SELECTED           = 1u << 5,
    WEBR_NF_HAS_CLICK_LISTENER = 1u << 6,
    WEBR_NF_HAS_JS_STATE       = 1u << 7,
    WEBR_NF_STYLE_VALID        = 1u << 8
};

/* Compressed 7-property Min-Style bit layout (webr_node_slot_t.cached_style):
 * [2:0]  display:            0=other, 1=block, 2=inline, 3=contents, 4=none
 * [4:3]  visibility:         0=visible, 1=hidden, 2=collapse
 * [5]    opacity_zero:       1 if opacity == 0
 * [6]    pointer_none:       1 if pointer-events: none
 * [7]    content_vis_hidden: 1 if content-visibility: hidden
 * [8]    cursor_pointer:     1 if cursor: pointer
 * [9]    semantic_hidden:    1 if [hidden] / aria-hidden="true" / inert / template|script|style|noscript
 * [10]   subtree_pruned:     1 if display:none OR content-visibility:hidden OR semantic_hidden (or inherited)
 */
enum {
    WEBR_DISPLAY_OTHER    = 0u,
    WEBR_DISPLAY_BLOCK    = 1u,
    WEBR_DISPLAY_INLINE   = 2u,
    WEBR_DISPLAY_CONTENTS = 3u,
    WEBR_DISPLAY_NONE     = 4u,

    WEBR_VIS_VISIBLE      = 0u,
    WEBR_VIS_HIDDEN       = 1u,
    WEBR_VIS_COLLAPSE     = 2u
};

#define WEBR_STYLE_DISPLAY(s)            ((uint32_t)((s) & 0x7u))
#define WEBR_STYLE_VIS(s)                ((uint32_t)(((s) >> 3) & 0x3u))
#define WEBR_STYLE_OPACITY_ZERO          (1u << 5)
#define WEBR_STYLE_POINTER_NONE          (1u << 6)
#define WEBR_STYLE_CONTENT_VIS_HIDDEN    (1u << 7)
#define WEBR_STYLE_CURSOR_POINTER        (1u << 8)
#define WEBR_STYLE_SEMANTIC_HIDDEN       (1u << 9)
#define WEBR_STYLE_SUBTREE_PRUNED        (1u << 10)

/* Forward declarations */
typedef struct webr_document       webr_document_t;
typedef struct webr_event_listener webr_event_listener_t;
typedef struct webr_minstyle       webr_minstyle_t;

typedef struct webr_node_slot {
    lxb_dom_node_t        *lxb_node;      /* Canonical Lexbor DOM node */
    void                  *js_wrapper;    /* QuickJS JSObject* (M2 GC-managed) */
    webr_event_listener_t *listeners;     /* Event listener list (M2) */
    char                  *dirty_value;   /* Runtime modified value for <input>/<textarea> */
    uint32_t               dirty_val_len;
    uint32_t               style_epoch;   /* Validated against doc->style_epoch */
    uint32_t               flags;         /* WEBR_NF_* */
    uint32_t               slot_idx;      /* 1-based slab slot index */
    uint16_t               gen;           /* Generational counter */
    uint16_t               cached_style;  /* Compressed 7-property Min-Style */
} webr_node_slot_t;

/* Mutation Journal entry (circular ring buffer) */
typedef enum webr_mut_kind {
    WEBR_MUT_CHILD_ADD  = 1,
    WEBR_MUT_CHILD_REM  = 2,
    WEBR_MUT_ATTR       = 3,
    WEBR_MUT_TEXT       = 4,
    WEBR_MUT_FORM_STATE = 5
} webr_mut_kind_t;

typedef struct webr_mut_entry {
    uint64_t        epoch;
    webr_node_id_t  target_id;
    webr_node_id_t  related_id;
    webr_mut_kind_t kind;
} webr_mut_entry_t;

/* Optional DOM mutation observer callback (wired by Tier-1 MutationObserver) */
typedef void (*webr_dom_observer_cb)(webr_document_t *doc, webr_mut_kind_t kind,
                                     webr_node_id_t target_id, webr_node_id_t related_id,
                                     const char *attr_name, const char *old_val, void *ud);

typedef struct webr_document {
    uint16_t             doc_seq;
    lxb_html_document_t *lxb_doc;
    webr_budget_t        budget;
    webr_arena_t         arena;
    webr_slab_t          node_slab;
    uint64_t             dom_epoch;
    uint32_t             style_epoch;
    webr_node_id_t       active_node_id;    /* document.activeElement */
    char                *base_url;
    char                 encoding_name[32];
    bool                 encoding_fallback;
    bool                 parse_active;
    bool                 journal_overflow;
    uint32_t             journal_head;
    uint32_t             journal_count;
    webr_mut_entry_t    *journal;           /* WEBR_DOM_JOURNAL_CAP entries */
    webr_minstyle_t     *minstyle;          /* 7-property CSS rule engine */
    webr_dom_observer_cb observer_cb;       /* Optional MutationObserver sink (M2) */
    void                *observer_ud;
    /* Internal streaming charset decode state */
    void                *decode_ctx;
} webr_document_t;

/* Lifecycle */
webr_document_t *webr_doc_create(uint16_t doc_seq, size_t mem_limit_bytes, const char *base_url);
void             webr_doc_destroy(webr_document_t *doc);

/* Streaming HTML5 parse with automatic BOM / Content-Type / <meta charset> detection (Core + CJK) */
webr_status_t webr_doc_parse_begin(webr_document_t *doc, const char *content_type_charset);
webr_status_t webr_doc_parse_chunk(webr_document_t *doc, const char *bytes, size_t len);
webr_status_t webr_doc_parse_end(webr_document_t *doc);
webr_status_t webr_doc_parse_buffer(webr_document_t *doc, const char *bytes, size_t len,
                                    const char *content_type_charset);

/* Node handle & indexing */
webr_node_slot_t *webr_doc_slot_for_lxb(webr_document_t *doc, lxb_dom_node_t *node);
webr_node_id_t    webr_doc_id_for_lxb(webr_document_t *doc, lxb_dom_node_t *node);
webr_node_slot_t *webr_doc_resolve_id(const webr_document_t *doc, webr_node_id_t id);
webr_status_t     webr_doc_index_subtree(webr_document_t *doc, lxb_dom_node_t *root, bool in_tree);

/* Unified DOM mutation entries (bump dom_epoch / style_epoch & append Mutation Journal) */
webr_status_t webr_dom_set_dirty_value(webr_document_t *doc, webr_node_slot_t *slot, const char *val, size_t len);
webr_status_t webr_dom_set_checked(webr_document_t *doc, webr_node_slot_t *slot, bool checked);
webr_status_t webr_dom_set_selected(webr_document_t *doc, webr_node_slot_t *slot, bool selected);
webr_status_t webr_dom_set_attr(webr_document_t *doc, webr_node_slot_t *slot,
                                const char *name, size_t name_len, const char *val, size_t val_len);
webr_status_t webr_dom_remove_attr(webr_document_t *doc, webr_node_slot_t *slot,
                                   const char *name, size_t name_len);
webr_status_t webr_dom_set_text(webr_document_t *doc, webr_node_slot_t *slot, const char *text, size_t len);
webr_status_t webr_dom_reset_form(webr_document_t *doc, lxb_dom_element_t *form_el);

/* Tree mutations & HTML fragment parsing/serialization (M2 Tier-1 DOM APIs) */
void          webr_dom_set_observer_cb(webr_document_t *doc, webr_dom_observer_cb cb, void *ud);
webr_status_t webr_dom_append_child(webr_document_t *doc, lxb_dom_node_t *parent, lxb_dom_node_t *child);
webr_status_t webr_dom_insert_before(webr_document_t *doc, lxb_dom_node_t *parent,
                                     lxb_dom_node_t *new_child, lxb_dom_node_t *ref_child);
webr_status_t webr_dom_remove_child(webr_document_t *doc, lxb_dom_node_t *parent, lxb_dom_node_t *child);
webr_status_t webr_dom_replace_child(webr_document_t *doc, lxb_dom_node_t *parent,
                                     lxb_dom_node_t *new_child, lxb_dom_node_t *old_child);
webr_status_t webr_dom_set_inner_html(webr_document_t *doc, lxb_dom_element_t *el,
                                      const char *html, size_t len);
bool          webr_dom_serialize_html(lxb_dom_node_t *node, bool outer, webr_sbuf_t *out);
void          webr_dom_set_subtree_in_tree(webr_document_t *doc, lxb_dom_node_t *root, bool in_tree);

/* Helper getters respecting dirty_value / dirty_checked / dirty_selected */
webr_str_view_t webr_dom_get_input_value(const webr_document_t *doc, const webr_node_slot_t *slot);
bool            webr_dom_get_input_checked(const webr_node_slot_t *slot);
bool            webr_dom_get_option_selected(const webr_node_slot_t *slot);
webr_str_view_t webr_dom_get_attr(const lxb_dom_element_t *el, const char *name);
bool            webr_dom_has_attr(const lxb_dom_element_t *el, const char *name);
bool            webr_dom_is_disabled(const lxb_dom_element_t *el);
bool            webr_dom_is_inert(const lxb_dom_element_t *el);

/* Lexbor CSS Selectors query */
webr_status_t webr_dom_query_selector(webr_document_t *doc, lxb_dom_node_t *scope,
                                      const char *selector, size_t selector_len,
                                      webr_node_id_t *out_id);
webr_status_t webr_dom_query_selector_all(webr_document_t *doc, lxb_dom_node_t *scope,
                                          const char *selector, size_t selector_len,
                                          webr_node_id_t **out_ids, size_t *out_count,
                                          size_t max_results);

/* 7-Property Min-Style Visibility Engine (webr_minstyle.c) */
webr_minstyle_t *webr_minstyle_create(webr_budget_t *budget);
void             webr_minstyle_destroy(webr_minstyle_t *ms);
webr_status_t    webr_style_add_stylesheet(webr_document_t *doc, const char *css, size_t len);
webr_status_t    webr_style_collect_doc_styles(webr_document_t *doc);
uint16_t         webr_style_eval_slot(webr_document_t *doc, webr_node_slot_t *slot);
bool             webr_style_is_subtree_pruned(webr_document_t *doc, webr_node_slot_t *slot);
bool             webr_style_is_visible(webr_document_t *doc, webr_node_slot_t *slot);
bool             webr_style_is_pointer_none(webr_document_t *doc, webr_node_slot_t *slot);
bool             webr_style_is_cursor_pointer(webr_document_t *doc, webr_node_slot_t *slot);

#ifdef __cplusplus
}
#endif

#endif /* WEBR_DOM_H */
