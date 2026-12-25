#include "semantic/webr_semantic.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yyjson.h>

/* ==========================================================================
 * WebR Incremental APIR v1 Delta Serializer (RFC-0003 §2.3)
 * ========================================================================== */

static bool sv_eq(webr_str_view_t a, webr_str_view_t b) {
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

static bool node_is_masked(const webr_agent_node_t *n) {
    return n->is_password || n->role == WEBR_ROLE_PASSWORD;
}

static size_t hash_node_id(webr_node_id_t id) {
    uint64_t x = id;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (size_t)x;
}

static bool node_changed(const webr_agent_node_t *prev, const webr_agent_node_t *next) {
    if (prev->role != next->role) {
        return true;
    }
    if (next->role == WEBR_ROLE_HEADING && prev->heading_level != next->heading_level) {
        return true;
    }
    if (prev->actions != next->actions || prev->states != next->states) {
        return true;
    }
    if (!sv_eq(prev->name, next->name) || !sv_eq(prev->text, next->text)) {
        return true;
    }
    bool prev_masked = node_is_masked(prev);
    bool next_masked = node_is_masked(next);
    if (prev_masked != next_masked) {
        return true;
    }
    if (!next_masked && !sv_eq(prev->value, next->value)) {
        return true;
    }
    return false;
}

typedef struct flag_name {
    uint16_t    bit;
    const char *name;
} flag_name_t;

static const flag_name_t k_action_flags[] = {
    { WEBR_ACT_CLICK,  "click"  },
    { WEBR_ACT_FILL,   "fill"   },
    { WEBR_ACT_SELECT, "select" },
    { WEBR_ACT_CHECK,  "check"  },
    { WEBR_ACT_SUBMIT, "submit" },
    { WEBR_ACT_FOCUS,  "focus"  },
    { WEBR_ACT_EXPAND, "expand" }
};

static const flag_name_t k_state_flags[] = {
    { WEBR_STATE_DISABLED,  "disabled"  },
    { WEBR_STATE_READONLY,  "readonly"  },
    { WEBR_STATE_REQUIRED,  "required"  },
    { WEBR_STATE_CHECKED,   "checked"   },
    { WEBR_STATE_SELECTED,  "selected"  },
    { WEBR_STATE_EXPANDED,  "expanded"  },
    { WEBR_STATE_FOCUSED,   "focused"   },
    { WEBR_STATE_INVALID,   "invalid"   },
    { WEBR_STATE_UNTRUSTED, "untrusted" }
};

static yyjson_mut_val *build_flags_arr(yyjson_mut_doc *jdoc, uint16_t bits,
                                       const flag_name_t *tbl, size_t count) {
    yyjson_mut_val *arr = yyjson_mut_arr(jdoc);
    if (!arr) {
        return NULL;
    }
    for (size_t i = 0; i < count; i++) {
        if ((bits & tbl[i].bit) && !yyjson_mut_arr_add_str(jdoc, arr, tbl[i].name)) {
            return NULL;
        }
    }
    return arr;
}

static yyjson_mut_val *build_actions_arr(yyjson_mut_doc *jdoc, uint16_t actions) {
    return build_flags_arr(jdoc, actions, k_action_flags,
                           sizeof(k_action_flags) / sizeof(k_action_flags[0]));
}

static yyjson_mut_val *build_states_arr(yyjson_mut_doc *jdoc, uint16_t states) {
    return build_flags_arr(jdoc, states, k_state_flags,
                           sizeof(k_state_flags) / sizeof(k_state_flags[0]));
}

static yyjson_mut_val *build_added_node_obj(yyjson_mut_doc *jdoc,
                                            const webr_snapshot_t *snap,
                                            const webr_agent_node_t *n) {
    yyjson_mut_val *nobj = yyjson_mut_obj(jdoc);
    if (!nobj) {
        return NULL;
    }

    char ref_buf[24];
    (void)snprintf(ref_buf, sizeof(ref_buf), "n%u", n->ref_id);
    yyjson_mut_obj_add_strcpy(jdoc, nobj, "ref", ref_buf);

    if (n->parent_idx != WEBR_INDEX_NONE && n->parent_idx < snap->node_count) {
        (void)snprintf(ref_buf, sizeof(ref_buf), "n%u", snap->nodes[n->parent_idx].ref_id);
        yyjson_mut_obj_add_strcpy(jdoc, nobj, "parent_ref", ref_buf);
    }

    yyjson_mut_obj_add_str(jdoc, nobj, "role", webr_role_to_str(n->role));

    if (n->role == WEBR_ROLE_HEADING && n->heading_level > 0) {
        yyjson_mut_obj_add_uint(jdoc, nobj, "level", (uint64_t)n->heading_level);
    }
    if (n->name.ptr && n->name.len > 0) {
        yyjson_mut_obj_add_strn(jdoc, nobj, "name", n->name.ptr, n->name.len);
    }
    if (node_is_masked(n)) {
        yyjson_mut_obj_add_bool(jdoc, nobj, "masked", true);
    } else if (n->value.ptr && n->value.len > 0) {
        const char *field = (n->role == WEBR_ROLE_LINK) ? "href" : "value";
        yyjson_mut_obj_add_strn(jdoc, nobj, field, n->value.ptr, n->value.len);
    }
    if (n->text.ptr && n->text.len > 0) {
        yyjson_mut_obj_add_strn(jdoc, nobj, "text", n->text.ptr, n->text.len);
    }

    if (n->actions != WEBR_ACT_NONE) {
        yyjson_mut_val *acts = build_actions_arr(jdoc, n->actions);
        if (!acts) {
            return NULL;
        }
        yyjson_mut_obj_add_val(jdoc, nobj, "actions", acts);
    }
    if (n->states != WEBR_STATE_NONE) {
        yyjson_mut_val *sts = build_states_arr(jdoc, n->states);
        if (!sts) {
            return NULL;
        }
        yyjson_mut_obj_add_val(jdoc, nobj, "states", sts);
    }

    if (n->first_child != WEBR_INDEX_NONE) {
        yyjson_mut_val *ch_arr = yyjson_mut_arr(jdoc);
        if (!ch_arr) {
            return NULL;
        }
        uint32_t cidx = n->first_child;
        while (cidx != WEBR_INDEX_NONE && cidx < snap->node_count) {
            (void)snprintf(ref_buf, sizeof(ref_buf), "n%u", snap->nodes[cidx].ref_id);
            yyjson_mut_arr_add_strcpy(jdoc, ch_arr, ref_buf);
            cidx = snap->nodes[cidx].next_sibling;
        }
        yyjson_mut_obj_add_val(jdoc, nobj, "children", ch_arr);
    }

    return nobj;
}

static yyjson_mut_val *build_updated_node_obj(yyjson_mut_doc *jdoc,
                                              const webr_agent_node_t *prev,
                                              const webr_agent_node_t *next) {
    yyjson_mut_val *uobj = yyjson_mut_obj(jdoc);
    if (!uobj) {
        return NULL;
    }

    char ref_buf[24];
    (void)snprintf(ref_buf, sizeof(ref_buf), "n%u", next->ref_id);
    yyjson_mut_obj_add_strcpy(jdoc, uobj, "ref", ref_buf);

    if (prev->role != next->role) {
        yyjson_mut_obj_add_str(jdoc, uobj, "role", webr_role_to_str(next->role));
    }
    if (next->role == WEBR_ROLE_HEADING && next->heading_level > 0 &&
        (prev->role != WEBR_ROLE_HEADING || prev->heading_level != next->heading_level)) {
        yyjson_mut_obj_add_uint(jdoc, uobj, "level", (uint64_t)next->heading_level);
    }
    if (!sv_eq(prev->name, next->name)) {
        yyjson_mut_obj_add_strn(jdoc, uobj, "name",
                                next->name.ptr ? next->name.ptr : "", next->name.len);
    }

    bool prev_masked = node_is_masked(prev);
    bool next_masked = node_is_masked(next);
    if (next_masked) {
        if (!prev_masked) {
            yyjson_mut_obj_add_bool(jdoc, uobj, "masked", true);
        }
    } else {
        if (prev_masked) {
            yyjson_mut_obj_add_bool(jdoc, uobj, "masked", false);
        }
        bool link_changed = ((prev->role == WEBR_ROLE_LINK) != (next->role == WEBR_ROLE_LINK));
        if (prev_masked || !sv_eq(prev->value, next->value) ||
            (link_changed && next->value.len > 0)) {
            const char *field = (next->role == WEBR_ROLE_LINK) ? "href" : "value";
            yyjson_mut_obj_add_strn(jdoc, uobj, field,
                                    next->value.ptr ? next->value.ptr : "", next->value.len);
        }
    }

    if (!sv_eq(prev->text, next->text)) {
        yyjson_mut_obj_add_strn(jdoc, uobj, "text",
                                next->text.ptr ? next->text.ptr : "", next->text.len);
    }
    if (prev->actions != next->actions) {
        yyjson_mut_val *acts = build_actions_arr(jdoc, next->actions);
        if (!acts) {
            return NULL;
        }
        yyjson_mut_obj_add_val(jdoc, uobj, "actions", acts);
    }
    if (prev->states != next->states) {
        yyjson_mut_val *sts = build_states_arr(jdoc, next->states);
        if (!sts) {
            return NULL;
        }
        yyjson_mut_obj_add_val(jdoc, uobj, "states", sts);
    }

    return uobj;
}

webr_status_t webr_apir_serialize_delta_json(const webr_snapshot_t *prev_snap,
                                             const webr_snapshot_t *next_snap,
                                             bool journal_overflow,
                                             webr_buf_t *out_json) {
    if (!next_snap || !out_json) {
        return WEBR_ERR_INVALID_ARG;
    }
    out_json->data = NULL;
    out_json->len  = 0;

    /* 1. Unchanged fast-path */
    if (prev_snap && prev_snap->dom_epoch == next_snap->dom_epoch) {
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
        yyjson_mut_obj_add_str(jdoc, root, "apir_version", "1.0");
        yyjson_mut_obj_add_bool(jdoc, root, "unchanged", true);
        yyjson_mut_obj_add_uint(jdoc, root, "dom_epoch", next_snap->dom_epoch);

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

    /* 2. Mandatory full-snapshot fallbacks */
    if (!prev_snap || journal_overflow || prev_snap->is_feed || next_snap->is_feed) {
        return webr_apir_serialize_json(next_snap, out_json);
    }

    const size_t prev_count = prev_snap->node_count;
    const size_t next_count = next_snap->node_count;

    /* 3. Build open-addressing hash index of prev_snap nodes keyed by 64-bit source_node */
    size_t    ht_cap       = 0;
    uint32_t *ht           = NULL;
    uint8_t  *prev_matched = NULL;
    uint32_t *next_to_prev = NULL;

    if (prev_count > 0) {
        ht_cap = 16u;
        while (ht_cap < prev_count * 2u) {
            ht_cap <<= 1u;
        }
        ht           = (uint32_t *)calloc(ht_cap, sizeof(uint32_t));
        prev_matched = (uint8_t *)calloc(prev_count, sizeof(uint8_t));
        if (!ht || !prev_matched) {
            free(ht);
            free(prev_matched);
            return WEBR_ERR_OOM;
        }
        const size_t mask = ht_cap - 1u;
        for (size_t i = 0; i < prev_count; i++) {
            webr_node_id_t sid = prev_snap->nodes[i].source_node;
            if (sid == WEBR_NODE_ID_NULL) {
                continue;
            }
            size_t pos = hash_node_id(sid) & mask;
            while (ht[pos] != 0u) {
                pos = (pos + 1u) & mask;
            }
            ht[pos] = (uint32_t)(i + 1u);
        }
    }

    if (next_count > 0) {
        next_to_prev = (uint32_t *)malloc(next_count * sizeof(uint32_t));
        if (!next_to_prev) {
            free(ht);
            free(prev_matched);
            return WEBR_ERR_OOM;
        }
    }

    /* 4. Match next_snap nodes to prev_snap nodes & count added / updated / removed */
    size_t added_count   = 0;
    size_t updated_count = 0;
    size_t removed_count = 0;

    const size_t mask = (ht_cap > 0) ? (ht_cap - 1u) : 0u;
    for (size_t j = 0; j < next_count; j++) {
        next_to_prev[j]    = WEBR_INDEX_NONE;
        webr_node_id_t sid = next_snap->nodes[j].source_node;

        if (sid != WEBR_NODE_ID_NULL && ht != NULL) {
            size_t pos = hash_node_id(sid) & mask;
            while (ht[pos] != 0u) {
                uint32_t pidx = ht[pos] - 1u;
                if (prev_snap->nodes[pidx].source_node == sid && !prev_matched[pidx]) {
                    prev_matched[pidx] = 1u;
                    next_to_prev[j]    = pidx;
                    break;
                }
                pos = (pos + 1u) & mask;
            }
        } else if (j == 0 && prev_count > 0 &&
                   prev_snap->nodes[0].source_node == WEBR_NODE_ID_NULL &&
                   !prev_matched[0] &&
                   prev_snap->nodes[0].role == next_snap->nodes[0].role) {
            prev_matched[0] = 1u;
            next_to_prev[0] = 0u;
        }

        if (next_to_prev[j] == WEBR_INDEX_NONE) {
            added_count++;
        } else if (node_changed(&prev_snap->nodes[next_to_prev[j]], &next_snap->nodes[j])) {
            updated_count++;
        }
    }

    for (size_t i = 0; i < prev_count; i++) {
        if (!prev_matched[i]) {
            removed_count++;
        }
    }

    /* 5. Fallback threshold: >= 35% delta ratio falls back to full APIR */
    size_t base_count = (prev_count > next_count) ? prev_count : next_count;
    if (base_count == 0) {
        base_count = 1u;
    }
    uint64_t delta_total = (uint64_t)added_count + (uint64_t)updated_count + (uint64_t)removed_count;
    if (delta_total * 100u >= (uint64_t)base_count * 35u) {
        free(ht);
        free(prev_matched);
        free(next_to_prev);
        return webr_apir_serialize_json(next_snap, out_json);
    }

    /* 6. Serialize compact delta JSON via yyjson */
    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!jdoc) {
        free(ht);
        free(prev_matched);
        free(next_to_prev);
        return WEBR_ERR_OOM;
    }

    yyjson_mut_val *root        = yyjson_mut_obj(jdoc);
    yyjson_mut_val *added_arr   = yyjson_mut_arr(jdoc);
    yyjson_mut_val *updated_arr = yyjson_mut_arr(jdoc);
    yyjson_mut_val *removed_arr = yyjson_mut_arr(jdoc);
    if (!root || !added_arr || !updated_arr || !removed_arr) {
        yyjson_mut_doc_free(jdoc);
        free(ht);
        free(prev_matched);
        free(next_to_prev);
        return WEBR_ERR_OOM;
    }

    yyjson_mut_doc_set_root(jdoc, root);
    yyjson_mut_obj_add_str(jdoc, root, "apir_version", "1.0");
    yyjson_mut_obj_add_str(jdoc, root, "mode", "delta");
    yyjson_mut_obj_add_uint(jdoc, root, "from_epoch", prev_snap->dom_epoch);
    yyjson_mut_obj_add_uint(jdoc, root, "to_epoch", next_snap->dom_epoch);
    yyjson_mut_obj_add_str(jdoc, root, "url", next_snap->url ? next_snap->url : "about:blank");

    bool oom = false;
    for (size_t j = 0; j < next_count && !oom; j++) {
        uint32_t pidx = next_to_prev[j];
        if (pidx == WEBR_INDEX_NONE) {
            yyjson_mut_val *nobj = build_added_node_obj(jdoc, next_snap, &next_snap->nodes[j]);
            if (!nobj || !yyjson_mut_arr_add_val(added_arr, nobj)) {
                oom = true;
            }
        } else if (node_changed(&prev_snap->nodes[pidx], &next_snap->nodes[j])) {
            yyjson_mut_val *uobj = build_updated_node_obj(jdoc, &prev_snap->nodes[pidx],
                                                          &next_snap->nodes[j]);
            if (!uobj || !yyjson_mut_arr_add_val(updated_arr, uobj)) {
                oom = true;
            }
        }
    }

    char ref_buf[24];
    for (size_t i = 0; i < prev_count && !oom; i++) {
        if (!prev_matched[i]) {
            (void)snprintf(ref_buf, sizeof(ref_buf), "n%u", prev_snap->nodes[i].ref_id);
            if (!yyjson_mut_arr_add_strcpy(jdoc, removed_arr, ref_buf)) {
                oom = true;
            }
        }
    }

    free(ht);
    free(prev_matched);
    free(next_to_prev);

    if (oom) {
        yyjson_mut_doc_free(jdoc);
        return WEBR_ERR_OOM;
    }

    yyjson_mut_obj_add_val(jdoc, root, "added", added_arr);
    yyjson_mut_obj_add_val(jdoc, root, "updated", updated_arr);
    yyjson_mut_obj_add_val(jdoc, root, "removed", removed_arr);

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
