#ifndef WEBR_READER_H
#define WEBR_READER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "base/webr_base.h"
#include "dom/webr_dom.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * RFC-0006: Micro Quantized Window-Aware GBDT Reader & Salience Pruner
 * Pure C11, zero external dependencies, pure integer hot inference loop.
 * ========================================================================== */

#define WEBR_GBDT_MAGIC         0x4D524257u /* "WBRM" little-endian */
#define WEBR_GBDT_VERSION       1u
#define WEBR_GBDT_NODE_LEAF     (1u << 0)
#define WEBR_GBDT_MAX_DEPTH     16u
#define WEBR_GBDT_MAX_TREES     4096u
#define WEBR_GBDT_MAX_NODES     65536u
#define WEBR_GBDT_HEADER_BYTES  16u

#define WEBR_READER_FEAT_COUNT  24u

/* 24-dimensional window-aware block feature indices (RFC-0006 §3) */
typedef enum webr_reader_feat {
    WEBR_FEAT_TEXT_CHARS       = 0,
    WEBR_FEAT_WORD_COUNT       = 1,
    WEBR_FEAT_LINK_DENSITY     = 2,
    WEBR_FEAT_PUNCT_DENSITY    = 3,
    WEBR_FEAT_DOM_DEPTH        = 4,
    WEBR_FEAT_TAG_KIND         = 5,
    WEBR_FEAT_IN_MAIN          = 6,
    WEBR_FEAT_IN_ARTICLE       = 7,
    WEBR_FEAT_IN_CHROME        = 8,
    WEBR_FEAT_POS_CLASS_SCORE  = 9,
    WEBR_FEAT_NEG_CLASS_SCORE  = 10,
    WEBR_FEAT_IS_HEADING       = 11,
    WEBR_FEAT_IS_CODE_OR_QUOTE = 12,
    WEBR_FEAT_REL_DOC_POS      = 13,
    WEBR_FEAT_INTERACTIVE_CNT  = 14,
    WEBR_FEAT_DIGIT_RATIO      = 15,
    WEBR_FEAT_PREV_TEXT_CHARS  = 16,
    WEBR_FEAT_PREV_LINK_DENS   = 17,
    WEBR_FEAT_PREV_NEG_SCORE   = 18,
    WEBR_FEAT_PREV_SAME_PARENT = 19,
    WEBR_FEAT_NEXT_TEXT_CHARS  = 20,
    WEBR_FEAT_NEXT_LINK_DENS   = 21,
    WEBR_FEAT_NEXT_NEG_SCORE   = 22,
    WEBR_FEAT_NEXT_SAME_PARENT = 23
} webr_reader_feat_t;

/* Block tag kind enum encoded in features[WEBR_FEAT_TAG_KIND] */
typedef enum webr_reader_tag_kind {
    WEBR_RTAG_OTHER   = 0,
    WEBR_RTAG_P       = 1,
    WEBR_RTAG_HEADING = 2,
    WEBR_RTAG_QUOTE   = 3, /* <blockquote> / <pre> */
    WEBR_RTAG_LI      = 4,
    WEBR_RTAG_DIV     = 5, /* leaf <div> / <section> / <article> / <main> */
    WEBR_RTAG_CELL    = 6, /* <td> / <th> / <figcaption> / <dt> / <dd> */
    WEBR_RTAG_CHROME  = 7  /* <nav> / <footer> / <aside> / <header> */
} webr_reader_tag_kind_t;

/* 8-byte compact quantized decision tree node (fixed-point x1000) */
typedef struct webr_gbdt_node {
    uint8_t  feature_idx; /* 0..255 (internal node feature index) */
    uint8_t  flags;       /* bit0: WEBR_GBDT_NODE_LEAF */
    int16_t  threshold;   /* internal split threshold or leaf logit weight (x1000) */
    uint16_t left_idx;    /* feature <= threshold child index within tree */
    uint16_t right_idx;   /* feature >  threshold child index within tree */
} webr_gbdt_node_t;

#if defined(__cplusplus)
static_assert(sizeof(webr_gbdt_node_t) == 8u, "webr_gbdt_node_t must be exactly 8 bytes");
#else
_Static_assert(sizeof(webr_gbdt_node_t) == 8u, "webr_gbdt_node_t must be exactly 8 bytes");
#endif

/* Quantized GBDT forest descriptor (supports embedded static const or heap-loaded .webrm) */
typedef struct webr_gbdt_forest {
    uint16_t                num_features;
    uint16_t                num_trees;
    int16_t                 base_score;   /* initial logit bias (x1000) */
    int16_t                 threshold;    /* decision threshold (x1000) */
    uint32_t                total_nodes;
    const uint32_t         *tree_offsets; /* start offset in nodes[] for each tree */
    const uint16_t         *tree_sizes;   /* node count of each tree */
    const webr_gbdt_node_t *nodes;        /* flat array of tree nodes */
    void                   *alloc_buf;    /* non-NULL when owned by webr_gbdt_load_buffer */
} webr_gbdt_forest_t;

/* Extracted visible DOM block with 24-D window-aware feature vector and score */
typedef struct webr_reader_block {
    webr_node_id_t  node_id;
    lxb_dom_node_t *lxb_node;
    uint8_t         tag_kind;
    uint8_t         heading_level; /* 1..6 for h1..h6, 0 otherwise */
    int16_t         features[WEBR_READER_FEAT_COUNT];
    int32_t         logit;         /* fixed-point x1000 */
    bool            kept;
    webr_str_view_t text;
} webr_reader_block_t;

/* Complete reader extraction result (all dynamic buffers allocated inside caller arena) */
typedef struct webr_reader_result {
    const char          *page_type;          /* "article" | "listing" | "app" | "other" */
    const char          *title;
    const char         **authors;
    size_t               author_count;
    const char          *published_at;       /* normalized ISO-8601 YYYY-MM-DD or NULL */
    const char          *body_markdown;
    uint32_t             word_count;
    uint32_t             kept_blocks;
    uint32_t             pruned_blocks;
    webr_reader_block_t *blocks;
    size_t               block_count;
    webr_node_id_t      *kept_node_ids;      /* sorted ascending for O(log K) lookup */
    size_t               kept_node_id_count;
} webr_reader_result_t;

/* --------------------------------------------------------------------------
 * GBDT Binary Forest Loader & Pure-Integer Evaluator (webr_gbdt.c)
 * -------------------------------------------------------------------------- */
webr_status_t webr_gbdt_load_buffer(const uint8_t *buf, size_t len, webr_gbdt_forest_t *out);
void          webr_gbdt_free(webr_gbdt_forest_t *forest);
int32_t       webr_gbdt_predict(const webr_gbdt_forest_t *forest,
                                const int16_t *feats, size_t feat_count);

/* --------------------------------------------------------------------------
 * Window-Aware Reader Extraction & JSON Serialization (webr_reader.c)
 * -------------------------------------------------------------------------- */
const webr_gbdt_forest_t *webr_reader_default_forest(void);

int32_t webr_reader_score_block(const webr_gbdt_forest_t *forest_or_null,
                                const int16_t feats[WEBR_READER_FEAT_COUNT]);

webr_status_t webr_reader_extract(webr_document_t *doc,
                                  const char *page_url,
                                  const webr_gbdt_forest_t *custom_forest_or_null,
                                  webr_arena_t *arena,
                                  webr_reader_result_t *out_res);

bool webr_reader_is_node_kept(const webr_reader_result_t *res, webr_node_id_t id);

const char *webr_reader_to_json(const webr_reader_result_t *res, webr_arena_t *arena);

#ifdef __cplusplus
}
#endif

#endif /* WEBR_READER_H */
