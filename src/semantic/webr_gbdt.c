#include "semantic/webr_reader.h"

#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * WebR Quantized GBDT Binary Format ("WBRM" v1) Loader & Integer Evaluator
 *
 * Wire format (little-endian):
 *   Header (16 B):
 *     [0..3]   uint32_t magic        = 0x4D524257u ("WBRM")
 *     [4..5]   uint16_t version      = 1
 *     [6..7]   uint16_t num_features = 1..256
 *     [8..9]   uint16_t num_trees    = 1..4096
 *     [10..11] int16_t  base_score   (x1000)
 *     [12..13] int16_t  threshold    (x1000)
 *     [14..15] uint16_t reserved     = 0
 *   Tree sizes (2 * num_trees B):
 *     uint16_t tree_sizes[num_trees]
 *   Nodes (8 * sum(tree_sizes) B):
 *     webr_gbdt_node_t nodes[total_nodes]
 *
 * Pure integer arithmetic: zero float/double, zero recursion, fuzz-safe.
 * ========================================================================== */

static uint16_t rd_u16_le(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static int16_t rd_i16_le(const uint8_t *p) {
    uint16_t u = rd_u16_le(p);
    int16_t  v = 0;
    memcpy(&v, &u, sizeof(v));
    return v;
}

static uint32_t rd_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

typedef struct dfs_frame {
    uint16_t idx;
    uint8_t  step; /* 0 = enter, 1 = left done, 2 = right done */
} dfs_frame_t;

/* Iterative 3-color DFS validating acyclicity, bounds, feature indices, and max depth <= 16.
 * Runs in strict O(tree_size) time even on adversarial diamond DAGs. */
static bool validate_tree(const webr_gbdt_node_t *tree, uint16_t tree_size, uint16_t num_features) {
    if (tree_size == 0) {
        return false;
    }

    /* Pass 1: local bounds and feature_idx check on all nodes */
    for (uint16_t i = 0; i < tree_size; i++) {
        const webr_gbdt_node_t *n = &tree[i];
        if ((n->flags & WEBR_GBDT_NODE_LEAF) != 0u) {
            continue;
        }
        if ((uint16_t)n->feature_idx >= num_features) {
            return false;
        }
        if (n->left_idx >= tree_size || n->right_idx >= tree_size) {
            return false;
        }
        if (n->left_idx == i || n->right_idx == i) {
            return false;
        }
    }

    /* Pass 2: iterative 3-color DFS across all components to verify DAG + height <= MAX_DEPTH */
    uint8_t  stack_state[256];
    uint8_t  stack_height[256];
    uint8_t *state  = stack_state;
    uint8_t *height = stack_height;
    bool     heap   = false;

    if (tree_size > 256u) {
        state = (uint8_t *)calloc((size_t)tree_size * 2u, 1u);
        if (!state) {
            return false;
        }
        height = state + tree_size;
        heap   = true;
    } else {
        memset(stack_state, 0, tree_size);
        memset(stack_height, 0, tree_size);
    }

    dfs_frame_t frames[WEBR_GBDT_MAX_DEPTH + 2u];
    bool        ok = true;

    for (uint16_t start = 0; start < tree_size && ok; start++) {
        if (state[start] != 0u) {
            continue;
        }

        size_t top = 0;
        frames[0].idx  = start;
        frames[0].step = 0u;

        for (;;) {
            dfs_frame_t            *f = &frames[top];
            uint16_t                u = f->idx;
            const webr_gbdt_node_t *n = &tree[u];

            if (f->step == 0u) {
                if (state[u] == 1u) {
                    ok = false; /* cycle detected */
                    break;
                }
                if (state[u] == 2u) {
                    if (top + (size_t)height[u] > WEBR_GBDT_MAX_DEPTH) {
                        ok = false;
                        break;
                    }
                    if (top == 0) {
                        break;
                    }
                    top--;
                    continue;
                }
                if ((n->flags & WEBR_GBDT_NODE_LEAF) != 0u) {
                    state[u]  = 2u;
                    height[u] = 0u;
                    if (top == 0) {
                        break;
                    }
                    top--;
                    continue;
                }
                if (top >= WEBR_GBDT_MAX_DEPTH) {
                    ok = false; /* internal node at depth 16 => child at depth 17 > 16 */
                    break;
                }
                state[u] = 1u;
                f->step  = 1u;
                top++;
                frames[top].idx  = n->left_idx;
                frames[top].step = 0u;
            } else if (f->step == 1u) {
                f->step = 2u;
                top++;
                frames[top].idx  = n->right_idx;
                frames[top].step = 0u;
            } else {
                uint8_t hl = height[n->left_idx];
                uint8_t hr = height[n->right_idx];
                uint8_t h  = (uint8_t)((hl > hr ? hl : hr) + 1u);
                if (h > WEBR_GBDT_MAX_DEPTH) {
                    ok = false;
                    break;
                }
                height[u] = h;
                state[u]  = 2u;
                if (top == 0) {
                    break;
                }
                top--;
            }
        }
    }

    if (heap) {
        free(state);
    }
    return ok;
}

webr_status_t webr_gbdt_load_buffer(const uint8_t *buf, size_t len, webr_gbdt_forest_t *out) {
    if (!buf || !out || len < WEBR_GBDT_HEADER_BYTES) {
        return WEBR_ERR_INVALID_ARG;
    }

    memset(out, 0, sizeof(*out));

    uint32_t magic        = rd_u32_le(buf + 0u);
    uint16_t version      = rd_u16_le(buf + 4u);
    uint16_t num_features = rd_u16_le(buf + 6u);
    uint16_t num_trees    = rd_u16_le(buf + 8u);
    int16_t  base_score   = rd_i16_le(buf + 10u);
    int16_t  threshold    = rd_i16_le(buf + 12u);

    if (magic != WEBR_GBDT_MAGIC || version != WEBR_GBDT_VERSION) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (num_features == 0u || num_features > 256u ||
        num_trees == 0u || num_trees > WEBR_GBDT_MAX_TREES) {
        return WEBR_ERR_INVALID_ARG;
    }

    size_t sizes_offset = WEBR_GBDT_HEADER_BYTES;
    size_t sizes_bytes  = (size_t)num_trees * 2u;
    if (len < sizes_offset + sizes_bytes) {
        return WEBR_ERR_INVALID_ARG;
    }

    uint64_t total_nodes = 0;
    for (uint16_t t = 0; t < num_trees; t++) {
        uint16_t sz = rd_u16_le(buf + sizes_offset + (size_t)t * 2u);
        if (sz == 0u) {
            return WEBR_ERR_INVALID_ARG;
        }
        total_nodes += (uint64_t)sz;
        if (total_nodes > (uint64_t)WEBR_GBDT_MAX_NODES) {
            return WEBR_ERR_INVALID_ARG;
        }
    }

    size_t nodes_offset = sizes_offset + sizes_bytes;
    size_t nodes_bytes  = (size_t)total_nodes * sizeof(webr_gbdt_node_t);
    if (len - nodes_offset < nodes_bytes) {
        return WEBR_ERR_INVALID_ARG;
    }

    /* Single contiguous allocation: nodes[] (8B aligned), tree_offsets[] (4B), tree_sizes[] (2B) */
    size_t offsets_bytes = (size_t)num_trees * sizeof(uint32_t);
    size_t alloc_bytes   = nodes_bytes + offsets_bytes + sizes_bytes;
    uint8_t *mem         = (uint8_t *)malloc(alloc_bytes);
    if (!mem) {
        return WEBR_ERR_OOM;
    }

    webr_gbdt_node_t *nodes        = (webr_gbdt_node_t *)mem;
    uint32_t         *tree_offsets = (uint32_t *)(mem + nodes_bytes);
    uint16_t         *tree_sizes   = (uint16_t *)(mem + nodes_bytes + offsets_bytes);

    uint32_t cursor = 0;
    for (uint16_t t = 0; t < num_trees; t++) {
        uint16_t sz     = rd_u16_le(buf + sizes_offset + (size_t)t * 2u);
        tree_offsets[t] = cursor;
        tree_sizes[t]   = sz;
        cursor         += (uint32_t)sz;
    }

    const uint8_t *np = buf + nodes_offset;
    for (uint32_t i = 0; i < (uint32_t)total_nodes; i++, np += 8u) {
        nodes[i].feature_idx = np[0];
        nodes[i].flags       = np[1];
        nodes[i].threshold   = rd_i16_le(np + 2u);
        nodes[i].left_idx    = rd_u16_le(np + 4u);
        nodes[i].right_idx   = rd_u16_le(np + 6u);
    }

    for (uint16_t t = 0; t < num_trees; t++) {
        if (!validate_tree(nodes + tree_offsets[t], tree_sizes[t], num_features)) {
            free(mem);
            return WEBR_ERR_INVALID_ARG;
        }
    }

    out->num_features = num_features;
    out->num_trees    = num_trees;
    out->base_score   = base_score;
    out->threshold    = threshold;
    out->total_nodes  = (uint32_t)total_nodes;
    out->tree_offsets = tree_offsets;
    out->tree_sizes   = tree_sizes;
    out->nodes        = nodes;
    out->alloc_buf    = mem;
    return WEBR_OK;
}

void webr_gbdt_free(webr_gbdt_forest_t *forest) {
    if (!forest) {
        return;
    }
    if (forest->alloc_buf) {
        free(forest->alloc_buf);
    }
    memset(forest, 0, sizeof(*forest));
}

int32_t webr_gbdt_predict(const webr_gbdt_forest_t *forest,
                          const int16_t *feats, size_t feat_count) {
    if (!forest || !forest->nodes || !forest->tree_offsets ||
        !forest->tree_sizes || !feats) {
        return 0;
    }

    int32_t score = (int32_t)forest->base_score;

    for (uint16_t t = 0; t < forest->num_trees; t++) {
        const webr_gbdt_node_t *tree = forest->nodes + forest->tree_offsets[t];
        uint16_t                sz   = forest->tree_sizes[t];
        uint16_t                idx  = 0u;

        for (uint32_t depth = 0; depth <= WEBR_GBDT_MAX_DEPTH; depth++) {
            if (idx >= sz) {
                break;
            }
            const webr_gbdt_node_t *n = &tree[idx];
            if ((n->flags & WEBR_GBDT_NODE_LEAF) != 0u) {
                score += (int32_t)n->threshold;
                break;
            }
            int16_t fv = ((size_t)n->feature_idx < feat_count)
                             ? feats[n->feature_idx]
                             : (int16_t)0;
            idx = (fv <= n->threshold) ? n->left_idx : n->right_idx;
        }
    }

    return score;
}
