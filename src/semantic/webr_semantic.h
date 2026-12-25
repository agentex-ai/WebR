#ifndef WEBR_SEMANTIC_H
#define WEBR_SEMANTIC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/webr_base.h"
#include "dom/webr_dom.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * WebR Semantic Engine: APIR v1, AccName 1.2 & Extractors (RFC-0003 §2-3)
 * ========================================================================== */

/* Compact APIR node stored in snapshot's Scratch Arena */
typedef struct webr_agent_node {
    webr_node_id_t  source_node;
    uint32_t        ref_id;        /* 1-based => "n1", "n2", ... */
    uint32_t        parent_idx;    /* WEBR_INDEX_NONE for root */
    uint32_t        first_child;   /* WEBR_INDEX_NONE if leaf */
    uint32_t        next_sibling;  /* WEBR_INDEX_NONE if last */
    webr_role_t     role;
    uint8_t         heading_level;
    uint16_t        actions;       /* WEBR_ACT_* */
    uint16_t        states;        /* WEBR_STATE_* */
    bool            is_password;
    webr_str_view_t name;
    webr_str_view_t value;         /* current form value or resolved href */
    webr_str_view_t text;
} webr_agent_node_t;

/* Concrete definition of opaque public handle webr_snapshot_t */
struct webr_snapshot {
    webr_budget_t      budget;
    webr_arena_t       arena;
    webr_agent_node_t *nodes;
    size_t             node_count;
    size_t             node_cap;
    uint32_t           refcount;
    uint64_t           dom_epoch;
    int32_t            http_status;
    uint8_t            tier;
    uint32_t           focused_ref_id;
    bool               truncated;
    uint32_t           omitted_nodes;
    bool               encoding_fallback;
    bool               is_feed;
    bool               unchanged;      /* true when since_epoch == dom_epoch */
    const char        *url;
    const char        *canonical_url;
    const char        *title;
    const char        *lang;
    const char        *encoding_name;
    const char        *forms_json;      /* optional pre-serialized JSON array */
    const char        *structured_json; /* optional pre-serialized JSON object */
    const char        *tools_json;      /* optional pre-serialized JSON array */
    const char        *reader_json;     /* populated for mode="reader" via RFC-0006 GBDT */
    const char        *feed_json;       /* populated for RSS / Atom / Sitemap */
};

/* Role string conversions */
const char  *webr_role_to_str(webr_role_t role);
bool         webr_role_from_str(const char *s, size_t len, webr_role_t *out_role);

/* Simplified AccName 1.2 computation (RFC-0003 §3.2) */
bool webr_accname_compute(webr_document_t *doc, webr_node_slot_t *slot, webr_sbuf_t *out_name);

/* Project Canonical Live DOM into APIR v1 snapshot (Track A) */
webr_status_t webr_apir_build(webr_document_t *doc, const char *page_url,
                              int32_t http_status, uint8_t tier,
                              const webr_snapshot_opts_t *opts,
                              webr_snapshot_t **out_snap);

/* Parse RSS / Atom / XML Sitemap directly into structured APIR snapshot (RFC-0003 §3.3) */
webr_status_t webr_apir_build_feed(const char *xml_bytes, size_t len,
                                   const char *page_url, int32_t http_status,
                                   webr_snapshot_t **out_snap);

/* Serialize Track A snapshot into APIR v1 JSON (Track B) */
webr_status_t webr_apir_serialize_json(const webr_snapshot_t *snap, webr_buf_t *out_json);

/* Incremental APIR Delta Diff (RFC-0003 §2.3):
 * Compares prev_snap against next_snap; if dom unchanged, emits {"unchanged":true};
 * if !journal_overflow and delta ratio < 35%, emits {"mode":"delta","added":[...],"updated":[...],"removed":[...]};
 * otherwise falls back to full APIR v1 JSON. */
webr_status_t webr_apir_serialize_delta_json(const webr_snapshot_t *prev_snap,
                                             const webr_snapshot_t *next_snap,
                                             bool journal_overflow,
                                             webr_buf_t *out_json);

/* Lookup node index by ref string ("n42") or 1-based ref_id */
size_t webr_snapshot_find_by_ref(const webr_snapshot_t *snap, uint32_t ref_id);
bool   webr_parse_ref_str(const char *ref_str, uint32_t *out_ref_id);

/* Extractors (allocated in arena; returns NULL if none) */
const char *webr_extract_forms_json(webr_document_t *doc, const webr_snapshot_t *snap,
                                    const char *base_url, webr_arena_t *arena);
const char *webr_extract_structured_json(webr_document_t *doc, const char *base_url,
                                         webr_arena_t *arena);

#ifdef __cplusplus
}
#endif

#endif /* WEBR_SEMANTIC_H */
