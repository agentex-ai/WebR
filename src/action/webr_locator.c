#include "action/webr_action.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yyjson.h>

/* ==========================================================================
 * WebR Action Target Locator & Actionability Pre-Check (RFC-0003 §4.1)
 * ========================================================================== */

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

/* Case-insensitive ASCII substring search (non-ASCII UTF-8 bytes matched literally) */
static bool ascii_icontains(const char *hay, size_t hay_len,
                            const char *needle, size_t needle_len) {
    if (needle_len == 0) {
        return true;
    }
    if (!hay || !needle || needle_len > hay_len) {
        return false;
    }
    size_t limit = hay_len - needle_len;
    for (size_t i = 0; i <= limit; i++) {
        bool match = true;
        for (size_t j = 0; j < needle_len; j++) {
            unsigned char hc = (unsigned char)hay[i + j];
            unsigned char nc = (unsigned char)needle[j];
            if (hc >= 'A' && hc <= 'Z') {
                hc = (unsigned char)(hc + ('a' - 'A'));
            }
            if (nc >= 'A' && nc <= 'Z') {
                nc = (unsigned char)(nc + ('a' - 'A'));
            }
            if (hc != nc) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

static void free_temp_snapshot(webr_snapshot_t *snap) {
    if (!snap) {
        return;
    }
    if (snap->nodes) {
        webr_budget_free(&snap->budget, snap->nodes, snap->node_cap * sizeof(webr_agent_node_t));
    }
    webr_arena_destroy(&snap->arena);
    free(snap);
}

static webr_status_t build_temp_snapshot(webr_document_t *doc, webr_snapshot_t **out_snap) {
    webr_snapshot_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.mode                    = "full";
    opts.max_nodes               = 4096u;
    opts.max_text_chars          = 32000u;
    opts.include_forms           = false;
    opts.include_structured_data = false;
    opts.include_tools           = false;
    return webr_apir_build(doc, doc->base_url, 200, 0, &opts, out_snap);
}

static bool snap_is_descendant_of(const webr_snapshot_t *snap, size_t node_idx, size_t anc_idx) {
    if (!snap || node_idx >= snap->node_count || anc_idx >= snap->node_count) {
        return false;
    }
    uint32_t cur   = snap->nodes[node_idx].parent_idx;
    size_t   guard = 0;
    while (cur != WEBR_INDEX_NONE && cur < snap->node_count && guard < snap->node_count) {
        if ((size_t)cur == anc_idx) {
            return true;
        }
        cur = snap->nodes[cur].parent_idx;
        guard++;
    }
    return false;
}

static char *build_ambiguous_detail_json(const webr_snapshot_t *snap,
                                         const size_t *matches, size_t match_count) {
    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!jdoc) {
        return NULL;
    }
    yyjson_mut_val *root = yyjson_mut_obj(jdoc);
    yyjson_mut_doc_set_root(jdoc, root);

    yyjson_mut_obj_add_uint(jdoc, root, "match_count", (uint64_t)match_count);
    yyjson_mut_val *cands = yyjson_mut_arr(jdoc);
    size_t          limit = (match_count < 16u) ? match_count : 16u;
    char            rbuf[24];
    for (size_t i = 0; i < limit; i++) {
        const webr_agent_node_t *n = &snap->nodes[matches[i]];
        yyjson_mut_val          *c = yyjson_mut_obj(jdoc);
        (void)snprintf(rbuf, sizeof(rbuf), "n%u", n->ref_id);
        yyjson_mut_obj_add_strcpy(jdoc, c, "ref", rbuf);
        yyjson_mut_obj_add_str(jdoc, c, "role", webr_role_to_str(n->role));
        if (n->name.ptr && n->name.len > 0) {
            yyjson_mut_obj_add_strn(jdoc, c, "name", n->name.ptr, n->name.len);
        }
        yyjson_mut_arr_add_val(cands, c);
    }
    yyjson_mut_obj_add_val(jdoc, root, "candidates", cands);

    size_t jlen = 0;
    char  *jstr = yyjson_mut_write(jdoc, 0, &jlen);
    yyjson_mut_doc_free(jdoc);
    return jstr;
}

webr_status_t webr_locator_resolve(webr_document_t *doc, const webr_snapshot_t *last_snap,
                                   const webr_locator_t *loc, webr_node_id_t *out_id,
                                   webr_err_state_t *err) {
    if (!doc || !loc || !out_id) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "invalid argument to webr_locator_resolve");
        return WEBR_ERR_INVALID_ARG;
    }
    *out_id = WEBR_NODE_ID_NULL;

    /* ----------------------------------------------------------------------
     * 1. Stable Ref Locator ("ref": "n42")
     * ---------------------------------------------------------------------- */
    if (loc->kind == WEBR_LOC_REF) {
        if (loc->ref_id == 0) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "ref_id must be >= 1");
            return WEBR_ERR_INVALID_ARG;
        }

        webr_snapshot_t       *tmp_snap = NULL;
        const webr_snapshot_t *snap     = last_snap;
        if (!snap) {
            webr_status_t bst = build_temp_snapshot(doc, &tmp_snap);
            if (bst != WEBR_OK) {
                webr_err_set(err, bst, "failed to build fallback snapshot for ref lookup");
                return bst;
            }
            snap = tmp_snap;
        }

        size_t idx = webr_snapshot_find_by_ref(snap, loc->ref_id);
        if (idx == SIZE_MAX || idx >= snap->node_count) {
            free_temp_snapshot(tmp_snap);
            webr_err_setf(err, WEBR_ERR_NOT_FOUND, "ref n%u not found in snapshot", loc->ref_id);
            return WEBR_ERR_NOT_FOUND;
        }

        webr_node_id_t nid = snap->nodes[idx].source_node;
        free_temp_snapshot(tmp_snap);

        webr_node_slot_t *slot = webr_doc_resolve_id(doc, nid);
        if (!slot || !slot->lxb_node || !(slot->flags & WEBR_NF_IN_TREE)) {
            webr_err_setf(err, WEBR_ERR_STALE_NODE,
                          "ref n%u refers to a stale or detached node", loc->ref_id);
            return WEBR_ERR_STALE_NODE;
        }

        *out_id = nid;
        return WEBR_OK;
    }

    /* ----------------------------------------------------------------------
     * 2. Semantic Locator ({ role, name, exact, nth, within_ref })
     * ---------------------------------------------------------------------- */
    if (loc->kind == WEBR_LOC_SEMANTIC) {
        if (!loc->has_role && (!loc->name || loc->name_len == 0)) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG,
                         "semantic locator requires at least role or name");
            return WEBR_ERR_INVALID_ARG;
        }

        webr_snapshot_t       *tmp_snap = NULL;
        const webr_snapshot_t *snap     = last_snap;
        if (!snap) {
            webr_status_t bst = build_temp_snapshot(doc, &tmp_snap);
            if (bst != WEBR_OK) {
                webr_err_set(err, bst, "failed to build snapshot for semantic locator");
                return bst;
            }
            snap = tmp_snap;
        }

        size_t within_idx = SIZE_MAX;
        if (loc->within_ref > 0) {
            within_idx = webr_snapshot_find_by_ref(snap, loc->within_ref);
            if (within_idx == SIZE_MAX || within_idx >= snap->node_count) {
                free_temp_snapshot(tmp_snap);
                webr_err_setf(err, WEBR_ERR_NOT_FOUND,
                              "within_ref n%u not found in snapshot", loc->within_ref);
                return WEBR_ERR_NOT_FOUND;
            }
        }

        size_t *matches     = NULL;
        size_t  match_count = 0;
        size_t  match_cap   = 0;

        for (size_t i = 0; i < snap->node_count; i++) {
            const webr_agent_node_t *n = &snap->nodes[i];
            if (within_idx != SIZE_MAX && !snap_is_descendant_of(snap, i, within_idx)) {
                continue;
            }
            if (loc->has_role && n->role != loc->role) {
                continue;
            }
            if (loc->name && loc->name_len > 0) {
                webr_str_view_t cand = (n->name.ptr && n->name.len > 0) ? n->name : n->text;
                if (!cand.ptr || cand.len == 0) {
                    continue;
                }
                bool name_ok = false;
                if (loc->exact) {
                    name_ok = (cand.len == loc->name_len) &&
                              (memcmp(cand.ptr, loc->name, loc->name_len) == 0);
                } else {
                    name_ok = ascii_icontains(cand.ptr, cand.len, loc->name, loc->name_len);
                }
                if (!name_ok) {
                    continue;
                }
            }

            if (match_count == match_cap) {
                size_t  new_cap = (match_cap == 0) ? 8u : (match_cap * 2u);
                size_t *next    = (size_t *)realloc(matches, new_cap * sizeof(size_t));
                if (!next) {
                    free(matches);
                    free_temp_snapshot(tmp_snap);
                    webr_err_set(err, WEBR_ERR_OOM, "OOM collecting semantic locator matches");
                    return WEBR_ERR_OOM;
                }
                matches   = next;
                match_cap = new_cap;
            }
            matches[match_count++] = i;
        }

        if (match_count == 0) {
            free(matches);
            free_temp_snapshot(tmp_snap);
            webr_err_set(err, WEBR_ERR_NOT_FOUND, "semantic locator matched zero nodes");
            return WEBR_ERR_NOT_FOUND;
        }

        size_t chosen_idx = 0;
        if (loc->nth >= 0) {
            if ((size_t)loc->nth >= match_count) {
                free(matches);
                free_temp_snapshot(tmp_snap);
                webr_err_setf(err, WEBR_ERR_NOT_FOUND,
                              "semantic locator nth=%d out of range (matched %zu)",
                              loc->nth, match_count);
                return WEBR_ERR_NOT_FOUND;
            }
            chosen_idx = matches[(size_t)loc->nth];
        } else {
            if (match_count > 1u) {
                char *detail = build_ambiguous_detail_json(snap, matches, match_count);
                webr_err_set_ex(err, WEBR_ERR_AMBIGUOUS_TARGET, WEBR_ESC_NONE, 0,
                                "semantic locator matched multiple nodes; specify nth or within_ref",
                                detail);
                free(detail);
                free(matches);
                free_temp_snapshot(tmp_snap);
                return WEBR_ERR_AMBIGUOUS_TARGET;
            }
            chosen_idx = matches[0];
        }

        webr_node_id_t nid = snap->nodes[chosen_idx].source_node;
        free(matches);
        free_temp_snapshot(tmp_snap);

        webr_node_slot_t *slot = webr_doc_resolve_id(doc, nid);
        if (!slot || !slot->lxb_node || !(slot->flags & WEBR_NF_IN_TREE)) {
            webr_err_set(err, WEBR_ERR_STALE_NODE,
                         "semantic locator resolved to a stale or detached node");
            return WEBR_ERR_STALE_NODE;
        }

        *out_id = nid;
        return WEBR_OK;
    }

    /* ----------------------------------------------------------------------
     * 3. CSS Selector Locator ("selector": "form button[type=submit]")
     * ---------------------------------------------------------------------- */
    if (loc->kind == WEBR_LOC_SELECTOR) {
        if (!loc->selector || loc->selector_len == 0) {
            webr_err_set(err, WEBR_ERR_INVALID_ARG, "CSS selector locator must be non-empty");
            return WEBR_ERR_INVALID_ARG;
        }

        lxb_dom_node_t *scope = NULL;
        if (loc->within_ref > 0) {
            webr_locator_t ref_loc;
            memset(&ref_loc, 0, sizeof(ref_loc));
            ref_loc.kind   = WEBR_LOC_REF;
            ref_loc.ref_id = loc->within_ref;
            webr_node_id_t scope_id = WEBR_NODE_ID_NULL;
            webr_status_t  rst      = webr_locator_resolve(doc, last_snap, &ref_loc, &scope_id, err);
            if (rst != WEBR_OK) {
                return rst;
            }
            webr_node_slot_t *scope_slot = webr_doc_resolve_id(doc, scope_id);
            if (!scope_slot || !scope_slot->lxb_node) {
                webr_err_set(err, WEBR_ERR_STALE_NODE, "within_ref scope node is stale");
                return WEBR_ERR_STALE_NODE;
            }
            scope = scope_slot->lxb_node;
        }

        webr_node_id_t found_id = WEBR_NODE_ID_NULL;
        webr_status_t  qst      = webr_dom_query_selector(doc, scope, loc->selector,
                                                          loc->selector_len, &found_id);
        if (qst != WEBR_OK) {
            if (qst == WEBR_ERR_NOT_FOUND) {
                webr_err_set(err, WEBR_ERR_NOT_FOUND, "CSS selector matched no element");
            } else {
                webr_err_set(err, qst, "CSS selector query failed");
            }
            return qst;
        }

        webr_node_slot_t *slot = webr_doc_resolve_id(doc, found_id);
        if (!slot || !slot->lxb_node || !(slot->flags & WEBR_NF_IN_TREE)) {
            webr_err_set(err, WEBR_ERR_STALE_NODE, "CSS selector resolved to a stale node");
            return WEBR_ERR_STALE_NODE;
        }

        *out_id = found_id;
        return WEBR_OK;
    }

    webr_err_set(err, WEBR_ERR_INVALID_ARG, "unknown locator kind");
    return WEBR_ERR_INVALID_ARG;
}

webr_status_t webr_action_check_actionable(webr_document_t *doc, webr_node_id_t node_id,
                                           webr_err_state_t *err) {
    if (!doc) {
        webr_err_set(err, WEBR_ERR_INVALID_ARG, "null document in actionability check");
        return WEBR_ERR_INVALID_ARG;
    }

    webr_node_slot_t *slot = webr_doc_resolve_id(doc, node_id);
    if (!slot || !slot->lxb_node) {
        webr_err_set(err, WEBR_ERR_STALE_NODE, "target node handle is stale or invalid");
        return WEBR_ERR_STALE_NODE;
    }

    if (!(slot->flags & WEBR_NF_IN_TREE)) {
        webr_err_set(err, WEBR_ERR_STALE_NODE, "target node is not attached to the document tree");
        return WEBR_ERR_STALE_NODE;
    }

    if (slot->lxb_node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        lxb_dom_element_t *el = lxb_dom_interface_element(slot->lxb_node);
        /* Check inert before visibility because Min-Style also marks inert as semantic_hidden */
        if (webr_dom_is_inert(el)) {
            webr_err_set(err, WEBR_ERR_DISABLED, "target element is inert");
            return WEBR_ERR_DISABLED;
        }
    }

    if (!webr_style_is_visible(doc, slot)) {
        webr_err_set(err, WEBR_ERR_NOT_VISIBLE, "target node is hidden or not visible");
        return WEBR_ERR_NOT_VISIBLE;
    }

    if (webr_style_is_pointer_none(doc, slot)) {
        webr_err_set(err, WEBR_ERR_NOT_VISIBLE, "target node has pointer-events: none");
        return WEBR_ERR_NOT_VISIBLE;
    }

    if (slot->lxb_node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        lxb_dom_element_t *el = lxb_dom_interface_element(slot->lxb_node);
        if (webr_dom_is_disabled(el)) {
            webr_err_set(err, WEBR_ERR_DISABLED, "target element is disabled");
            return WEBR_ERR_DISABLED;
        }
        webr_str_view_t ad = webr_dom_get_attr(el, "aria-disabled");
        if (ad.ptr && ascii_ieq(ad.ptr, ad.len, "true")) {
            webr_err_set(err, WEBR_ERR_DISABLED, "target element has aria-disabled=true");
            return WEBR_ERR_DISABLED;
        }
    }

    return WEBR_OK;
}
