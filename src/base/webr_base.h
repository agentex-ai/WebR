#ifndef WEBR_BASE_H
#define WEBR_BASE_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "webr/webr.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Compiler format-check and noinline attributes */
#if defined(__GNUC__) || defined(__clang__)
#  define WEBR_PRINTF_LIKE(fmt_idx, arg_idx) __attribute__((format(printf, fmt_idx, arg_idx)))
#  define WEBR_NOINLINE __attribute__((noinline))
#elif defined(_MSC_VER)
#  define WEBR_PRINTF_LIKE(fmt_idx, arg_idx)
#  define WEBR_NOINLINE __declspec(noinline)
#else
#  define WEBR_PRINTF_LIKE(fmt_idx, arg_idx)
#  define WEBR_NOINLINE
#endif

/* Portable max alignment type (MSVC UCRT omits C11 max_align_t in C mode) */
#if defined(_MSC_VER)
typedef union webr_max_align {
    long long   ll;
    long double ld;
    void       *p;
} webr_max_align_t;
#else
typedef max_align_t webr_max_align_t;
#endif

/* Portable ASCII case-insensitive string comparison */
#if defined(_MSC_VER)
#  include <string.h>
#  ifndef strcasecmp
#    define strcasecmp _stricmp
#  endif
#  ifndef strncasecmp
#    define strncasecmp _strnicmp
#  endif
#else
#  include <strings.h>
#endif

/* ==========================================================================
 * 1. Memory Budget Enforcer (webr_budget_t)
 * ========================================================================== */
typedef struct webr_budget {
    size_t used_bytes;
    size_t peak_bytes;
    size_t limit_bytes; /* 0 = unlimited */
    size_t alloc_count;
    size_t oom_count;
} webr_budget_t;

void  webr_budget_init(webr_budget_t *b, size_t limit_bytes);
bool  webr_budget_try_reserve(webr_budget_t *b, size_t bytes);
void  webr_budget_release(webr_budget_t *b, size_t bytes);
void *webr_budget_malloc(webr_budget_t *b, size_t size);
void *webr_budget_calloc(webr_budget_t *b, size_t count, size_t elem_size);
void *webr_budget_realloc(webr_budget_t *b, void *ptr, size_t old_size, size_t new_size);
void  webr_budget_free(webr_budget_t *b, void *ptr, size_t size);

/* ==========================================================================
 * 2. Chunked Bump Arena Allocator (webr_arena_t)
 * ========================================================================== */
#define WEBR_ARENA_DEFAULT_CHUNK_SIZE ((size_t)65536u)

typedef struct webr_arena_chunk {
    struct webr_arena_chunk *next;
    size_t                   capacity;   /* usable payload capacity */
    size_t                   used;       /* current bump offset inside payload */
    size_t                   alloc_size; /* total allocated bytes including header */
} webr_arena_chunk_t;

typedef struct webr_arena {
    webr_arena_chunk_t *head;
    webr_arena_chunk_t *current;
    webr_budget_t      *budget;
    size_t              chunk_size;
    size_t              total_used;
} webr_arena_t;

void  webr_arena_init(webr_arena_t *a, size_t chunk_size, webr_budget_t *budget);
void *webr_arena_alloc_aligned(webr_arena_t *a, size_t size, size_t align);
void *webr_arena_alloc(webr_arena_t *a, size_t size);
void *webr_arena_calloc(webr_arena_t *a, size_t count, size_t elem_size);
char *webr_arena_strndup(webr_arena_t *a, const char *s, size_t len);
char *webr_arena_strdup(webr_arena_t *a, const char *s);
void  webr_arena_reset(webr_arena_t *a);
void  webr_arena_destroy(webr_arena_t *a);

/* ==========================================================================
 * 3. Fixed-Block Chunked Slab Allocator & Generational Node IDs (webr_slab_t)
 * ========================================================================== */
#define WEBR_SLAB_DEFAULT_BLOCK_SLOTS ((uint32_t)4096u)

/* Generational handle encoding: [doc_seq:16][gen:16][slot_idx:32] (1-based slot_idx) */
static inline webr_node_id_t webr_node_id_make(uint16_t doc_seq, uint16_t gen, uint32_t slot_idx) {
    return ((uint64_t)doc_seq << 48) | ((uint64_t)gen << 32) | (uint64_t)slot_idx;
}

static inline uint16_t webr_node_id_doc_seq(webr_node_id_t id) {
    return (uint16_t)(id >> 48);
}

static inline uint16_t webr_node_id_gen(webr_node_id_t id) {
    return (uint16_t)((id >> 32) & 0xFFFFu);
}

static inline uint32_t webr_node_id_slot(webr_node_id_t id) {
    return (uint32_t)(id & 0xFFFFFFFFu);
}

typedef struct webr_slab_block {
    uint8_t  *data;
    uint16_t *gens;
    uint8_t  *alive;
    uint32_t *next_free;
    size_t    alloc_size;
} webr_slab_block_t;

typedef struct webr_slab {
    webr_slab_block_t **blocks;
    size_t              block_count;
    size_t              block_cap;
    size_t              slot_size;
    size_t              slot_stride;
    uint32_t            slots_per_block;
    uint32_t            capacity_slots;
    uint32_t            bump_next; /* 0-based count of slots ever bumped */
    uint32_t            free_head; /* 1-based slot index; 0 = empty free list */
    size_t              live_count;
    webr_budget_t      *budget;
} webr_slab_t;

void     webr_slab_init(webr_slab_t *slab, size_t slot_size, uint32_t slots_per_block, webr_budget_t *budget);
void    *webr_slab_alloc(webr_slab_t *slab, uint16_t doc_seq, webr_node_id_t *out_id);
void    *webr_slab_get_slot(const webr_slab_t *slab, uint32_t slot_idx);
void    *webr_slab_resolve(const webr_slab_t *slab, uint16_t expected_doc_seq, webr_node_id_t id);
uint16_t webr_slab_slot_gen(const webr_slab_t *slab, uint32_t slot_idx);
bool     webr_slab_free_id(webr_slab_t *slab, uint16_t expected_doc_seq, webr_node_id_t id);
bool     webr_slab_free_slot(webr_slab_t *slab, uint32_t slot_idx);
size_t   webr_slab_live_count(const webr_slab_t *slab);
void     webr_slab_destroy(webr_slab_t *slab);

/* ==========================================================================
 * 4. Growable Byte Buffer (webr_sbuf_t)
 * ========================================================================== */
typedef struct webr_sbuf {
    char          *data;
    size_t         len;
    size_t         cap;
    webr_budget_t *budget;
} webr_sbuf_t;

void webr_sbuf_init(webr_sbuf_t *sb, webr_budget_t *budget);
bool webr_sbuf_reserve(webr_sbuf_t *sb, size_t additional);
bool webr_sbuf_append(webr_sbuf_t *sb, const void *bytes, size_t len);
bool webr_sbuf_append_str(webr_sbuf_t *sb, const char *cstr);
bool webr_sbuf_append_char(webr_sbuf_t *sb, char c);
bool webr_sbuf_appendf(webr_sbuf_t *sb, const char *fmt, ...) WEBR_PRINTF_LIKE(2, 3);
bool webr_sbuf_vappendf(webr_sbuf_t *sb, const char *fmt, va_list ap);
void webr_sbuf_clear(webr_sbuf_t *sb);
bool webr_sbuf_detach(webr_sbuf_t *sb, webr_buf_t *out_buf);
void webr_sbuf_free(webr_sbuf_t *sb);

/* ==========================================================================
 * 5. Open-Addressing Robin-Hood String->Pointer Hash Map (webr_map_t)
 * ========================================================================== */
typedef struct webr_map_entry {
    uint64_t hash; /* 0 = empty; live hashes normalized to >= 1 */
    char    *key;
    size_t   key_len;
    void    *value;
} webr_map_entry_t;

typedef struct webr_map {
    webr_map_entry_t *entries;
    size_t            cap;
    size_t            count;
    webr_budget_t    *budget;
} webr_map_t;

typedef struct webr_map_iter {
    const webr_map_t *map;
    size_t            idx;
} webr_map_iter_t;

uint64_t webr_hash_fnv1a64(const void *data, size_t len);
void     webr_map_init(webr_map_t *m, webr_budget_t *budget);
void     webr_map_clear(webr_map_t *m);
void     webr_map_destroy(webr_map_t *m);
bool     webr_map_set(webr_map_t *m, const char *key, size_t key_len, void *value, void **out_old_value);
bool     webr_map_get(const webr_map_t *m, const char *key, size_t key_len, void **out_value);
bool     webr_map_del(webr_map_t *m, const char *key, size_t key_len, void **out_old_value);
bool     webr_map_set_cstr(webr_map_t *m, const char *key, void *value, void **out_old_value);
bool     webr_map_get_cstr(const webr_map_t *m, const char *key, void **out_value);
bool     webr_map_del_cstr(webr_map_t *m, const char *key, void **out_old_value);
size_t   webr_map_count(const webr_map_t *m);
void     webr_map_iter_init(webr_map_iter_t *it, const webr_map_t *m);
bool     webr_map_iter_next(webr_map_iter_t *it, webr_str_view_t *out_key, void **out_value);

/* ==========================================================================
 * 6. Time & Clocks (webr_time.c)
 * ========================================================================== */
uint64_t webr_now_us(void);
uint64_t webr_now_ms(void);
double   webr_now_coarsened_ms(uint64_t origin_us); /* 100 us resolution for JS performance.now() */
int64_t  webr_wall_sec(void);

/* ==========================================================================
 * 7. Structured Per-Session Error Holder (webr_error.c)
 * ========================================================================== */
typedef struct webr_err_state {
    webr_error_info_t info;
    char             *msg_buf;
    size_t            msg_cap;
    char             *detail_buf;
    size_t            detail_cap;
} webr_err_state_t;

void                     webr_err_init(webr_err_state_t *err);
void                     webr_err_clear(webr_err_state_t *err);
void                     webr_err_set(webr_err_state_t *err, webr_status_t code, const char *message);
void                     webr_err_setf(webr_err_state_t *err, webr_status_t code, const char *fmt, ...) WEBR_PRINTF_LIKE(3, 4);
void                     webr_err_set_ex(webr_err_state_t *err, webr_status_t code,
                                         webr_escalation_reason_t esc, int32_t http_status,
                                         const char *message, const char *detail_json);
const webr_error_info_t *webr_err_get(const webr_err_state_t *err);
void                     webr_err_destroy(webr_err_state_t *err);

#ifdef __cplusplus
}
#endif

#endif /* WEBR_BASE_H */
