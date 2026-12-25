#include "webr_base.h"

#include <stdalign.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * Memory Budget Enforcer
 * ========================================================================== */

void webr_budget_init(webr_budget_t *b, size_t limit_bytes) {
    if (!b) {
        return;
    }
    b->used_bytes  = 0;
    b->peak_bytes  = 0;
    b->limit_bytes = limit_bytes;
    b->alloc_count = 0;
    b->oom_count   = 0;
}

bool webr_budget_try_reserve(webr_budget_t *b, size_t bytes) {
    if (!b) {
        return true;
    }
    if (bytes > SIZE_MAX - b->used_bytes) {
        b->oom_count++;
        return false;
    }
    size_t next = b->used_bytes + bytes;
    if (b->limit_bytes > 0 && next > b->limit_bytes) {
        b->oom_count++;
        return false;
    }
    b->used_bytes = next;
    if (next > b->peak_bytes) {
        b->peak_bytes = next;
    }
    b->alloc_count++;
    return true;
}

void webr_budget_release(webr_budget_t *b, size_t bytes) {
    if (!b) {
        return;
    }
    if (bytes >= b->used_bytes) {
        b->used_bytes = 0;
    } else {
        b->used_bytes -= bytes;
    }
}

void *webr_budget_malloc(webr_budget_t *b, size_t size) {
    if (size == 0) {
        return NULL;
    }
    if (!webr_budget_try_reserve(b, size)) {
        return NULL;
    }
    void *ptr = malloc(size);
    if (!ptr) {
        webr_budget_release(b, size);
        if (b) {
            b->oom_count++;
        }
        return NULL;
    }
    return ptr;
}

void *webr_budget_calloc(webr_budget_t *b, size_t count, size_t elem_size) {
    if (count == 0 || elem_size == 0) {
        return NULL;
    }
    if (count > SIZE_MAX / elem_size) {
        if (b) {
            b->oom_count++;
        }
        return NULL;
    }
    size_t total = count * elem_size;
    if (!webr_budget_try_reserve(b, total)) {
        return NULL;
    }
    void *ptr = calloc(1, total);
    if (!ptr) {
        webr_budget_release(b, total);
        if (b) {
            b->oom_count++;
        }
        return NULL;
    }
    return ptr;
}

void *webr_budget_realloc(webr_budget_t *b, void *ptr, size_t old_size, size_t new_size) {
    if (new_size == 0) {
        webr_budget_free(b, ptr, old_size);
        return NULL;
    }
    if (!ptr) {
        return webr_budget_malloc(b, new_size);
    }
    if (new_size > old_size) {
        size_t delta = new_size - old_size;
        if (!webr_budget_try_reserve(b, delta)) {
            return NULL;
        }
        void *next = realloc(ptr, new_size);
        if (!next) {
            webr_budget_release(b, delta);
            if (b) {
                b->oom_count++;
            }
            return NULL;
        }
        return next;
    }
    void *next = realloc(ptr, new_size);
    if (!next) {
        if (b) {
            b->oom_count++;
        }
        return NULL;
    }
    webr_budget_release(b, old_size - new_size);
    return next;
}

void webr_budget_free(webr_budget_t *b, void *ptr, size_t size) {
    if (!ptr) {
        return;
    }
    free(ptr);
    webr_budget_release(b, size);
}

/* ==========================================================================
 * Chunked Bump Arena Allocator
 * ========================================================================== */

static size_t arena_max_align(void) {
    size_t a = alignof(webr_max_align_t);
    return (a < sizeof(void *)) ? sizeof(void *) : a;
}

static bool arena_is_pow2(size_t v) {
    return v != 0 && (v & (v - 1)) == 0;
}

static size_t arena_align_up(size_t value, size_t align, bool *overflow) {
    size_t mask = align - 1;
    if (value > SIZE_MAX - mask) {
        *overflow = true;
        return 0;
    }
    *overflow = false;
    return (value + mask) & ~mask;
}

static size_t arena_header_size(void) {
    bool ovf = false;
    return arena_align_up(sizeof(webr_arena_chunk_t), arena_max_align(), &ovf);
}

static uint8_t *arena_chunk_data(webr_arena_chunk_t *chunk) {
    return (uint8_t *)chunk + arena_header_size();
}

static webr_arena_chunk_t *arena_new_chunk(webr_arena_t *a, size_t min_payload) {
    size_t hdr = arena_header_size();
    if (min_payload > SIZE_MAX - hdr) {
        if (a->budget) {
            a->budget->oom_count++;
        }
        return NULL;
    }

    size_t desired_payload = (min_payload > a->chunk_size) ? min_payload : a->chunk_size;
    if (desired_payload > SIZE_MAX - hdr) {
        desired_payload = min_payload;
    }
    size_t desired_total = hdr + desired_payload;
    size_t min_total     = hdr + min_payload;

    /* Clamp chunk size to remaining budget if budget is tighter than default chunk_size */
    if (a->budget && a->budget->limit_bytes > 0) {
        size_t rem = (a->budget->limit_bytes > a->budget->used_bytes)
                         ? (a->budget->limit_bytes - a->budget->used_bytes)
                         : 0;
        if (min_total > rem) {
            a->budget->oom_count++;
            return NULL;
        }
        if (desired_total > rem) {
            desired_total   = rem;
            desired_payload = rem - hdr;
        }
    }

    webr_arena_chunk_t *chunk = (webr_arena_chunk_t *)webr_budget_malloc(a->budget, desired_total);
    if (!chunk) {
        return NULL;
    }
    chunk->next       = NULL;
    chunk->capacity   = desired_payload;
    chunk->used       = 0;
    chunk->alloc_size = desired_total;
    return chunk;
}

void webr_arena_init(webr_arena_t *a, size_t chunk_size, webr_budget_t *budget) {
    if (!a) {
        return;
    }
    a->head       = NULL;
    a->current    = NULL;
    a->budget     = budget;
    a->chunk_size = (chunk_size > 0) ? chunk_size : WEBR_ARENA_DEFAULT_CHUNK_SIZE;
    a->total_used = 0;
}

void *webr_arena_alloc_aligned(webr_arena_t *a, size_t size, size_t align) {
    if (!a) {
        return NULL;
    }
    size_t default_align = arena_max_align();
    if (align == 0) {
        align = default_align;
    }
    if (!arena_is_pow2(align)) {
        return NULL;
    }

    size_t alloc_sz = (size == 0) ? 1u : size;

    /* Try current chunk first */
    if (a->current) {
        uint8_t  *base  = arena_chunk_data(a->current);
        uintptr_t cur_p = (uintptr_t)(base + a->current->used);
        size_t    mask  = align - 1u;
        size_t    pad   = (align - ((size_t)cur_p & mask)) & mask;
        if (pad <= a->current->capacity - a->current->used &&
            alloc_sz <= (a->current->capacity - a->current->used) - pad) {
            size_t offset = a->current->used + pad;
            a->current->used = offset + alloc_sz;
            a->total_used += alloc_sz;
            return base + offset;
        }
    }

    /* Need a new chunk; account for potential extra alignment padding when align > max_align */
    size_t extra_pad = (align > default_align) ? (align - 1) : 0;
    if (alloc_sz > SIZE_MAX - extra_pad) {
        if (a->budget) {
            a->budget->oom_count++;
        }
        return NULL;
    }

    webr_arena_chunk_t *chunk = arena_new_chunk(a, alloc_sz + extra_pad);
    if (!chunk) {
        return NULL;
    }

    if (!a->head) {
        a->head = chunk;
    } else {
        a->current->next = chunk;
    }
    a->current = chunk;

    uint8_t  *base  = arena_chunk_data(chunk);
    uintptr_t cur_p = (uintptr_t)base;
    size_t    mask  = align - 1u;
    size_t    pad   = (align - ((size_t)cur_p & mask)) & mask;
    chunk->used     = pad + alloc_sz;
    a->total_used  += alloc_sz;
    return base + pad;
}

void *webr_arena_alloc(webr_arena_t *a, size_t size) {
    return webr_arena_alloc_aligned(a, size, arena_max_align());
}

void *webr_arena_calloc(webr_arena_t *a, size_t count, size_t elem_size) {
    if (!a) {
        return NULL;
    }
    if (count > 0 && elem_size > SIZE_MAX / count) {
        if (a->budget) {
            a->budget->oom_count++;
        }
        return NULL;
    }
    size_t total = count * elem_size;
    void  *ptr   = webr_arena_alloc(a, total);
    if (ptr && total > 0) {
        memset(ptr, 0, total);
    }
    return ptr;
}

char *webr_arena_strndup(webr_arena_t *a, const char *s, size_t len) {
    if (!a || (!s && len > 0)) {
        return NULL;
    }
    if (len == SIZE_MAX) {
        return NULL;
    }
    char *copy = (char *)webr_arena_alloc_aligned(a, len + 1, 1);
    if (!copy) {
        return NULL;
    }
    if (len > 0) {
        memcpy(copy, s, len);
    }
    copy[len] = '\0';
    return copy;
}

char *webr_arena_strdup(webr_arena_t *a, const char *s) {
    if (!a || !s) {
        return NULL;
    }
    return webr_arena_strndup(a, s, strlen(s));
}

void webr_arena_reset(webr_arena_t *a) {
    if (!a) {
        return;
    }
    if (!a->head) {
        a->current    = NULL;
        a->total_used = 0;
        return;
    }

    /* Keep first chunk if standard-sized for O(1) reuse; free extra/oversized chunks */
    webr_arena_chunk_t *to_free = NULL;
    if (a->head->capacity <= a->chunk_size) {
        to_free       = a->head->next;
        a->head->next = NULL;
        a->head->used = 0;
        a->current    = a->head;
    } else {
        to_free    = a->head;
        a->head    = NULL;
        a->current = NULL;
    }

    while (to_free) {
        webr_arena_chunk_t *next = to_free->next;
        webr_budget_free(a->budget, to_free, to_free->alloc_size);
        to_free = next;
    }
    a->total_used = 0;
}

void webr_arena_destroy(webr_arena_t *a) {
    if (!a) {
        return;
    }
    webr_arena_chunk_t *cur = a->head;
    while (cur) {
        webr_arena_chunk_t *next = cur->next;
        webr_budget_free(a->budget, cur, cur->alloc_size);
        cur = next;
    }
    a->head       = NULL;
    a->current    = NULL;
    a->total_used = 0;
}
