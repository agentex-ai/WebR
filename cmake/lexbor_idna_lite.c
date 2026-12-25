/*
 * WebR lightweight Punycode-backed IDNA bridge for Lexbor URL (v3.0.1).
 *
 * Lexbor's upstream `unicode` module bundles a ~756 KB UTS#46/NFC table
 * (`lexbor/unicode/res.h`) solely to serve 6 `lxb_unicode_idna_*` functions
 * called from `lexbor/url/url.c`. When WEBR_ENABLE_FULL_UNICODE_IDNA is OFF
 * (the default for the 1-2 MB size budget), this ~3 KB file implements those
 * 6 functions using Lexbor's own `punycode` (RFC 3492) and UTF-8 helpers:
 *   - ASCII case-folding (A-Z -> a-z)
 *   - IDNA label separator normalization ('.', U+3002, U+FF0E, U+FF61 -> '.')
 *   - Punycode `xn--` encoding for non-ASCII labels (`to_ascii`)
 *   - Punycode `xn--` decoding back to UTF-8 (`to_unicode`)
 */

#include <string.h>

#include "lexbor/unicode/idna.h"
#include "lexbor/punycode/punycode.h"
#include "lexbor/encoding/encoding.h"

typedef struct {
    lxb_char_t *buf;
    size_t      len;
    size_t      cap;
    bool        oom;
} webr_idna_buf_t;

static bool
webr_idna_buf_reserve(webr_idna_buf_t *b, size_t extra)
{
    size_t need, new_cap;
    lxb_char_t *nb;

    if (b->oom) {
        return false;
    }

    if (extra > SIZE_MAX - b->len - 1) {
        b->oom = true;
        return false;
    }

    need = b->len + extra + 1;
    if (need <= b->cap) {
        return true;
    }

    new_cap = b->cap ? b->cap * 2 : 128;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = need;
            break;
        }
        new_cap *= 2;
    }

    nb = lexbor_realloc(b->buf, new_cap);
    if (nb == NULL) {
        b->oom = true;
        return false;
    }

    b->buf = nb;
    b->cap = new_cap;
    return true;
}

static bool
webr_idna_buf_append(webr_idna_buf_t *b, const lxb_char_t *data, size_t len)
{
    if (len == 0) {
        return true;
    }
    if (!webr_idna_buf_reserve(b, len)) {
        return false;
    }
    memcpy(b->buf + b->len, data, len);
    b->len += len;
    b->buf[b->len] = '\0';
    return true;
}

static bool
webr_idna_buf_push(webr_idna_buf_t *b, lxb_char_t ch)
{
    return webr_idna_buf_append(b, &ch, 1);
}

static lxb_status_t
webr_idna_puny_encode_cb(const lxb_char_t *data, size_t len, void *ctx,
                         bool unchanged)
{
    webr_idna_buf_t *out = ctx;

    if (!unchanged) {
        if (!webr_idna_buf_append(out, (const lxb_char_t *) "xn--", 4)) {
            return LXB_STATUS_ERROR_MEMORY_ALLOCATION;
        }
    }

    if (!webr_idna_buf_append(out, data, len)) {
        return LXB_STATUS_ERROR_MEMORY_ALLOCATION;
    }

    return LXB_STATUS_OK;
}

static lxb_status_t
webr_idna_puny_decode_cb(const lxb_char_t *data, size_t len, void *ctx)
{
    webr_idna_buf_t *out = ctx;

    if (!webr_idna_buf_append(out, data, len)) {
        return LXB_STATUS_ERROR_MEMORY_ALLOCATION;
    }

    return LXB_STATUS_OK;
}

static bool
webr_idna_is_label_sep(const lxb_char_t *p, const lxb_char_t *end,
                       size_t *step_out)
{
    if (*p == '.') {
        *step_out = 1;
        return true;
    }

    /* UTF-8 encodings of U+3002 (E3 80 82), U+FF0E (EF BC 8E), U+FF61 (EF BD A1) */
    if ((size_t) (end - p) >= 3) {
        if ((p[0] == 0xE3 && p[1] == 0x80 && p[2] == 0x82)
            || (p[0] == 0xEF && p[1] == 0xBC && p[2] == 0x8E)
            || (p[0] == 0xEF && p[1] == 0xBD && p[2] == 0xA1))
        {
            *step_out = 3;
            return true;
        }
    }

    return false;
}

static lxb_char_t
webr_ascii_tolower(lxb_char_t c)
{
    return (c >= 'A' && c <= 'Z') ? (lxb_char_t) (c + ('a' - 'A')) : c;
}

lxb_unicode_idna_t *
lxb_unicode_idna_create(void)
{
    return lexbor_calloc(1, sizeof(lxb_unicode_idna_t));
}

lxb_status_t
lxb_unicode_idna_init(lxb_unicode_idna_t *idna)
{
    if (idna == NULL) {
        return LXB_STATUS_ERROR_OBJECT_IS_NULL;
    }

    return LXB_STATUS_OK;
}

void
lxb_unicode_idna_clean(lxb_unicode_idna_t *idna)
{
    (void) idna;
}

lxb_unicode_idna_t *
lxb_unicode_idna_destroy(lxb_unicode_idna_t *idna, bool self_destroy)
{
    if (idna == NULL) {
        return NULL;
    }

    if (self_destroy) {
        return lexbor_free(idna);
    }

    return idna;
}

lxb_status_t
lxb_unicode_idna_to_ascii(lxb_unicode_idna_t *idna, const lxb_char_t *data,
                          size_t length, lexbor_serialize_cb_f cb, void *ctx,
                          lxb_unicode_idna_flag_t flags)
{
    lxb_status_t status = LXB_STATUS_OK;
    webr_idna_buf_t out = {0};
    webr_idna_buf_t label = {0};
    const lxb_char_t *p = data;
    const lxb_char_t *end = data + length;
    bool first_label = true;

    (void) idna;
    (void) flags;

    if (data == NULL || cb == NULL) {
        return LXB_STATUS_ERROR_WRONG_ARGS;
    }

    if (length == 0) {
        return cb((const lxb_char_t *) "", 0, ctx);
    }

    while (p <= end) {
        const lxb_char_t *lbl_start = p;
        size_t sep_step = 0;
        bool has_non_ascii = false;
        bool hit_sep = false;

        label.len = 0;

        while (p < end) {
            if (webr_idna_is_label_sep(p, end, &sep_step)) {
                hit_sep = true;
                break;
            }
            if (*p >= 0x80) {
                has_non_ascii = true;
                if (!webr_idna_buf_push(&label, *p)) {
                    status = LXB_STATUS_ERROR_MEMORY_ALLOCATION;
                    goto done;
                }
            } else {
                if (!webr_idna_buf_push(&label, webr_ascii_tolower(*p))) {
                    status = LXB_STATUS_ERROR_MEMORY_ALLOCATION;
                    goto done;
                }
            }
            p++;
        }

        if (!first_label) {
            if (!webr_idna_buf_push(&out, '.')) {
                status = LXB_STATUS_ERROR_MEMORY_ALLOCATION;
                goto done;
            }
        }
        first_label = false;

        if (label.len > 0) {
            if (has_non_ascii) {
                status = lxb_punycode_encode(label.buf, label.len,
                                             webr_idna_puny_encode_cb, &out);
                if (status != LXB_STATUS_OK) {
                    goto done;
                }
            } else {
                if (!webr_idna_buf_append(&out, label.buf, label.len)) {
                    status = LXB_STATUS_ERROR_MEMORY_ALLOCATION;
                    goto done;
                }
            }
        }

        if (hit_sep) {
            p += sep_step;
            if (p == end) {
                /* Trailing dot (e.g., "example.com.") */
                if (!webr_idna_buf_push(&out, '.')) {
                    status = LXB_STATUS_ERROR_MEMORY_ALLOCATION;
                    goto done;
                }
                break;
            }
        } else {
            (void) lbl_start;
            break;
        }
    }

    status = cb(out.buf ? out.buf : (const lxb_char_t *) "", out.len, ctx);

done:
    if (label.buf != NULL) {
        lexbor_free(label.buf);
    }
    if (out.buf != NULL) {
        lexbor_free(out.buf);
    }
    return status;
}

lxb_status_t
lxb_unicode_idna_to_unicode(lxb_unicode_idna_t *idna, const lxb_char_t *data,
                            size_t length, lexbor_serialize_cb_f cb, void *ctx,
                            lxb_unicode_idna_flag_t flags)
{
    lxb_status_t status = LXB_STATUS_OK;
    webr_idna_buf_t out = {0};
    const lxb_char_t *p = data;
    const lxb_char_t *end = data + length;
    bool first_label = true;

    (void) idna;
    (void) flags;

    if (data == NULL || cb == NULL) {
        return LXB_STATUS_ERROR_WRONG_ARGS;
    }

    if (length == 0) {
        return cb((const lxb_char_t *) "", 0, ctx);
    }

    while (p <= end) {
        const lxb_char_t *lbl_start = p;
        size_t lbl_len = 0;
        size_t sep_step = 0;
        bool hit_sep = false;

        while (p < end) {
            if (webr_idna_is_label_sep(p, end, &sep_step)) {
                hit_sep = true;
                break;
            }
            p++;
        }

        lbl_len = (size_t) (p - lbl_start);

        if (!first_label) {
            if (!webr_idna_buf_push(&out, '.')) {
                status = LXB_STATUS_ERROR_MEMORY_ALLOCATION;
                goto done;
            }
        }
        first_label = false;

        if (lbl_len > 4
            && webr_ascii_tolower(lbl_start[0]) == 'x'
            && webr_ascii_tolower(lbl_start[1]) == 'n'
            && lbl_start[2] == '-' && lbl_start[3] == '-')
        {
            status = lxb_punycode_decode(lbl_start + 4, lbl_len - 4,
                                         webr_idna_puny_decode_cb, &out);
            if (status != LXB_STATUS_OK) {
                /* Preserve raw label on invalid punycode */
                if (!webr_idna_buf_append(&out, lbl_start, lbl_len)) {
                    status = LXB_STATUS_ERROR_MEMORY_ALLOCATION;
                    goto done;
                }
                status = LXB_STATUS_OK;
            }
        } else if (lbl_len > 0) {
            if (!webr_idna_buf_append(&out, lbl_start, lbl_len)) {
                status = LXB_STATUS_ERROR_MEMORY_ALLOCATION;
                goto done;
            }
        }

        if (hit_sep) {
            p += sep_step;
            if (p == end) {
                if (!webr_idna_buf_push(&out, '.')) {
                    status = LXB_STATUS_ERROR_MEMORY_ALLOCATION;
                    goto done;
                }
                break;
            }
        } else {
            break;
        }
    }

    status = cb(out.buf ? out.buf : (const lxb_char_t *) "", out.len, ctx);

done:
    if (out.buf != NULL) {
        lexbor_free(out.buf);
    }
    return status;
}
