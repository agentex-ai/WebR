#include "webr_base.h"

#include <stdalign.h>
#include <string.h>

static size_t slab_align_up(size_t v, size_t align, bool *overflow) {
    size_t mask = align - 1;
    if (v > SIZE_MAX - mask) {
        *overflow = true;
        return 0;
    }
    *overflow = false;
    return (v + mask) & ~mask;
}

static bool slab_grow_block(webr_slab_t *slab) {
    if (slab->capacity_slots > UINT32_MAX - slab->slots_per_block) {
        if (slab->budget) {
            slab->budget->oom_count++;
        }
        return false;
    }

    /* Grow block pointer directory if needed (existing block data never moves) */
    if (slab->block_count == slab->block_cap) {
        size_t new_cap = (slab->block_cap == 0) ? 4u : slab->block_cap * 2u;
        if (new_cap < slab->block_cap || new_cap > SIZE_MAX / sizeof(webr_slab_block_t *)) {
            if (slab->budget) {
                slab->budget->oom_count++;
            }
            return false;
        }
        size_t old_bytes = slab->block_cap * sizeof(webr_slab_block_t *);
        size_t new_bytes = new_cap * sizeof(webr_slab_block_t *);
        webr_slab_block_t **next_dir = (webr_slab_block_t **)webr_budget_realloc(
            slab->budget, slab->blocks, old_bytes, new_bytes);
        if (!next_dir) {
            return false;
        }
        slab->blocks    = next_dir;
        slab->block_cap = new_cap;
    }

    size_t max_a = alignof(webr_max_align_t);
    if (max_a < sizeof(void *)) {
        max_a = sizeof(void *);
    }

    size_t n = (size_t)slab->slots_per_block;
    if (n > SIZE_MAX / slab->slot_stride) {
        if (slab->budget) {
            slab->budget->oom_count++;
        }
        return false;
    }

    bool   ovf       = false;
    size_t off_data  = slab_align_up(sizeof(webr_slab_block_t), max_a, &ovf);
    if (ovf) {
        return false;
    }
    size_t data_sz = n * slab->slot_stride;
    if (data_sz > SIZE_MAX - off_data) {
        return false;
    }
    size_t off_next = slab_align_up(off_data + data_sz, alignof(uint32_t), &ovf);
    if (ovf || n > SIZE_MAX / sizeof(uint32_t) || n * sizeof(uint32_t) > SIZE_MAX - off_next) {
        return false;
    }
    size_t off_gens = slab_align_up(off_next + n * sizeof(uint32_t), alignof(uint16_t), &ovf);
    if (ovf || n > SIZE_MAX / sizeof(uint16_t) || n * sizeof(uint16_t) > SIZE_MAX - off_gens) {
        return false;
    }
    size_t off_alive = off_gens + n * sizeof(uint16_t);
    if (n > SIZE_MAX - off_alive) {
        return false;
    }
    size_t total = off_alive + n;

    uint8_t *raw = (uint8_t *)webr_budget_calloc(slab->budget, 1, total);
    if (!raw) {
        return false;
    }

    webr_slab_block_t *blk = (webr_slab_block_t *)raw;
    blk->data       = raw + off_data;
    blk->next_free  = (uint32_t *)(raw + off_next);
    blk->gens       = (uint16_t *)(raw + off_gens);
    blk->alive      = raw + off_alive;
    blk->alloc_size = total;

    slab->blocks[slab->block_count++] = blk;
    slab->capacity_slots += slab->slots_per_block;
    return true;
}

void webr_slab_init(webr_slab_t *slab, size_t slot_size, uint32_t slots_per_block, webr_budget_t *budget) {
    if (!slab) {
        return;
    }
    size_t max_a = alignof(webr_max_align_t);
    if (max_a < sizeof(void *)) {
        max_a = sizeof(void *);
    }
    size_t effective_size = (slot_size > 0) ? slot_size : 1u;
    bool   ovf            = false;
    size_t stride         = slab_align_up(effective_size, max_a, &ovf);

    slab->blocks          = NULL;
    slab->block_count     = 0;
    slab->block_cap       = 0;
    slab->slot_size       = effective_size;
    slab->slot_stride     = ovf ? effective_size : stride;
    slab->slots_per_block = (slots_per_block > 0) ? slots_per_block : WEBR_SLAB_DEFAULT_BLOCK_SLOTS;
    slab->capacity_slots  = 0;
    slab->bump_next       = 0;
    slab->free_head       = 0;
    slab->live_count      = 0;
    slab->budget          = budget;
}

void *webr_slab_alloc(webr_slab_t *slab, uint16_t doc_seq, webr_node_id_t *out_id) {
    if (out_id) {
        *out_id = WEBR_NODE_ID_NULL;
    }
    if (!slab) {
        return NULL;
    }

    uint32_t slot_idx = 0;
    if (slab->free_head != 0) {
        slot_idx = slab->free_head;
        uint32_t zero_idx  = slot_idx - 1u;
        uint32_t blk_idx   = zero_idx / slab->slots_per_block;
        uint32_t local_idx = zero_idx % slab->slots_per_block;
        slab->free_head    = slab->blocks[blk_idx]->next_free[local_idx];
        slab->blocks[blk_idx]->next_free[local_idx] = 0;
    } else {
        if (slab->bump_next >= slab->capacity_slots) {
            if (!slab_grow_block(slab)) {
                return NULL;
            }
        }
        slab->bump_next++;
        slot_idx = slab->bump_next; /* 1-based */
    }

    uint32_t           zero_idx  = slot_idx - 1u;
    uint32_t           blk_idx   = zero_idx / slab->slots_per_block;
    uint32_t           local_idx = zero_idx % slab->slots_per_block;
    webr_slab_block_t *blk       = slab->blocks[blk_idx];

    if (blk->gens[local_idx] == 0) {
        blk->gens[local_idx] = 1u;
    }
    blk->alive[local_idx] = 1u;
    slab->live_count++;

    void *ptr = blk->data + (size_t)local_idx * slab->slot_stride;
    memset(ptr, 0, slab->slot_size);

    if (out_id) {
        *out_id = webr_node_id_make(doc_seq, blk->gens[local_idx], slot_idx);
    }
    return ptr;
}

void *webr_slab_get_slot(const webr_slab_t *slab, uint32_t slot_idx) {
    if (!slab || slot_idx == 0) {
        return NULL;
    }
    uint32_t zero_idx = slot_idx - 1u;
    if (zero_idx >= slab->bump_next) {
        return NULL;
    }
    uint32_t           blk_idx   = zero_idx / slab->slots_per_block;
    uint32_t           local_idx = zero_idx % slab->slots_per_block;
    webr_slab_block_t *blk       = slab->blocks[blk_idx];
    if (!blk->alive[local_idx]) {
        return NULL;
    }
    return blk->data + (size_t)local_idx * slab->slot_stride;
}

void *webr_slab_resolve(const webr_slab_t *slab, uint16_t expected_doc_seq, webr_node_id_t id) {
    if (!slab || id == WEBR_NODE_ID_NULL) {
        return NULL;
    }
    if (webr_node_id_doc_seq(id) != expected_doc_seq) {
        return NULL;
    }
    uint32_t slot_idx = webr_node_id_slot(id);
    if (slot_idx == 0) {
        return NULL;
    }
    uint32_t zero_idx = slot_idx - 1u;
    if (zero_idx >= slab->bump_next) {
        return NULL;
    }
    uint32_t           blk_idx   = zero_idx / slab->slots_per_block;
    uint32_t           local_idx = zero_idx % slab->slots_per_block;
    webr_slab_block_t *blk       = slab->blocks[blk_idx];
    if (!blk->alive[local_idx]) {
        return NULL;
    }
    if (blk->gens[local_idx] != webr_node_id_gen(id)) {
        return NULL;
    }
    return blk->data + (size_t)local_idx * slab->slot_stride;
}

uint16_t webr_slab_slot_gen(const webr_slab_t *slab, uint32_t slot_idx) {
    if (!slab || slot_idx == 0) {
        return 0;
    }
    uint32_t zero_idx = slot_idx - 1u;
    if (zero_idx >= slab->bump_next) {
        return 0;
    }
    uint32_t blk_idx   = zero_idx / slab->slots_per_block;
    uint32_t local_idx = zero_idx % slab->slots_per_block;
    return slab->blocks[blk_idx]->gens[local_idx];
}

static bool slab_free_internal(webr_slab_t *slab, uint32_t slot_idx, bool check_gen, uint16_t expected_gen) {
    if (!slab || slot_idx == 0) {
        return false;
    }
    uint32_t zero_idx = slot_idx - 1u;
    if (zero_idx >= slab->bump_next) {
        return false;
    }
    uint32_t           blk_idx   = zero_idx / slab->slots_per_block;
    uint32_t           local_idx = zero_idx % slab->slots_per_block;
    webr_slab_block_t *blk       = slab->blocks[blk_idx];
    if (!blk->alive[local_idx]) {
        return false;
    }
    if (check_gen && blk->gens[local_idx] != expected_gen) {
        return false;
    }

    blk->alive[local_idx] = 0u;
    uint16_t next_gen     = (uint16_t)(blk->gens[local_idx] + 1u);
    blk->gens[local_idx]  = (next_gen == 0) ? 1u : next_gen;

    blk->next_free[local_idx] = slab->free_head;
    slab->free_head           = slot_idx;
    if (slab->live_count > 0) {
        slab->live_count--;
    }
    return true;
}

bool webr_slab_free_id(webr_slab_t *slab, uint16_t expected_doc_seq, webr_node_id_t id) {
    if (!slab || id == WEBR_NODE_ID_NULL) {
        return false;
    }
    if (webr_node_id_doc_seq(id) != expected_doc_seq) {
        return false;
    }
    return slab_free_internal(slab, webr_node_id_slot(id), true, webr_node_id_gen(id));
}

bool webr_slab_free_slot(webr_slab_t *slab, uint32_t slot_idx) {
    return slab_free_internal(slab, slot_idx, false, 0);
}

size_t webr_slab_live_count(const webr_slab_t *slab) {
    return slab ? slab->live_count : 0;
}

void webr_slab_destroy(webr_slab_t *slab) {
    if (!slab) {
        return;
    }
    for (size_t i = 0; i < slab->block_count; i++) {
        webr_slab_block_t *blk = slab->blocks[i];
        if (blk) {
            webr_budget_free(slab->budget, blk, blk->alloc_size);
        }
    }
    if (slab->blocks) {
        webr_budget_free(slab->budget, slab->blocks, slab->block_cap * sizeof(webr_slab_block_t *));
    }
    slab->blocks         = NULL;
    slab->block_count    = 0;
    slab->block_cap      = 0;
    slab->capacity_slots = 0;
    slab->bump_next      = 0;
    slab->free_head      = 0;
    slab->live_count     = 0;
}
