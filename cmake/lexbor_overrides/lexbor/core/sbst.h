/*
 * WebR compact layout override for Lexbor's lexbor/core/sbst.h (v3.0.1).
 *
 * Keeps exact positional field order and natural 8-byte alignment while
 * replacing 64-bit size_t indices/lengths with uint16_t/uint8_t:
 *   - max value_len across all 2,231 WHATWG HTML5 named entities = 6 (<= 255)
 *   - max left/right/next index across 9,854 SBST nodes          = 9853 (<= 65535)
 *
 * Shrinks sizeof(lexbor_sbst_entry_static_t) from 48 B -> 24 B, saving ~236 KB
 * of .data.rel.ro without modifying any files inside third_party/lexbor/.
 */

#ifndef LEXBOR_SBST_H
#define LEXBOR_SBST_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <string.h>

#include "lexbor/core/base.h"


typedef struct
/*
 * Apple ld_prime on arm64/Mach-O rejects unaligned 64-bit pointer relocations
 * in __DATA_CONST (void *value at odd byte offset when packed). Leaving natural
 * 8-byte alignment on __APPLE__ still shrinks the struct from 48 B -> 24 B
 * (vs 16 B packed on Linux ELF where unaligned relocations are supported).
 */
#if (defined(__GNUC__) || defined(__clang__)) && !defined(__APPLE__)
    __attribute__((packed))
#endif
{
    lxb_char_t key;

    void       *value;
    uint8_t    value_len;

    uint16_t   left;
    uint16_t   right;
    uint16_t   next;
}
lexbor_sbst_entry_static_t;


/*
 * Inline functions
 */
lxb_inline const lexbor_sbst_entry_static_t *
lexbor_sbst_entry_static_find(const lexbor_sbst_entry_static_t *strt,
                              const lexbor_sbst_entry_static_t *root,
                              const lxb_char_t key)
{
    while (root != strt) {
        if (root->key == key) {
            return root;
        }
        else if (key > root->key) {
            root = &strt[root->right];
        }
        else {
            root = &strt[root->left];
        }
    }

    return NULL;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* LEXBOR_SBST_H */
