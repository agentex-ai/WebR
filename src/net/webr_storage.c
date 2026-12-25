#ifndef _GNU_SOURCE
#  define _GNU_SOURCE
#endif

#include "net/webr_net.h"

#include <stdlib.h>
#include <string.h>

#include <yyjson.h>

/* ==========================================================================
 * Origin-Partitioned Storage (RFC-0004 §2.2)
 * ========================================================================== */

#define WEBR_STORAGE_DEFAULT_QUOTA ((size_t)5u * 1024u * 1024u) /* 5 MiB per origin */

typedef struct webr_storage_val {
    size_t len;
    char   data[];
} webr_storage_val_t;

typedef struct webr_origin_store {
    webr_map_t kv;
    size_t     used_bytes;
} webr_origin_store_t;

struct webr_storage {
    webr_budget_t *budget;
    size_t         max_bytes_per_origin;
    webr_map_t     origins; /* origin -> webr_origin_store_t* */
};

static void free_origin_store(webr_storage_t *st, webr_origin_store_t *orig) {
    if (!orig) {
        return;
    }
    webr_map_iter_t it;
    webr_map_iter_init(&it, &orig->kv);
    webr_str_view_t key = { NULL, 0 };
    void           *val = NULL;
    while (webr_map_iter_next(&it, &key, &val)) {
        webr_storage_val_t *sv = (webr_storage_val_t *)val;
        if (sv) {
            webr_budget_free(st->budget, sv, sizeof(webr_storage_val_t) + sv->len + 1u);
        }
    }
    webr_map_destroy(&orig->kv);
    webr_budget_free(st->budget, orig, sizeof(webr_origin_store_t));
}

webr_storage_t *webr_storage_create(webr_budget_t *budget, size_t max_bytes_per_origin) {
    webr_storage_t *st = (webr_storage_t *)webr_budget_calloc(
        budget, 1u, sizeof(webr_storage_t));
    if (!st) {
        return NULL;
    }
    st->budget               = budget;
    st->max_bytes_per_origin = (max_bytes_per_origin > 0)
                                   ? max_bytes_per_origin
                                   : WEBR_STORAGE_DEFAULT_QUOTA;
    webr_map_init(&st->origins, budget);
    return st;
}

void webr_storage_destroy(webr_storage_t *st) {
    if (!st) {
        return;
    }
    webr_map_iter_t it;
    webr_map_iter_init(&it, &st->origins);
    webr_str_view_t key = { NULL, 0 };
    void           *val = NULL;
    while (webr_map_iter_next(&it, &key, &val)) {
        free_origin_store(st, (webr_origin_store_t *)val);
    }
    webr_map_destroy(&st->origins);
    webr_budget_free(st->budget, st, sizeof(webr_storage_t));
}

bool webr_storage_get(const webr_storage_t *st, const char *origin, const char *key,
                      webr_str_view_t *out_val) {
    if (!st || !origin || !key) {
        return false;
    }
    void *orig_ptr = NULL;
    if (!webr_map_get_cstr(&st->origins, origin, &orig_ptr) || !orig_ptr) {
        return false;
    }
    const webr_origin_store_t *orig = (const webr_origin_store_t *)orig_ptr;
    void                      *vptr = NULL;
    if (!webr_map_get_cstr(&orig->kv, key, &vptr) || !vptr) {
        return false;
    }
    const webr_storage_val_t *sv = (const webr_storage_val_t *)vptr;
    if (out_val) {
        out_val->ptr = sv->data;
        out_val->len = sv->len;
    }
    return true;
}

webr_status_t webr_storage_set(webr_storage_t *st, const char *origin, const char *key,
                               const char *val, size_t val_len) {
    if (!st || !origin || origin[0] == '\0' || !key || (!val && val_len > 0)) {
        return WEBR_ERR_INVALID_ARG;
    }

    size_t key_len = strlen(key);
    if (val_len > SIZE_MAX - key_len || val_len > SIZE_MAX - sizeof(webr_storage_val_t) - 1u) {
        return WEBR_ERR_RESOURCE_LIMIT;
    }
    size_t entry_bytes = key_len + val_len;

    void                *orig_ptr = NULL;
    webr_origin_store_t *orig     = NULL;
    bool                 created_orig = false;

    if (webr_map_get_cstr(&st->origins, origin, &orig_ptr) && orig_ptr) {
        orig = (webr_origin_store_t *)orig_ptr;
    } else {
        if (entry_bytes > st->max_bytes_per_origin) {
            return WEBR_ERR_RESOURCE_LIMIT;
        }
        orig = (webr_origin_store_t *)webr_budget_calloc(
            st->budget, 1u, sizeof(webr_origin_store_t));
        if (!orig) {
            return WEBR_ERR_OOM;
        }
        webr_map_init(&orig->kv, st->budget);
        if (!webr_map_set_cstr(&st->origins, origin, orig, NULL)) {
            webr_map_destroy(&orig->kv);
            webr_budget_free(st->budget, orig, sizeof(webr_origin_store_t));
            return WEBR_ERR_OOM;
        }
        created_orig = true;
    }

    void               *old_ptr   = NULL;
    webr_storage_val_t *old_sv    = NULL;
    size_t              old_bytes = 0;
    if (webr_map_get_cstr(&orig->kv, key, &old_ptr) && old_ptr) {
        old_sv    = (webr_storage_val_t *)old_ptr;
        old_bytes = key_len + old_sv->len;
    }

    size_t base_bytes = (orig->used_bytes >= old_bytes) ? (orig->used_bytes - old_bytes) : 0u;
    if (entry_bytes > st->max_bytes_per_origin ||
        base_bytes > st->max_bytes_per_origin - entry_bytes) {
        if (created_orig) {
            webr_storage_clear_origin(st, origin);
        }
        return WEBR_ERR_RESOURCE_LIMIT;
    }

    webr_storage_val_t *sv = (webr_storage_val_t *)webr_budget_malloc(
        st->budget, sizeof(webr_storage_val_t) + val_len + 1u);
    if (!sv) {
        if (created_orig) {
            webr_storage_clear_origin(st, origin);
        }
        return WEBR_ERR_OOM;
    }
    sv->len = val_len;
    if (val_len > 0) {
        memcpy(sv->data, val, val_len);
    }
    sv->data[val_len] = '\0';

    void *prev = NULL;
    if (!webr_map_set(&orig->kv, key, key_len, sv, &prev)) {
        webr_budget_free(st->budget, sv, sizeof(webr_storage_val_t) + val_len + 1u);
        if (created_orig) {
            webr_storage_clear_origin(st, origin);
        }
        return WEBR_ERR_OOM;
    }

    if (prev) {
        webr_storage_val_t *prev_sv = (webr_storage_val_t *)prev;
        webr_budget_free(st->budget, prev_sv, sizeof(webr_storage_val_t) + prev_sv->len + 1u);
    }
    orig->used_bytes = base_bytes + entry_bytes;
    return WEBR_OK;
}

bool webr_storage_remove(webr_storage_t *st, const char *origin, const char *key) {
    if (!st || !origin || !key) {
        return false;
    }
    void *orig_ptr = NULL;
    if (!webr_map_get_cstr(&st->origins, origin, &orig_ptr) || !orig_ptr) {
        return false;
    }
    webr_origin_store_t *orig = (webr_origin_store_t *)orig_ptr;
    void                *old  = NULL;
    size_t               klen = strlen(key);
    if (!webr_map_del(&orig->kv, key, klen, &old)) {
        return false;
    }
    if (old) {
        webr_storage_val_t *sv    = (webr_storage_val_t *)old;
        size_t              bytes = klen + sv->len;
        orig->used_bytes = (orig->used_bytes >= bytes) ? (orig->used_bytes - bytes) : 0u;
        webr_budget_free(st->budget, sv, sizeof(webr_storage_val_t) + sv->len + 1u);
    }
    return true;
}

void webr_storage_clear_origin(webr_storage_t *st, const char *origin) {
    if (!st || !origin) {
        return;
    }
    void *orig_ptr = NULL;
    if (webr_map_del_cstr(&st->origins, origin, &orig_ptr) && orig_ptr) {
        free_origin_store(st, (webr_origin_store_t *)orig_ptr);
    }
}

size_t webr_storage_origin_count(const webr_storage_t *st, const char *origin) {
    if (!st || !origin) {
        return 0u;
    }
    void *orig_ptr = NULL;
    if (!webr_map_get_cstr(&st->origins, origin, &orig_ptr) || !orig_ptr) {
        return 0u;
    }
    const webr_origin_store_t *orig = (const webr_origin_store_t *)orig_ptr;
    return webr_map_count(&orig->kv);
}

webr_status_t webr_storage_export_json(const webr_storage_t *st, webr_buf_t *out_json) {
    if (!st || !out_json) {
        return WEBR_ERR_INVALID_ARG;
    }
    out_json->data = NULL;
    out_json->len  = 0;

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return WEBR_ERR_OOM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);

    webr_map_iter_t orig_it;
    webr_map_iter_init(&orig_it, &st->origins);
    webr_str_view_t orig_key = { NULL, 0 };
    void           *orig_val = NULL;

    while (webr_map_iter_next(&orig_it, &orig_key, &orig_val)) {
        const webr_origin_store_t *orig = (const webr_origin_store_t *)orig_val;
        if (!orig || webr_map_count(&orig->kv) == 0) {
            continue;
        }
        yyjson_mut_val *kv_obj = yyjson_mut_obj(doc);
        webr_map_iter_t kv_it;
        webr_map_iter_init(&kv_it, &orig->kv);
        webr_str_view_t k = { NULL, 0 };
        void           *v = NULL;
        while (webr_map_iter_next(&kv_it, &k, &v)) {
            const webr_storage_val_t *sv = (const webr_storage_val_t *)v;
            yyjson_mut_val *jk = yyjson_mut_strn(doc, k.ptr, k.len);
            yyjson_mut_val *jv = yyjson_mut_strn(doc, sv->data, sv->len);
            yyjson_mut_obj_add(kv_obj, jk, jv);
        }
        yyjson_mut_val *jo = yyjson_mut_strn(doc, orig_key.ptr, orig_key.len);
        yyjson_mut_obj_add(root, jo, kv_obj);
    }

    size_t out_len = 0;
    char  *str     = yyjson_mut_write(doc, 0, &out_len);
    yyjson_mut_doc_free(doc);
    if (!str) {
        return WEBR_ERR_OOM;
    }

    out_json->data = str;
    out_json->len  = out_len;
    return WEBR_OK;
}

webr_status_t webr_storage_import_json(webr_storage_t *st, const char *json, size_t len) {
    if (!st || !json || len == 0) {
        return WEBR_ERR_INVALID_ARG;
    }

    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) {
        return WEBR_ERR_INVALID_ARG;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        return WEBR_ERR_INVALID_ARG;
    }

    webr_status_t status = WEBR_OK;
    size_t        oidx   = 0;
    size_t        omax   = 0;
    yyjson_val   *okey   = NULL;
    yyjson_val   *oval   = NULL;

    yyjson_obj_foreach(root, oidx, omax, okey, oval) {
        if (!yyjson_is_str(okey) || !yyjson_is_obj(oval)) {
            continue;
        }
        const char *origin = yyjson_get_str(okey);
        if (!origin || origin[0] == '\0') {
            continue;
        }

        size_t      kidx = 0;
        size_t      kmax = 0;
        yyjson_val *k    = NULL;
        yyjson_val *v    = NULL;
        yyjson_obj_foreach(oval, kidx, kmax, k, v) {
            if (!yyjson_is_str(k) || !yyjson_is_str(v)) {
                continue;
            }
            status = webr_storage_set(st, origin, yyjson_get_str(k),
                                      yyjson_get_str(v), yyjson_get_len(v));
            if (status != WEBR_OK) {
                yyjson_doc_free(doc);
                return status;
            }
        }
    }

    yyjson_doc_free(doc);
    return WEBR_OK;
}
