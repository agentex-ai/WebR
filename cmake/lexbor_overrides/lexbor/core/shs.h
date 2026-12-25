/*
 * WebR compact layout override for Lexbor's lexbor/core/shs.h (v3.0.1).
 *
 * Keeps exact positional field order and natural 8-byte alignment while
 * replacing 64-bit size_t key_len/next fields with uint32_t:
 *   - Shrinks sizeof(lexbor_shs_entry_t) from 32 B -> 24 B (25% smaller across
 *     all static hash tables: encoding, tag, attr, CSS property/value/pseudo).
 */

#ifndef LEXBOR_SHS_H
#define LEXBOR_SHS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <string.h>

#include "lexbor/core/base.h"


typedef struct {
    char     *key;
    void     *value;

    uint32_t key_len;
    uint32_t next;
}
lexbor_shs_entry_t;

typedef struct {
    uint32_t key;
    void     *value;

    size_t   next;
}
lexbor_shs_hash_t;


LXB_API const lexbor_shs_entry_t *
lexbor_shs_entry_get_static(const lexbor_shs_entry_t *tree,
                            const lxb_char_t *key, size_t size);

LXB_API const lexbor_shs_entry_t *
lexbor_shs_entry_get_lower_static(const lexbor_shs_entry_t *root,
                                  const lxb_char_t *key, size_t key_len);

LXB_API const lexbor_shs_entry_t *
lexbor_shs_entry_get_upper_static(const lexbor_shs_entry_t *root,
                                  const lxb_char_t *key, size_t key_len);

/*
 * Inline functions
 */
lxb_inline const lexbor_shs_hash_t *
lexbor_shs_hash_get_static(const lexbor_shs_hash_t *table,
                           const size_t table_size, const uint32_t key)
{
    const lexbor_shs_hash_t *entry;

    entry = &table[ (key % table_size) + 1 ];

    do {
        if (entry->key == key) {
            return entry;
        }

        entry = &table[entry->next];
    }
    while (entry != table);

    return NULL;
}


#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* LEXBOR_SHS_H */
