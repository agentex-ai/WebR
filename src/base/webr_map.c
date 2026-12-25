#include "webr_base.h"

#include <string.h>

#define WEBR_MAP_INIT_CAP ((size_t)16u)

uint64_t webr_hash_fnv1a64(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t       h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t map_key_hash(const char *key, size_t key_len) {
    uint64_t h = webr_hash_fnv1a64(key, key_len);
    return (h == 0) ? 1ULL : h;
}

static size_t map_probe_dist(size_t idx, uint64_t hash, size_t mask) {
    return (idx - (size_t)(hash & (uint64_t)mask)) & mask;
}

static bool map_key_eq(const webr_map_entry_t *e, uint64_t hash, const char *key, size_t key_len) {
    if (e->hash != hash || e->key_len != key_len) {
        return false;
    }
    return (key_len == 0) || (memcmp(e->key, key, key_len) == 0);
}

static void map_insert_entry_raw(webr_map_entry_t *entries, size_t mask, webr_map_entry_t cur) {
    size_t idx      = (size_t)(cur.hash & (uint64_t)mask);
    size_t cur_dist = 0;
    for (;;) {
        webr_map_entry_t *slot = &entries[idx];
        if (slot->hash == 0) {
            *slot = cur;
            return;
        }
        size_t slot_dist = map_probe_dist(idx, slot->hash, mask);
        if (slot_dist < cur_dist) {
            webr_map_entry_t tmp = *slot;
            *slot                = cur;
            cur                  = tmp;
            cur_dist             = slot_dist;
        }
        idx = (idx + 1u) & mask;
        cur_dist++;
    }
}

static bool map_rehash(webr_map_t *m, size_t new_cap) {
    webr_map_entry_t *next = (webr_map_entry_t *)webr_budget_calloc(m->budget, new_cap, sizeof(webr_map_entry_t));
    if (!next) {
        return false;
    }
    size_t new_mask = new_cap - 1u;
    for (size_t i = 0; i < m->cap; i++) {
        if (m->entries[i].hash != 0) {
            map_insert_entry_raw(next, new_mask, m->entries[i]);
        }
    }
    if (m->entries) {
        webr_budget_free(m->budget, m->entries, m->cap * sizeof(webr_map_entry_t));
    }
    m->entries = next;
    m->cap     = new_cap;
    return true;
}

static webr_map_entry_t *map_find_entry(const webr_map_t *m, uint64_t hash, const char *key, size_t key_len, size_t *out_idx) {
    if (!m || m->cap == 0 || m->count == 0) {
        return NULL;
    }
    size_t mask     = m->cap - 1u;
    size_t idx      = (size_t)(hash & (uint64_t)mask);
    size_t cur_dist = 0;
    for (;;) {
        webr_map_entry_t *slot = &m->entries[idx];
        if (slot->hash == 0) {
            return NULL;
        }
        size_t slot_dist = map_probe_dist(idx, slot->hash, mask);
        if (slot_dist < cur_dist) {
            return NULL;
        }
        if (map_key_eq(slot, hash, key, key_len)) {
            if (out_idx) {
                *out_idx = idx;
            }
            return slot;
        }
        idx = (idx + 1u) & mask;
        cur_dist++;
    }
}

void webr_map_init(webr_map_t *m, webr_budget_t *budget) {
    if (!m) {
        return;
    }
    m->entries = NULL;
    m->cap     = 0;
    m->count   = 0;
    m->budget  = budget;
}

void webr_map_clear(webr_map_t *m) {
    if (!m || !m->entries) {
        return;
    }
    for (size_t i = 0; i < m->cap; i++) {
        if (m->entries[i].hash != 0) {
            webr_budget_free(m->budget, m->entries[i].key, m->entries[i].key_len + 1u);
            m->entries[i].hash    = 0;
            m->entries[i].key     = NULL;
            m->entries[i].key_len = 0;
            m->entries[i].value   = NULL;
        }
    }
    m->count = 0;
}

void webr_map_destroy(webr_map_t *m) {
    if (!m) {
        return;
    }
    webr_map_clear(m);
    if (m->entries) {
        webr_budget_free(m->budget, m->entries, m->cap * sizeof(webr_map_entry_t));
    }
    m->entries = NULL;
    m->cap     = 0;
    m->count   = 0;
}

bool webr_map_set(webr_map_t *m, const char *key, size_t key_len, void *value, void **out_old_value) {
    if (out_old_value) {
        *out_old_value = NULL;
    }
    if (!m || (!key && key_len > 0)) {
        return false;
    }
    if (key_len == SIZE_MAX) {
        return false;
    }

    uint64_t          hash     = map_key_hash(key, key_len);
    webr_map_entry_t *existing = map_find_entry(m, hash, key, key_len, NULL);
    if (existing) {
        if (out_old_value) {
            *out_old_value = existing->value;
        }
        existing->value = value;
        return true;
    }

    /* Resize if load factor would exceed 75% */
    if (m->cap == 0 || (m->count + 1u) * 4u > m->cap * 3u) {
        size_t new_cap = (m->cap == 0) ? WEBR_MAP_INIT_CAP : m->cap * 2u;
        if (new_cap < m->cap) {
            if (m->budget) {
                m->budget->oom_count++;
            }
            return false;
        }
        if (!map_rehash(m, new_cap)) {
            return false;
        }
    }

    char *key_copy = (char *)webr_budget_malloc(m->budget, key_len + 1u);
    if (!key_copy) {
        return false;
    }
    if (key_len > 0) {
        memcpy(key_copy, key, key_len);
    }
    key_copy[key_len] = '\0';

    webr_map_entry_t entry;
    entry.hash    = hash;
    entry.key     = key_copy;
    entry.key_len = key_len;
    entry.value   = value;

    map_insert_entry_raw(m->entries, m->cap - 1u, entry);
    m->count++;
    return true;
}

bool webr_map_get(const webr_map_t *m, const char *key, size_t key_len, void **out_value) {
    if (!m || (!key && key_len > 0)) {
        return false;
    }
    uint64_t          hash  = map_key_hash(key, key_len);
    webr_map_entry_t *entry = map_find_entry(m, hash, key, key_len, NULL);
    if (!entry) {
        return false;
    }
    if (out_value) {
        *out_value = entry->value;
    }
    return true;
}

bool webr_map_del(webr_map_t *m, const char *key, size_t key_len, void **out_old_value) {
    if (out_old_value) {
        *out_old_value = NULL;
    }
    if (!m || (!key && key_len > 0)) {
        return false;
    }
    uint64_t          hash  = map_key_hash(key, key_len);
    size_t            idx   = 0;
    webr_map_entry_t *entry = map_find_entry(m, hash, key, key_len, &idx);
    if (!entry) {
        return false;
    }
    if (out_old_value) {
        *out_old_value = entry->value;
    }

    webr_budget_free(m->budget, entry->key, entry->key_len + 1u);
    m->count--;

    /* Backward-shift deletion: zero tombstones */
    size_t mask = m->cap - 1u;
    size_t next = (idx + 1u) & mask;
    while (m->entries[next].hash != 0) {
        size_t next_dist = map_probe_dist(next, m->entries[next].hash, mask);
        if (next_dist == 0) {
            break;
        }
        m->entries[idx] = m->entries[next];
        idx             = next;
        next            = (next + 1u) & mask;
    }
    m->entries[idx].hash    = 0;
    m->entries[idx].key     = NULL;
    m->entries[idx].key_len = 0;
    m->entries[idx].value   = NULL;
    return true;
}

bool webr_map_set_cstr(webr_map_t *m, const char *key, void *value, void **out_old_value) {
    if (!key) {
        return false;
    }
    return webr_map_set(m, key, strlen(key), value, out_old_value);
}

bool webr_map_get_cstr(const webr_map_t *m, const char *key, void **out_value) {
    if (!key) {
        return false;
    }
    return webr_map_get(m, key, strlen(key), out_value);
}

bool webr_map_del_cstr(webr_map_t *m, const char *key, void **out_old_value) {
    if (!key) {
        return false;
    }
    return webr_map_del(m, key, strlen(key), out_old_value);
}

size_t webr_map_count(const webr_map_t *m) {
    return m ? m->count : 0;
}

void webr_map_iter_init(webr_map_iter_t *it, const webr_map_t *m) {
    if (!it) {
        return;
    }
    it->map = m;
    it->idx = 0;
}

bool webr_map_iter_next(webr_map_iter_t *it, webr_str_view_t *out_key, void **out_value) {
    if (!it || !it->map) {
        return false;
    }
    while (it->idx < it->map->cap) {
        const webr_map_entry_t *e = &it->map->entries[it->idx++];
        if (e->hash != 0) {
            if (out_key) {
                out_key->ptr = e->key;
                out_key->len = e->key_len;
            }
            if (out_value) {
                *out_value = e->value;
            }
            return true;
        }
    }
    return false;
}
