#include "dom/webr_dom.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lexbor/css/css.h>
#include <lexbor/dom/interfaces/character_data.h>
#include <lexbor/encoding/encoding.h>
#include <lexbor/html/serialize.h>
#include <lexbor/selectors/selectors.h>

/* ==========================================================================
 * Internal Constants & Streaming Charset Decode State
 * ========================================================================== */

#define WEBR_PRESCAN_LIMIT     1024u
#define WEBR_DECODE_CP_CAP     1024u
#define WEBR_DECODE_UTF8_CAP   4096u

typedef struct webr_decode_ctx {
    char                      ct_charset[64];
    bool                      has_ct_charset;

    uint8_t                   prescan_buf[WEBR_PRESCAN_LIMIT];
    size_t                    prescan_len;
    bool                      charset_decided;

    const lxb_encoding_data_t *enc_data;
    bool                      is_utf8_passthrough;

    lxb_encoding_decode_t     lxb_dec;
    lxb_codepoint_t           cp_buf[WEBR_DECODE_CP_CAP];
    lxb_char_t                utf8_buf[WEBR_DECODE_UTF8_CAP];
} webr_decode_ctx_t;

/* ==========================================================================
 * Small ASCII & Helper Utilities
 * ========================================================================== */

static bool dom_is_ascii_ws(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static unsigned char dom_ascii_lower(unsigned char c) {
    if (c >= 'A' && c <= 'Z') {
        return (unsigned char)(c + ('a' - 'A'));
    }
    return c;
}

static bool dom_ascii_ieq_n(const char *a, size_t a_len, const char *b, size_t b_len) {
    if (a_len != b_len) {
        return false;
    }
    for (size_t i = 0; i < a_len; i++) {
        if (dom_ascii_lower((unsigned char)a[i]) != dom_ascii_lower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static bool dom_ascii_ieq(const char *a, size_t a_len, const char *b_cstr) {
    return dom_ascii_ieq_n(a, a_len, b_cstr, strlen(b_cstr));
}

static char *dom_strdup_plain(const char *s) {
    if (!s) {
        return NULL;
    }
    size_t len = strlen(s);
    char  *out = (char *)malloc(len + 1u);
    if (!out) {
        return NULL;
    }
    memcpy(out, s, len + 1u);
    return out;
}

static bool attr_is_inline_click(const char *name, size_t len) {
    return dom_ascii_ieq(name, len, "onclick")
        || dom_ascii_ieq(name, len, "onmousedown")
        || dom_ascii_ieq(name, len, "onpointerdown");
}

static bool attr_affects_style(const char *name, size_t len) {
    return dom_ascii_ieq(name, len, "id")
        || dom_ascii_ieq(name, len, "class")
        || dom_ascii_ieq(name, len, "style")
        || dom_ascii_ieq(name, len, "hidden")
        || dom_ascii_ieq(name, len, "aria-hidden")
        || dom_ascii_ieq(name, len, "inert")
        || dom_ascii_ieq(name, len, "disabled")
        || dom_ascii_ieq(name, len, "checked");
}

static bool element_has_inline_click_attr(const lxb_dom_element_t *el) {
    if (!el) {
        return false;
    }
    return webr_dom_has_attr(el, "onclick")
        || webr_dom_has_attr(el, "onmousedown")
        || webr_dom_has_attr(el, "onpointerdown");
}

static bool node_is_style_or_in_style(const lxb_dom_node_t *node) {
    if (!node) {
        return false;
    }
    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT && node->local_name == LXB_TAG_STYLE) {
        return true;
    }
    if (node->parent && node->parent->type == LXB_DOM_NODE_TYPE_ELEMENT
        && node->parent->local_name == LXB_TAG_STYLE)
    {
        return true;
    }
    return false;
}

/* ==========================================================================
 * Mutation Journal Helper
 * ========================================================================== */

static void doc_record_mutation(webr_document_t *doc, webr_mut_kind_t kind,
                                webr_node_id_t target_id, webr_node_id_t related_id,
                                bool bump_style) {
    doc->dom_epoch++;
    if (bump_style) {
        doc->style_epoch++;
    }
    if (!doc->journal) {
        return;
    }

    if (doc->journal_count >= WEBR_DOM_JOURNAL_CAP) {
        doc->journal_overflow = true;
    } else {
        doc->journal_count++;
    }

    webr_mut_entry_t *entry = &doc->journal[doc->journal_head];
    entry->epoch            = doc->dom_epoch;
    entry->target_id        = target_id;
    entry->related_id       = related_id;
    entry->kind             = kind;
    doc->journal_head       = (doc->journal_head + 1u) % WEBR_DOM_JOURNAL_CAP;
}

static void doc_notify_observer(webr_document_t *doc, webr_mut_kind_t kind,
                                webr_node_id_t target_id, webr_node_id_t related_id,
                                const char *attr_name, const char *old_val) {
    if (doc && doc->observer_cb) {
        doc->observer_cb(doc, kind, target_id, related_id, attr_name, old_val, doc->observer_ud);
    }
}

typedef struct dom_tmp_cstr {
    char        stack_buf[256];
    char       *heap_buf;
    const char *ptr;
} dom_tmp_cstr_t;

static void dom_tmp_cstr_init(dom_tmp_cstr_t *t) {
    t->heap_buf = NULL;
    t->ptr      = NULL;
}

static const char *dom_tmp_cstr_copy(dom_tmp_cstr_t *t, const char *src, size_t len) {
    if (!src && len > 0) {
        return NULL;
    }
    if (len < sizeof(t->stack_buf)) {
        if (len > 0) {
            memcpy(t->stack_buf, src, len);
        }
        t->stack_buf[len] = '\0';
        t->ptr            = t->stack_buf;
        return t->ptr;
    }
    t->heap_buf = (char *)malloc(len + 1u);
    if (!t->heap_buf) {
        return NULL;
    }
    memcpy(t->heap_buf, src, len);
    t->heap_buf[len] = '\0';
    t->ptr           = t->heap_buf;
    return t->ptr;
}

static void dom_tmp_cstr_free(dom_tmp_cstr_t *t) {
    free(t->heap_buf);
    t->heap_buf = NULL;
    t->ptr      = NULL;
}

/* ==========================================================================
 * Slab Slot Cleanup Helpers
 * ========================================================================== */

static void doc_free_slot_payload(webr_document_t *doc, webr_node_slot_t *slot) {
    if (!doc || !slot) {
        return;
    }
    if (slot->dirty_value) {
        webr_budget_free(&doc->budget, slot->dirty_value, (size_t)slot->dirty_val_len + 1u);
        slot->dirty_value   = NULL;
        slot->dirty_val_len = 0;
    }
    slot->lxb_node = NULL;
}

static void doc_free_all_slot_payloads(webr_document_t *doc) {
    if (!doc) {
        return;
    }
    for (uint32_t idx = 1u; idx <= doc->node_slab.bump_next; idx++) {
        webr_node_slot_t *slot = (webr_node_slot_t *)webr_slab_get_slot(&doc->node_slab, idx);
        if (slot) {
            doc_free_slot_payload(doc, slot);
        }
    }
}

static void doc_release_descendant_slots(webr_document_t *doc, lxb_dom_node_t *parent) {
    if (!doc || !parent || !parent->first_child) {
        return;
    }
    lxb_dom_node_t *cur = parent->first_child;
    while (cur) {
        uint32_t slot_idx = (uint32_t)(uintptr_t)cur->user;
        if (slot_idx != 0) {
            webr_node_slot_t *slot = (webr_node_slot_t *)webr_slab_get_slot(&doc->node_slab, slot_idx);
            if (slot && slot->lxb_node == cur) {
                doc_free_slot_payload(doc, slot);
                (void)webr_slab_free_slot(&doc->node_slab, slot_idx);
            }
            cur->user = NULL;
        }

        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur != parent && !cur->next) {
                cur = cur->parent;
            }
            if (cur == parent) {
                break;
            }
            cur = cur->next;
        }
    }
}

/* ==========================================================================
 * Charset Extraction & WHATWG <meta> Prescan
 * ========================================================================== */

/* Extract charset value from either a bare label ("gb18030") or a Content-Type
 * header parameter ("text/html; charset=\"Shift_JIS\""). */
static bool extract_charset_token(const char *src, size_t len,
                                  const char **out_ptr, size_t *out_len,
                                  bool require_charset_param) {
    if (!src || len == 0) {
        return false;
    }

    const char *p   = src;
    const char *end = src + len;

    /* Search for "charset" parameter case-insensitively */
    bool found_param = false;
    for (const char *scan = p; scan + 7 <= end; scan++) {
        if (dom_ascii_ieq_n(scan, 7u, "charset", 7u)) {
            /* Ensure preceded by start, whitespace, or ';' */
            if (scan > p) {
                unsigned char prev = (unsigned char)scan[-1];
                if (!dom_is_ascii_ws(prev) && prev != ';') {
                    continue;
                }
            }
            const char *q = scan + 7;
            while (q < end && dom_is_ascii_ws((unsigned char)*q)) {
                q++;
            }
            if (q < end && *q == '=') {
                q++;
                while (q < end && dom_is_ascii_ws((unsigned char)*q)) {
                    q++;
                }
                p           = q;
                found_param = true;
                break;
            }
        }
    }

    if (require_charset_param && !found_param) {
        return false;
    }

    while (p < end && dom_is_ascii_ws((unsigned char)*p)) {
        p++;
    }
    if (p >= end) {
        return false;
    }

    const char *val_start = p;
    const char *val_end   = p;

    if (*p == '"' || *p == '\'') {
        char quote = *p++;
        val_start  = p;
        while (p < end && *p != quote) {
            p++;
        }
        val_end = p;
    } else {
        while (p < end && *p != ';' && !dom_is_ascii_ws((unsigned char)*p)) {
            p++;
        }
        val_end = p;
    }

    while (val_start < val_end && dom_is_ascii_ws((unsigned char)*val_start)) {
        val_start++;
    }
    while (val_end > val_start && dom_is_ascii_ws((unsigned char)val_end[-1])) {
        val_end--;
    }

    if (val_end <= val_start) {
        return false;
    }

    *out_ptr = val_start;
    *out_len = (size_t)(val_end - val_start);
    return true;
}

/* Prescan up to 1024 bytes for <meta charset="..."> or
 * <meta http-equiv="content-type" content="...charset=..."> (WHATWG §13.2.3.2). */
static bool prescan_meta_charset(const uint8_t *buf, size_t len,
                                 char *out_name, size_t out_cap) {
    size_t i = 0;
    while (i < len) {
        if (buf[i] != '<') {
            i++;
            continue;
        }
        i++;
        if (i >= len) {
            break;
        }

        /* Skip HTML comments <!-- ... --> */
        if (i + 2 < len && buf[i] == '!' && buf[i + 1] == '-' && buf[i + 2] == '-') {
            i += 3;
            while (i + 2 < len) {
                if (buf[i] == '-' && buf[i + 1] == '-' && buf[i + 2] == '>') {
                    i += 3;
                    break;
                }
                i++;
            }
            continue;
        }

        /* Skip declarations / closing tags / processing instructions */
        if (buf[i] == '!' || buf[i] == '?' || buf[i] == '/') {
            while (i < len && buf[i] != '>') {
                i++;
            }
            if (i < len) {
                i++;
            }
            continue;
        }

        /* Read tag name */
        size_t tag_start = i;
        while (i < len && isalpha(buf[i])) {
            i++;
        }
        size_t tag_len = i - tag_start;
        bool   is_meta = (tag_len == 4u)
                      && dom_ascii_ieq_n((const char *)(buf + tag_start), 4u, "meta", 4u)
                      && (i < len && (dom_is_ascii_ws(buf[i]) || buf[i] == '/' || buf[i] == '>'));

        if (!is_meta) {
            /* Advance past non-meta tag respecting quoted attributes */
            while (i < len && buf[i] != '>') {
                if (buf[i] == '"' || buf[i] == '\'') {
                    uint8_t q = buf[i++];
                    while (i < len && buf[i] != q) {
                        i++;
                    }
                    if (i < len) {
                        i++;
                    }
                } else {
                    i++;
                }
            }
            if (i < len) {
                i++;
            }
            continue;
        }

        /* Parse attributes of <meta ...> */
        const char *charset_val  = NULL;
        size_t      charset_len  = 0;
        const char *content_val  = NULL;
        size_t      content_len  = 0;
        bool        http_equiv_ct = false;

        while (i < len && buf[i] != '>') {
            while (i < len && (dom_is_ascii_ws(buf[i]) || buf[i] == '/')) {
                i++;
            }
            if (i >= len || buf[i] == '>') {
                break;
            }

            /* Attribute name */
            size_t attr_start = i;
            while (i < len && !dom_is_ascii_ws(buf[i]) && buf[i] != '='
                   && buf[i] != '>' && buf[i] != '/')
            {
                i++;
            }
            size_t attr_len = i - attr_start;

            while (i < len && dom_is_ascii_ws(buf[i])) {
                i++;
            }

            const char *val_ptr = NULL;
            size_t      val_len = 0;

            if (i < len && buf[i] == '=') {
                i++;
                while (i < len && dom_is_ascii_ws(buf[i])) {
                    i++;
                }
                if (i < len && (buf[i] == '"' || buf[i] == '\'')) {
                    uint8_t q = buf[i++];
                    size_t  vs = i;
                    while (i < len && buf[i] != q) {
                        i++;
                    }
                    val_ptr = (const char *)(buf + vs);
                    val_len = i - vs;
                    if (i < len) {
                        i++;
                    }
                } else {
                    size_t vs = i;
                    while (i < len && !dom_is_ascii_ws(buf[i]) && buf[i] != '>') {
                        i++;
                    }
                    val_ptr = (const char *)(buf + vs);
                    val_len = i - vs;
                }
            }

            if (attr_len > 0 && val_ptr != NULL) {
                const char *aname = (const char *)(buf + attr_start);
                if (dom_ascii_ieq(aname, attr_len, "charset") && charset_val == NULL) {
                    charset_val = val_ptr;
                    charset_len = val_len;
                } else if (dom_ascii_ieq(aname, attr_len, "http-equiv")) {
                    /* Trim whitespace around value */
                    const char *vp = val_ptr;
                    size_t      vl = val_len;
                    while (vl > 0 && dom_is_ascii_ws((unsigned char)*vp)) {
                        vp++;
                        vl--;
                    }
                    while (vl > 0 && dom_is_ascii_ws((unsigned char)vp[vl - 1u])) {
                        vl--;
                    }
                    if (dom_ascii_ieq(vp, vl, "content-type")) {
                        http_equiv_ct = true;
                    }
                } else if (dom_ascii_ieq(aname, attr_len, "content") && content_val == NULL) {
                    content_val = val_ptr;
                    content_len = val_len;
                }
            }
        }
        if (i < len && buf[i] == '>') {
            i++;
        }

        const char *found_ptr = NULL;
        size_t      found_len = 0;

        if (charset_val && charset_len > 0) {
            if (!extract_charset_token(charset_val, charset_len, &found_ptr, &found_len, false)) {
                found_ptr = NULL;
            }
        } else if (http_equiv_ct && content_val && content_len > 0) {
            if (!extract_charset_token(content_val, content_len, &found_ptr, &found_len, true)) {
                found_ptr = NULL;
            }
        }

        if (found_ptr && found_len > 0 && found_len < out_cap) {
            memcpy(out_name, found_ptr, found_len);
            out_name[found_len] = '\0';
            return true;
        }
    }

    return false;
}

/* ==========================================================================
 * Streaming UTF-8 Conversion & Lexbor HTML Chunk Feeding
 * ========================================================================== */

static webr_status_t feed_utf8_chunk_to_lexbor(webr_document_t *doc,
                                               const lxb_char_t *utf8, size_t len) {
    if (len == 0) {
        return WEBR_OK;
    }
    lxb_status_t st = lxb_html_document_parse_chunk(doc->lxb_doc, utf8, len);
    if (st != LXB_STATUS_OK) {
        return WEBR_ERR_OOM;
    }
    return WEBR_OK;
}

static webr_status_t encode_cps_and_feed(webr_document_t *doc, webr_decode_ctx_t *dctx,
                                         const lxb_codepoint_t *cps, size_t count) {
    lxb_encoding_encode_t enc_ctx;
    (void)lxb_encoding_encode_init_single(&enc_ctx, lxb_encoding_data(LXB_ENCODING_UTF_8));

    lxb_char_t       *out_p   = dctx->utf8_buf;
    const lxb_char_t *out_end = dctx->utf8_buf + WEBR_DECODE_UTF8_CAP;

    for (size_t i = 0; i < count; i++) {
        if ((size_t)(out_end - out_p) < 4u) {
            webr_status_t wst = feed_utf8_chunk_to_lexbor(
                doc, dctx->utf8_buf, (size_t)(out_p - dctx->utf8_buf));
            if (wst != WEBR_OK) {
                return wst;
            }
            out_p = dctx->utf8_buf;
        }

        int8_t n = lxb_encoding_encode_utf_8_single(&enc_ctx, &out_p, out_end, cps[i]);
        if (n < 0) {
            (void)lxb_encoding_encode_utf_8_single(
                &enc_ctx, &out_p, out_end, LXB_ENCODING_REPLACEMENT_CODEPOINT);
        }
    }

    if (out_p > dctx->utf8_buf) {
        return feed_utf8_chunk_to_lexbor(
            doc, dctx->utf8_buf, (size_t)(out_p - dctx->utf8_buf));
    }
    return WEBR_OK;
}

static webr_status_t decode_and_feed_bytes(webr_document_t *doc, webr_decode_ctx_t *dctx,
                                           const uint8_t *bytes, size_t len, bool is_eof) {
    if (dctx->is_utf8_passthrough) {
        return feed_utf8_chunk_to_lexbor(doc, (const lxb_char_t *)bytes, len);
    }

    if (len > 0) {
        const lxb_char_t *p   = (const lxb_char_t *)bytes;
        const lxb_char_t *end = p + len;
        lxb_status_t      st  = LXB_STATUS_OK;

        do {
            lxb_encoding_decode_buf_used_set(&dctx->lxb_dec, 0);
            st = dctx->enc_data->decode(&dctx->lxb_dec, &p, end);
            size_t cp_count = lxb_encoding_decode_buf_used(&dctx->lxb_dec);
            if (cp_count > 0) {
                webr_status_t wst = encode_cps_and_feed(doc, dctx, dctx->cp_buf, cp_count);
                if (wst != WEBR_OK) {
                    return wst;
                }
            }
        } while (st == LXB_STATUS_SMALL_BUFFER);
    }

    if (is_eof) {
        lxb_encoding_decode_buf_used_set(&dctx->lxb_dec, 0);
        (void)lxb_encoding_decode_finish(&dctx->lxb_dec);
        size_t cp_count = lxb_encoding_decode_buf_used(&dctx->lxb_dec);
        if (cp_count > 0) {
            return encode_cps_and_feed(doc, dctx, dctx->cp_buf, cp_count);
        }
    }

    return WEBR_OK;
}

static void select_encoding_from_label(webr_document_t *doc, webr_decode_ctx_t *dctx,
                                       const char *label, size_t label_len, bool from_meta) {
    const lxb_encoding_data_t *enc = lxb_encoding_data_by_pre_name(
        (const lxb_char_t *)label, label_len);

    if (!enc) {
        doc->encoding_fallback = true;
        dctx->enc_data         = lxb_encoding_data(LXB_ENCODING_UTF_8);
        return;
    }

    /* WHATWG HTML §13.2.3.2: <meta> specifying UTF-16BE/LE maps to UTF-8 */
    if (from_meta && (enc->encoding == LXB_ENCODING_UTF_16BE
                      || enc->encoding == LXB_ENCODING_UTF_16LE))
    {
        enc = lxb_encoding_data(LXB_ENCODING_UTF_8);
    }

    /* Detect trimmed legacy encodings from cmake/lexbor_encoding_res.c */
    if (enc->encoding != LXB_ENCODING_UTF_8
        && enc->decode == lxb_encoding_decode_utf_8)
    {
        doc->encoding_fallback = true;
        dctx->enc_data         = lxb_encoding_data(LXB_ENCODING_UTF_8);
        return;
    }

    if (enc->encoding == LXB_ENCODING_DEFAULT
        || enc->encoding == LXB_ENCODING_AUTO
        || enc->encoding == LXB_ENCODING_UNDEFINED)
    {
        doc->encoding_fallback = true;
        dctx->enc_data         = lxb_encoding_data(LXB_ENCODING_UTF_8);
        return;
    }

    dctx->enc_data = enc;
}

static webr_status_t decide_and_flush_prescan(webr_document_t *doc, webr_decode_ctx_t *dctx) {
    size_t skip = 0;

    /* 1. BOM has highest precedence */
    lxb_encoding_t bom_enc = lxb_encoding_bom_sniff(
        (const lxb_char_t *)dctx->prescan_buf, dctx->prescan_len);

    if (bom_enc == LXB_ENCODING_UTF_8) {
        dctx->enc_data = lxb_encoding_data(LXB_ENCODING_UTF_8);
        skip           = 3u;
    } else if (bom_enc == LXB_ENCODING_UTF_16BE) {
        dctx->enc_data = lxb_encoding_data(LXB_ENCODING_UTF_16BE);
        skip           = 2u;
    } else if (bom_enc == LXB_ENCODING_UTF_16LE) {
        dctx->enc_data = lxb_encoding_data(LXB_ENCODING_UTF_16LE);
        skip           = 2u;
    } else if (dctx->has_ct_charset) {
        /* 2. Content-Type charset parameter */
        select_encoding_from_label(doc, dctx, dctx->ct_charset, strlen(dctx->ct_charset), false);
    } else {
        /* 3. Prescan first <= 1024 bytes for <meta charset=...> / http-equiv */
        char meta_label[64];
        if (prescan_meta_charset(dctx->prescan_buf, dctx->prescan_len,
                                 meta_label, sizeof(meta_label)))
        {
            select_encoding_from_label(doc, dctx, meta_label, strlen(meta_label), true);
        } else {
            dctx->enc_data = lxb_encoding_data(LXB_ENCODING_UTF_8);
        }
    }

    if (!dctx->enc_data) {
        dctx->enc_data = lxb_encoding_data(LXB_ENCODING_UTF_8);
    }

    if (dctx->enc_data->name) {
        (void)snprintf(doc->encoding_name, sizeof(doc->encoding_name), "%s",
                       (const char *)dctx->enc_data->name);
    } else {
        (void)snprintf(doc->encoding_name, sizeof(doc->encoding_name), "UTF-8");
    }

    dctx->is_utf8_passthrough = (dctx->enc_data->encoding == LXB_ENCODING_UTF_8);
    if (!dctx->is_utf8_passthrough) {
        static const lxb_codepoint_t k_replacement_cp = LXB_ENCODING_REPLACEMENT_CODEPOINT;
        (void)lxb_encoding_decode_init(&dctx->lxb_dec, dctx->enc_data,
                                       dctx->cp_buf, WEBR_DECODE_CP_CAP);
        (void)lxb_encoding_decode_replace_set(&dctx->lxb_dec, &k_replacement_cp, 1u);
    }

    dctx->charset_decided = true;

    if (dctx->prescan_len > skip) {
        return decode_and_feed_bytes(doc, dctx,
                                     dctx->prescan_buf + skip,
                                     dctx->prescan_len - skip,
                                     false);
    }
    return WEBR_OK;
}

/* ==========================================================================
 * Document Lifecycle
 * ========================================================================== */

static uint32_t doc_choose_slab_block_slots(size_t mem_limit_bytes) {
    size_t approx_full_block = (size_t)WEBR_SLAB_DEFAULT_BLOCK_SLOTS
                             * (sizeof(webr_node_slot_t) + 16u);
    if (mem_limit_bytes > 0 && mem_limit_bytes < approx_full_block * 2u) {
        return 64u;
    }
    return WEBR_SLAB_DEFAULT_BLOCK_SLOTS;
}

webr_document_t *webr_doc_create(uint16_t doc_seq, size_t mem_limit_bytes, const char *base_url) {
    webr_document_t *doc = (webr_document_t *)calloc(1u, sizeof(webr_document_t));
    if (!doc) {
        return NULL;
    }

    doc->doc_seq     = doc_seq;
    doc->dom_epoch   = 0;
    doc->style_epoch = 1u;
    (void)snprintf(doc->encoding_name, sizeof(doc->encoding_name), "UTF-8");

    webr_budget_init(&doc->budget, mem_limit_bytes);
    webr_arena_init(&doc->arena, WEBR_ARENA_DEFAULT_CHUNK_SIZE, &doc->budget);
    webr_slab_init(&doc->node_slab, sizeof(webr_node_slot_t),
                   doc_choose_slab_block_slots(mem_limit_bytes), &doc->budget);

    doc->journal = (webr_mut_entry_t *)calloc(WEBR_DOM_JOURNAL_CAP, sizeof(webr_mut_entry_t));
    if (!doc->journal) {
        webr_doc_destroy(doc);
        return NULL;
    }

    if (base_url) {
        doc->base_url = dom_strdup_plain(base_url);
        if (!doc->base_url) {
            webr_doc_destroy(doc);
            return NULL;
        }
    }

    doc->minstyle = webr_minstyle_create(&doc->budget);
    if (!doc->minstyle) {
        webr_doc_destroy(doc);
        return NULL;
    }

    doc->lxb_doc = lxb_html_document_create();
    if (!doc->lxb_doc) {
        webr_doc_destroy(doc);
        return NULL;
    }

    return doc;
}

void webr_doc_destroy(webr_document_t *doc) {
    if (!doc) {
        return;
    }

    if (doc->decode_ctx) {
        free(doc->decode_ctx);
        doc->decode_ctx = NULL;
    }

    doc_free_all_slot_payloads(doc);

    if (doc->minstyle) {
        webr_minstyle_destroy(doc->minstyle);
        doc->minstyle = NULL;
    }

    if (doc->lxb_doc) {
        (void)lxb_html_document_destroy(doc->lxb_doc);
        doc->lxb_doc = NULL;
    }

    webr_slab_destroy(&doc->node_slab);
    webr_arena_destroy(&doc->arena);

    free(doc->journal);
    free(doc->base_url);
    free(doc);
}

/* ==========================================================================
 * Streaming HTML5 Parse API
 * ========================================================================== */

static void doc_reset_for_reparse(webr_document_t *doc) {
    if (doc->decode_ctx) {
        free(doc->decode_ctx);
        doc->decode_ctx = NULL;
    }

    doc_free_all_slot_payloads(doc);

    if (doc->lxb_doc) {
        (void)lxb_html_document_destroy(doc->lxb_doc);
        doc->lxb_doc = NULL;
    }

    webr_slab_destroy(&doc->node_slab);
    webr_arena_reset(&doc->arena);

    if (doc->minstyle) {
        webr_minstyle_destroy(doc->minstyle);
        doc->minstyle = NULL;
    }

    webr_slab_init(&doc->node_slab, sizeof(webr_node_slot_t),
                   doc_choose_slab_block_slots(doc->budget.limit_bytes), &doc->budget);

    doc->active_node_id    = WEBR_NODE_ID_NULL;
    doc->encoding_fallback = false;
    doc->parse_active      = false;
    doc->journal_overflow  = false;
    doc->journal_head      = 0;
    doc->journal_count     = 0;
    (void)snprintf(doc->encoding_name, sizeof(doc->encoding_name), "UTF-8");
}

webr_status_t webr_doc_parse_begin(webr_document_t *doc, const char *content_type_charset) {
    if (!doc) {
        return WEBR_ERR_INVALID_ARG;
    }

    /* Reset prior state if reusing document or restarting parse */
    if (doc->parse_active || webr_slab_live_count(&doc->node_slab) > 0) {
        doc_reset_for_reparse(doc);
    }

    if (!doc->minstyle) {
        doc->minstyle = webr_minstyle_create(&doc->budget);
        if (!doc->minstyle) {
            return (doc->budget.limit_bytes > 0) ? WEBR_ERR_RESOURCE_LIMIT : WEBR_ERR_OOM;
        }
    }

    if (!doc->lxb_doc) {
        doc->lxb_doc = lxb_html_document_create();
        if (!doc->lxb_doc) {
            return WEBR_ERR_OOM;
        }
    }

    webr_decode_ctx_t *dctx = (webr_decode_ctx_t *)calloc(1u, sizeof(webr_decode_ctx_t));
    if (!dctx) {
        return WEBR_ERR_OOM;
    }

    if (content_type_charset && content_type_charset[0] != '\0') {
        const char *tok_ptr = NULL;
        size_t      tok_len = 0;
        if (extract_charset_token(content_type_charset, strlen(content_type_charset),
                                  &tok_ptr, &tok_len, false))
        {
            if (tok_len >= sizeof(dctx->ct_charset)) {
                tok_len = sizeof(dctx->ct_charset) - 1u;
            }
            memcpy(dctx->ct_charset, tok_ptr, tok_len);
            dctx->ct_charset[tok_len] = '\0';
            dctx->has_ct_charset      = true;
        }
    }

    if (lxb_html_document_parse_chunk_begin(doc->lxb_doc) != LXB_STATUS_OK) {
        free(dctx);
        return WEBR_ERR_OOM;
    }

    doc->decode_ctx        = dctx;
    doc->encoding_fallback = false;
    doc->parse_active      = true;
    return WEBR_OK;
}

webr_status_t webr_doc_parse_chunk(webr_document_t *doc, const char *bytes, size_t len) {
    if (!doc || !doc->parse_active || !doc->decode_ctx) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (len == 0) {
        return WEBR_OK;
    }
    if (!bytes) {
        return WEBR_ERR_INVALID_ARG;
    }

    webr_decode_ctx_t *dctx = (webr_decode_ctx_t *)doc->decode_ctx;
    const uint8_t     *src  = (const uint8_t *)bytes;

    if (!dctx->charset_decided) {
        /* If Content-Type charset is known, we only need 3 bytes to check BOM.
         * Otherwise accumulate up to WEBR_PRESCAN_LIMIT (1024) bytes for <meta> prescan. */
        size_t target = dctx->has_ct_charset ? 3u : WEBR_PRESCAN_LIMIT;
        size_t need   = (dctx->prescan_len < target) ? (target - dctx->prescan_len) : 0u;
        size_t take   = (len < need) ? len : need;

        if (take > 0) {
            memcpy(dctx->prescan_buf + dctx->prescan_len, src, take);
            dctx->prescan_len += take;
            src               += take;
            len               -= take;
        }

        /* Early BOM check when >= 3 bytes accumulated */
        bool has_bom = false;
        if (dctx->prescan_len >= 3u) {
            lxb_encoding_t b = lxb_encoding_bom_sniff(
                (const lxb_char_t *)dctx->prescan_buf, dctx->prescan_len);
            has_bom = (b == LXB_ENCODING_UTF_8 || b == LXB_ENCODING_UTF_16BE
                       || b == LXB_ENCODING_UTF_16LE);
        }

        if (has_bom || dctx->prescan_len >= target) {
            webr_status_t wst = decide_and_flush_prescan(doc, dctx);
            if (wst != WEBR_OK) {
                return wst;
            }
        }
    }

    if (len > 0 && dctx->charset_decided) {
        return decode_and_feed_bytes(doc, dctx, src, len, false);
    }

    return WEBR_OK;
}

webr_status_t webr_doc_parse_end(webr_document_t *doc) {
    if (!doc || !doc->parse_active || !doc->decode_ctx) {
        return WEBR_ERR_INVALID_ARG;
    }

    webr_decode_ctx_t *dctx = (webr_decode_ctx_t *)doc->decode_ctx;
    webr_status_t      wst  = WEBR_OK;

    if (!dctx->charset_decided) {
        wst = decide_and_flush_prescan(doc, dctx);
    }

    if (wst == WEBR_OK) {
        wst = decode_and_feed_bytes(doc, dctx, NULL, 0, true);
    }

    free(dctx);
    doc->decode_ctx   = NULL;
    doc->parse_active = false;

    lxb_status_t lxb_st = lxb_html_document_parse_chunk_end(doc->lxb_doc);
    if (wst != WEBR_OK) {
        return wst;
    }
    if (lxb_st != LXB_STATUS_OK) {
        return WEBR_ERR_OOM;
    }

    /* Index entire DOM tree into generational slab (enforcing MAX_NODES & budget) */
    lxb_dom_node_t *root = lxb_dom_interface_node(doc->lxb_doc);
    wst = webr_doc_index_subtree(doc, root, true);
    if (wst != WEBR_OK) {
        return wst;
    }

    /* Collect inline <style> tags into Min-Style engine */
    wst = webr_style_collect_doc_styles(doc);
    if (wst != WEBR_OK) {
        return wst;
    }

    doc->dom_epoch++;
    return WEBR_OK;
}

webr_status_t webr_doc_parse_buffer(webr_document_t *doc, const char *bytes, size_t len,
                                    const char *content_type_charset) {
    if (!doc) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (len > 0 && !bytes) {
        return WEBR_ERR_INVALID_ARG;
    }

    webr_status_t st = webr_doc_parse_begin(doc, content_type_charset);
    if (st != WEBR_OK) {
        return st;
    }

    if (len > 0) {
        st = webr_doc_parse_chunk(doc, bytes, len);
        if (st != WEBR_OK) {
            if (doc->decode_ctx) {
                free(doc->decode_ctx);
                doc->decode_ctx = NULL;
            }
            doc->parse_active = false;
            (void)lxb_html_document_parse_chunk_end(doc->lxb_doc);
            return st;
        }
    }

    return webr_doc_parse_end(doc);
}

/* ==========================================================================
 * Generational Node Handle Table & Subtree Indexing
 * ========================================================================== */

webr_node_slot_t *webr_doc_slot_for_lxb(webr_document_t *doc, lxb_dom_node_t *node) {
    if (!doc || !node) {
        return NULL;
    }
    uint32_t slot_idx = (uint32_t)(uintptr_t)node->user;
    if (slot_idx == 0) {
        return NULL;
    }
    webr_node_slot_t *slot = (webr_node_slot_t *)webr_slab_get_slot(&doc->node_slab, slot_idx);
    if (!slot || slot->lxb_node != node) {
        return NULL;
    }
    return slot;
}

webr_node_id_t webr_doc_id_for_lxb(webr_document_t *doc, lxb_dom_node_t *node) {
    webr_node_slot_t *slot = webr_doc_slot_for_lxb(doc, node);
    if (!slot) {
        return WEBR_NODE_ID_NULL;
    }
    return webr_node_id_make(doc->doc_seq, slot->gen, slot->slot_idx);
}

webr_node_slot_t *webr_doc_resolve_id(const webr_document_t *doc, webr_node_id_t id) {
    if (!doc || id == WEBR_NODE_ID_NULL) {
        return NULL;
    }
    return (webr_node_slot_t *)webr_slab_resolve(&doc->node_slab, doc->doc_seq, id);
}

webr_status_t webr_doc_index_subtree(webr_document_t *doc, lxb_dom_node_t *root, bool in_tree) {
    if (!doc || !root) {
        return WEBR_ERR_INVALID_ARG;
    }

    lxb_dom_node_t *cur = root;
    while (cur) {
        webr_node_slot_t *slot = webr_doc_slot_for_lxb(doc, cur);
        if (!slot) {
            if (webr_slab_live_count(&doc->node_slab) >= WEBR_DOM_MAX_NODES) {
                return WEBR_ERR_RESOURCE_LIMIT;
            }
            webr_node_id_t id = WEBR_NODE_ID_NULL;
            slot = (webr_node_slot_t *)webr_slab_alloc(&doc->node_slab, doc->doc_seq, &id);
            if (!slot) {
                return (doc->budget.limit_bytes > 0) ? WEBR_ERR_RESOURCE_LIMIT : WEBR_ERR_OOM;
            }
            slot->lxb_node = cur;
            slot->slot_idx = webr_node_id_slot(id);
            slot->gen      = webr_node_id_gen(id);
            cur->user      = (void *)(uintptr_t)slot->slot_idx;
        }

        slot->flags &= ~WEBR_NF_STYLE_VALID;
        if (in_tree) {
            slot->flags |= WEBR_NF_IN_TREE;
        } else {
            slot->flags &= ~WEBR_NF_IN_TREE;
        }

        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_dom_element_t *el = lxb_dom_interface_element(cur);
            if (element_has_inline_click_attr(el)) {
                slot->flags |= WEBR_NF_HAS_CLICK_LISTENER;
            }
        }

        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur != root && !cur->next) {
                cur = cur->parent;
            }
            if (cur == root) {
                break;
            }
            cur = cur->next;
        }
    }

    return WEBR_OK;
}

/* ==========================================================================
 * Unified DOM Mutation API & Mutation Journal
 * ========================================================================== */

webr_status_t webr_dom_set_dirty_value(webr_document_t *doc, webr_node_slot_t *slot,
                                       const char *val, size_t len) {
    if (!doc || !slot || !slot->lxb_node) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (len > 0 && !val) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (len > (size_t)UINT32_MAX - 1u) {
        return WEBR_ERR_RESOURCE_LIMIT;
    }

    char *copy = (char *)webr_budget_malloc(&doc->budget, len + 1u);
    if (!copy) {
        return (doc->budget.limit_bytes > 0) ? WEBR_ERR_RESOURCE_LIMIT : WEBR_ERR_OOM;
    }
    if (len > 0) {
        memcpy(copy, val, len);
    }
    copy[len] = '\0';

    if (slot->dirty_value) {
        webr_budget_free(&doc->budget, slot->dirty_value, (size_t)slot->dirty_val_len + 1u);
    }

    slot->dirty_value   = copy;
    slot->dirty_val_len = (uint32_t)len;
    slot->flags        |= WEBR_NF_DIRTY_VALUE;

    webr_node_id_t tid = webr_node_id_make(doc->doc_seq, slot->gen, slot->slot_idx);
    doc_record_mutation(doc, WEBR_MUT_FORM_STATE, tid, WEBR_NODE_ID_NULL, false);
    return WEBR_OK;
}

webr_status_t webr_dom_set_checked(webr_document_t *doc, webr_node_slot_t *slot, bool checked) {
    if (!doc || !slot || !slot->lxb_node) {
        return WEBR_ERR_INVALID_ARG;
    }

    slot->flags |= WEBR_NF_DIRTY_CHECKED;
    if (checked) {
        slot->flags |= WEBR_NF_CHECKED;
    } else {
        slot->flags &= ~WEBR_NF_CHECKED;
    }

    webr_node_id_t tid = webr_node_id_make(doc->doc_seq, slot->gen, slot->slot_idx);
    doc_record_mutation(doc, WEBR_MUT_FORM_STATE, tid, WEBR_NODE_ID_NULL, true);
    return WEBR_OK;
}

webr_status_t webr_dom_set_selected(webr_document_t *doc, webr_node_slot_t *slot, bool selected) {
    if (!doc || !slot || !slot->lxb_node) {
        return WEBR_ERR_INVALID_ARG;
    }

    slot->flags |= WEBR_NF_DIRTY_SELECTED;
    if (selected) {
        slot->flags |= WEBR_NF_SELECTED;
    } else {
        slot->flags &= ~WEBR_NF_SELECTED;
    }

    webr_node_id_t tid = webr_node_id_make(doc->doc_seq, slot->gen, slot->slot_idx);
    doc_record_mutation(doc, WEBR_MUT_FORM_STATE, tid, WEBR_NODE_ID_NULL, true);
    return WEBR_OK;
}

webr_status_t webr_dom_set_attr(webr_document_t *doc, webr_node_slot_t *slot,
                                const char *name, size_t name_len,
                                const char *val, size_t val_len) {
    if (!doc || !slot || !slot->lxb_node || !name || name_len == 0) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (val_len > 0 && !val) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (slot->lxb_node->type != LXB_DOM_NODE_TYPE_ELEMENT) {
        return WEBR_ERR_INVALID_ARG;
    }

    lxb_dom_element_t *el = lxb_dom_interface_element(slot->lxb_node);

    dom_tmp_cstr_t obs_name;
    dom_tmp_cstr_t obs_old;
    dom_tmp_cstr_init(&obs_name);
    dom_tmp_cstr_init(&obs_old);

    if (doc->observer_cb) {
        (void)dom_tmp_cstr_copy(&obs_name, name, name_len);
        lxb_dom_attr_t *existing = lxb_dom_element_attr_by_name(
            el, (const lxb_char_t *)name, name_len);
        if (existing) {
            size_t            ov_len = 0;
            const lxb_char_t *ov     = lxb_dom_attr_value(existing, &ov_len);
            (void)dom_tmp_cstr_copy(&obs_old, ov ? (const char *)ov : "", ov_len);
        }
    }

    const lxb_char_t *vptr = (const lxb_char_t *)(val ? val : "");
    lxb_dom_attr_t   *attr = lxb_dom_element_set_attribute(
        el, (const lxb_char_t *)name, name_len, vptr, val_len);
    if (!attr) {
        dom_tmp_cstr_free(&obs_old);
        dom_tmp_cstr_free(&obs_name);
        return WEBR_ERR_OOM;
    }

    if (attr_is_inline_click(name, name_len)) {
        slot->flags |= WEBR_NF_HAS_CLICK_LISTENER;
    }

    bool           bump_style = attr_affects_style(name, name_len);
    webr_node_id_t tid        = webr_node_id_make(doc->doc_seq, slot->gen, slot->slot_idx);
    doc_record_mutation(doc, WEBR_MUT_ATTR, tid, WEBR_NODE_ID_NULL, bump_style);
    doc_notify_observer(doc, WEBR_MUT_ATTR, tid, WEBR_NODE_ID_NULL, obs_name.ptr, obs_old.ptr);

    dom_tmp_cstr_free(&obs_old);
    dom_tmp_cstr_free(&obs_name);
    return WEBR_OK;
}

webr_status_t webr_dom_remove_attr(webr_document_t *doc, webr_node_slot_t *slot,
                                   const char *name, size_t name_len) {
    if (!doc || !slot || !slot->lxb_node || !name || name_len == 0) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (slot->lxb_node->type != LXB_DOM_NODE_TYPE_ELEMENT) {
        return WEBR_ERR_INVALID_ARG;
    }

    lxb_dom_element_t *el = lxb_dom_interface_element(slot->lxb_node);

    dom_tmp_cstr_t obs_name;
    dom_tmp_cstr_t obs_old;
    dom_tmp_cstr_init(&obs_name);
    dom_tmp_cstr_init(&obs_old);

    if (doc->observer_cb) {
        (void)dom_tmp_cstr_copy(&obs_name, name, name_len);
        lxb_dom_attr_t *existing = lxb_dom_element_attr_by_name(
            el, (const lxb_char_t *)name, name_len);
        if (existing) {
            size_t            ov_len = 0;
            const lxb_char_t *ov     = lxb_dom_attr_value(existing, &ov_len);
            (void)dom_tmp_cstr_copy(&obs_old, ov ? (const char *)ov : "", ov_len);
        }
    }

    lxb_status_t st = lxb_dom_element_remove_attribute(
        el, (const lxb_char_t *)name, name_len);
    if (st != LXB_STATUS_OK) {
        dom_tmp_cstr_free(&obs_old);
        dom_tmp_cstr_free(&obs_name);
        return WEBR_ERR_INTERNAL;
    }

    if (attr_is_inline_click(name, name_len) && !slot->listeners
        && !element_has_inline_click_attr(el))
    {
        slot->flags &= ~WEBR_NF_HAS_CLICK_LISTENER;
    }

    bool           bump_style = attr_affects_style(name, name_len);
    webr_node_id_t tid        = webr_node_id_make(doc->doc_seq, slot->gen, slot->slot_idx);
    doc_record_mutation(doc, WEBR_MUT_ATTR, tid, WEBR_NODE_ID_NULL, bump_style);
    doc_notify_observer(doc, WEBR_MUT_ATTR, tid, WEBR_NODE_ID_NULL, obs_name.ptr, obs_old.ptr);

    dom_tmp_cstr_free(&obs_old);
    dom_tmp_cstr_free(&obs_name);
    return WEBR_OK;
}

webr_status_t webr_dom_set_text(webr_document_t *doc, webr_node_slot_t *slot,
                                const char *text, size_t len) {
    if (!doc || !slot || !slot->lxb_node) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (len > 0 && !text) {
        return WEBR_ERR_INVALID_ARG;
    }

    lxb_dom_node_t *node = slot->lxb_node;

    dom_tmp_cstr_t obs_old;
    dom_tmp_cstr_init(&obs_old);
    if (doc->observer_cb) {
        if (node->type == LXB_DOM_NODE_TYPE_TEXT
            || node->type == LXB_DOM_NODE_TYPE_COMMENT
            || node->type == LXB_DOM_NODE_TYPE_PROCESSING_INSTRUCTION
            || node->type == LXB_DOM_NODE_TYPE_CDATA_SECTION)
        {
            const lxb_dom_character_data_t *cd = lxb_dom_interface_character_data(node);
            const char *s = cd->data.data ? (const char *)cd->data.data : "";
            (void)dom_tmp_cstr_copy(&obs_old, s, cd->data.length);
        } else if (node->type == LXB_DOM_NODE_TYPE_ELEMENT
                   || node->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT)
        {
            size_t      ov_len = 0;
            lxb_char_t *ov     = lxb_dom_node_text_content(node, &ov_len);
            if (ov) {
                (void)dom_tmp_cstr_copy(&obs_old, (const char *)ov, ov_len);
                (void)lxb_dom_document_destroy_text(node->owner_document, ov);
            } else {
                (void)dom_tmp_cstr_copy(&obs_old, "", 0u);
            }
        }
    }

    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT
        || node->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT)
    {
        /* Release old descendant slots before Lexbor destroys old children */
        doc_release_descendant_slots(doc, node);
    }

    const lxb_char_t *tptr = (const lxb_char_t *)(text ? text : "");
    lxb_status_t      st   = lxb_dom_node_text_content_set(node, tptr, len);
    if (st != LXB_STATUS_OK) {
        dom_tmp_cstr_free(&obs_old);
        return WEBR_ERR_OOM;
    }

    if (node->type == LXB_DOM_NODE_TYPE_ELEMENT
        || node->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT)
    {
        webr_status_t ist = webr_doc_index_subtree(
            doc, node, (slot->flags & WEBR_NF_IN_TREE) != 0);
        if (ist != WEBR_OK) {
            dom_tmp_cstr_free(&obs_old);
            return ist;
        }
    }

    bool is_style = node_is_style_or_in_style(node);
    if (is_style) {
        webr_status_t sst = webr_style_collect_doc_styles(doc);
        if (sst != WEBR_OK) {
            dom_tmp_cstr_free(&obs_old);
            return sst;
        }
    }

    webr_node_id_t tid = webr_node_id_make(doc->doc_seq, slot->gen, slot->slot_idx);
    doc_record_mutation(doc, WEBR_MUT_TEXT, tid, WEBR_NODE_ID_NULL, is_style);
    doc_notify_observer(doc, WEBR_MUT_TEXT, tid, WEBR_NODE_ID_NULL, NULL, obs_old.ptr);

    dom_tmp_cstr_free(&obs_old);
    return WEBR_OK;
}

webr_status_t webr_dom_reset_form(webr_document_t *doc, lxb_dom_element_t *form_el) {
    if (!doc || !form_el) {
        return WEBR_ERR_INVALID_ARG;
    }

    lxb_dom_node_t *root = lxb_dom_interface_node(form_el);
    lxb_dom_node_t *cur  = root->first_child;

    while (cur) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_tag_id_t tag = cur->local_name;
            if (tag == LXB_TAG_INPUT || tag == LXB_TAG_TEXTAREA
                || tag == LXB_TAG_SELECT || tag == LXB_TAG_OPTION)
            {
                webr_node_slot_t *slot = webr_doc_slot_for_lxb(doc, cur);
                if (slot) {
                    bool changed    = false;
                    bool bump_style = false;

                    if (slot->flags & WEBR_NF_DIRTY_VALUE) {
                        if (slot->dirty_value) {
                            webr_budget_free(&doc->budget, slot->dirty_value,
                                             (size_t)slot->dirty_val_len + 1u);
                            slot->dirty_value   = NULL;
                            slot->dirty_val_len = 0;
                        }
                        slot->flags &= ~WEBR_NF_DIRTY_VALUE;
                        changed      = true;
                    }
                    if (slot->flags & WEBR_NF_DIRTY_CHECKED) {
                        slot->flags &= ~(WEBR_NF_DIRTY_CHECKED | WEBR_NF_CHECKED);
                        changed      = true;
                        bump_style   = true;
                    }
                    if (slot->flags & WEBR_NF_DIRTY_SELECTED) {
                        slot->flags &= ~(WEBR_NF_DIRTY_SELECTED | WEBR_NF_SELECTED);
                        changed      = true;
                        bump_style   = true;
                    }

                    if (changed) {
                        webr_node_id_t tid = webr_node_id_make(
                            doc->doc_seq, slot->gen, slot->slot_idx);
                        doc_record_mutation(doc, WEBR_MUT_FORM_STATE,
                                            tid, WEBR_NODE_ID_NULL, bump_style);
                    }
                }
            }
        }

        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur != root && !cur->next) {
                cur = cur->parent;
            }
            if (cur == root) {
                break;
            }
            cur = cur->next;
        }
    }

    return WEBR_OK;
}

/* ==========================================================================
 * Tree Mutations, HTML Fragment Parsing & Serialization (M2 Tier-1 DOM APIs)
 * ========================================================================== */

void webr_dom_set_observer_cb(webr_document_t *doc, webr_dom_observer_cb cb, void *ud) {
    if (!doc) {
        return;
    }
    doc->observer_cb = cb;
    doc->observer_ud = ud;
}

void webr_dom_set_subtree_in_tree(webr_document_t *doc, lxb_dom_node_t *root, bool in_tree) {
    if (!doc || !root) {
        return;
    }

    lxb_dom_node_t *cur = root;
    while (cur) {
        webr_node_slot_t *slot = webr_doc_slot_for_lxb(doc, cur);
        if (!slot && in_tree) {
            if (webr_slab_live_count(&doc->node_slab) < WEBR_DOM_MAX_NODES) {
                webr_node_id_t id = WEBR_NODE_ID_NULL;
                slot = (webr_node_slot_t *)webr_slab_alloc(&doc->node_slab, doc->doc_seq, &id);
                if (slot) {
                    slot->lxb_node = cur;
                    slot->slot_idx = webr_node_id_slot(id);
                    slot->gen      = webr_node_id_gen(id);
                    cur->user      = (void *)(uintptr_t)slot->slot_idx;
                }
            }
        }

        if (slot) {
            slot->flags &= ~WEBR_NF_STYLE_VALID;
            if (in_tree) {
                slot->flags |= WEBR_NF_IN_TREE;
                if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
                    lxb_dom_element_t *el = lxb_dom_interface_element(cur);
                    if (element_has_inline_click_attr(el)) {
                        slot->flags |= WEBR_NF_HAS_CLICK_LISTENER;
                    }
                }
            } else {
                slot->flags &= ~WEBR_NF_IN_TREE;
            }
        }

        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur != root && !cur->next) {
                cur = cur->parent;
            }
            if (cur == root) {
                break;
            }
            cur = cur->next;
        }
    }
}

static bool node_is_in_tree(webr_document_t *doc, lxb_dom_node_t *node) {
    if (!doc || !node) {
        return false;
    }
    lxb_dom_node_t *doc_node = doc->lxb_doc ? lxb_dom_interface_node(doc->lxb_doc) : NULL;
    for (lxb_dom_node_t *cur = node; cur != NULL; cur = cur->parent) {
        if (cur == doc_node || cur->type == LXB_DOM_NODE_TYPE_DOCUMENT) {
            return true;
        }
        webr_node_slot_t *slot = webr_doc_slot_for_lxb(doc, cur);
        if (slot) {
            return (slot->flags & WEBR_NF_IN_TREE) != 0;
        }
    }
    return false;
}

static bool node_is_ancestor_or_self(const lxb_dom_node_t *maybe_anc,
                                     const lxb_dom_node_t *node) {
    for (const lxb_dom_node_t *cur = node; cur != NULL; cur = cur->parent) {
        if (cur == maybe_anc) {
            return true;
        }
    }
    return false;
}

static void subtree_inspect_style_impact(const lxb_dom_node_t *parent,
                                         const lxb_dom_node_t *root,
                                         bool *out_has_element,
                                         bool *out_affects_style) {
    bool has_el    = false;
    bool aff_style = node_is_style_or_in_style(parent);

    const lxb_dom_node_t *cur = root;
    while (cur) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            has_el = true;
            if (cur->local_name == LXB_TAG_STYLE) {
                aff_style = true;
            }
            if (has_el && aff_style) {
                break;
            }
        }
        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur != root && !cur->next) {
                cur = cur->parent;
            }
            if (cur == root) {
                break;
            }
            cur = cur->next;
        }
    }

    *out_has_element   = has_el;
    *out_affects_style = aff_style;
}

static webr_status_t doc_ensure_node_slot(webr_document_t *doc, lxb_dom_node_t *node,
                                          bool in_tree) {
    if (!doc || !node) {
        return WEBR_ERR_INVALID_ARG;
    }
    webr_node_slot_t *slot = webr_doc_slot_for_lxb(doc, node);
    if (!slot) {
        if (webr_slab_live_count(&doc->node_slab) >= WEBR_DOM_MAX_NODES) {
            return WEBR_ERR_RESOURCE_LIMIT;
        }
        webr_node_id_t id = WEBR_NODE_ID_NULL;
        slot = (webr_node_slot_t *)webr_slab_alloc(&doc->node_slab, doc->doc_seq, &id);
        if (!slot) {
            return (doc->budget.limit_bytes > 0) ? WEBR_ERR_RESOURCE_LIMIT : WEBR_ERR_OOM;
        }
        slot->lxb_node = node;
        slot->slot_idx = webr_node_id_slot(id);
        slot->gen      = webr_node_id_gen(id);
        node->user     = (void *)(uintptr_t)slot->slot_idx;
    }
    if (in_tree) {
        slot->flags |= WEBR_NF_IN_TREE;
    }
    return WEBR_OK;
}

static webr_status_t dom_insert_single_node(webr_document_t *doc, lxb_dom_node_t *parent,
                                            lxb_dom_node_t *child, lxb_dom_node_t *ref_child,
                                            bool parent_in_tree) {
    if (ref_child == child) {
        ref_child = child->next;
    }

    if (child->parent != NULL) {
        if (child->parent->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) {
            lxb_dom_node_remove(child);
        } else {
            webr_status_t rst = webr_dom_remove_child(doc, child->parent, child);
            if (rst != WEBR_OK) {
                return rst;
            }
        }
    }

    if (ref_child != NULL) {
        lxb_dom_node_insert_before(ref_child, child);
    } else {
        lxb_dom_node_insert_child(parent, child);
    }

    if (parent_in_tree) {
        webr_status_t ist = webr_doc_index_subtree(doc, child, true);
        if (ist != WEBR_OK) {
            return ist;
        }
    } else {
        webr_dom_set_subtree_in_tree(doc, child, false);
    }

    bool has_el    = false;
    bool aff_style = false;
    subtree_inspect_style_impact(parent, child, &has_el, &aff_style);

    if (aff_style && parent_in_tree) {
        webr_status_t sst = webr_style_collect_doc_styles(doc);
        if (sst != WEBR_OK) {
            return sst;
        }
    }

    webr_node_id_t parent_id = webr_doc_id_for_lxb(doc, parent);
    webr_node_id_t child_id  = webr_doc_id_for_lxb(doc, child);
    doc_record_mutation(doc, WEBR_MUT_CHILD_ADD, parent_id, child_id, has_el || aff_style);
    doc_notify_observer(doc, WEBR_MUT_CHILD_ADD, parent_id, child_id, NULL, NULL);
    return WEBR_OK;
}

webr_status_t webr_dom_insert_before(webr_document_t *doc, lxb_dom_node_t *parent,
                                     lxb_dom_node_t *new_child, lxb_dom_node_t *ref_child) {
    if (!doc || !parent || !new_child) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (ref_child != NULL && ref_child->parent != parent) {
        return WEBR_ERR_NOT_FOUND;
    }
    if (node_is_ancestor_or_self(new_child, parent)) {
        return WEBR_ERR_INVALID_ARG;
    }

    bool parent_in_tree = node_is_in_tree(doc, parent);
    if (parent_in_tree && !webr_doc_slot_for_lxb(doc, parent)) {
        webr_status_t pst = doc_ensure_node_slot(doc, parent, true);
        if (pst != WEBR_OK) {
            return pst;
        }
    }

    if (new_child->type == LXB_DOM_NODE_TYPE_DOCUMENT_FRAGMENT) {
        while (new_child->first_child != NULL) {
            lxb_dom_node_t *fc = new_child->first_child;
            webr_status_t   st = dom_insert_single_node(doc, parent, fc, ref_child,
                                                        parent_in_tree);
            if (st != WEBR_OK) {
                return st;
            }
        }
        return WEBR_OK;
    }

    return dom_insert_single_node(doc, parent, new_child, ref_child, parent_in_tree);
}

webr_status_t webr_dom_append_child(webr_document_t *doc, lxb_dom_node_t *parent,
                                    lxb_dom_node_t *child) {
    return webr_dom_insert_before(doc, parent, child, NULL);
}

webr_status_t webr_dom_remove_child(webr_document_t *doc, lxb_dom_node_t *parent,
                                    lxb_dom_node_t *child) {
    if (!doc || !parent || !child) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (child->parent != parent) {
        return WEBR_ERR_NOT_FOUND;
    }

    bool parent_in_tree = node_is_in_tree(doc, parent);
    bool has_el         = false;
    bool aff_style      = false;
    subtree_inspect_style_impact(parent, child, &has_el, &aff_style);

    webr_node_id_t parent_id = webr_doc_id_for_lxb(doc, parent);
    webr_node_id_t child_id  = webr_doc_id_for_lxb(doc, child);

    /* Remove from Lexbor tree without destroying the node or its slab slot */
    lxb_dom_node_remove(child);
    webr_dom_set_subtree_in_tree(doc, child, false);

    if (aff_style && parent_in_tree) {
        webr_status_t sst = webr_style_collect_doc_styles(doc);
        if (sst != WEBR_OK) {
            return sst;
        }
    }

    doc_record_mutation(doc, WEBR_MUT_CHILD_REM, parent_id, child_id, has_el || aff_style);
    doc_notify_observer(doc, WEBR_MUT_CHILD_REM, parent_id, child_id, NULL, NULL);
    return WEBR_OK;
}

webr_status_t webr_dom_replace_child(webr_document_t *doc, lxb_dom_node_t *parent,
                                     lxb_dom_node_t *new_child, lxb_dom_node_t *old_child) {
    if (!doc || !parent || !new_child || !old_child) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (old_child->parent != parent) {
        return WEBR_ERR_NOT_FOUND;
    }
    if (node_is_ancestor_or_self(new_child, parent)) {
        return WEBR_ERR_INVALID_ARG;
    }

    lxb_dom_node_t *ref_child = old_child->next;
    if (ref_child == new_child) {
        ref_child = new_child->next;
    }

    webr_status_t st = webr_dom_remove_child(doc, parent, old_child);
    if (st != WEBR_OK) {
        return st;
    }

    return webr_dom_insert_before(doc, parent, new_child, ref_child);
}

webr_status_t webr_dom_set_inner_html(webr_document_t *doc, lxb_dom_element_t *el,
                                      const char *html, size_t len) {
    if (!doc || !doc->lxb_doc || !el) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (len > 0 && !html) {
        return WEBR_ERR_INVALID_ARG;
    }

    lxb_dom_node_t *frag_root = NULL;
    if (len > 0) {
        frag_root = lxb_html_document_parse_fragment(
            doc->lxb_doc, el, (const lxb_char_t *)html, len);
        if (!frag_root) {
            return WEBR_ERR_OOM;
        }
    }

    lxb_dom_node_t *parent         = lxb_dom_interface_node(el);
    bool            parent_in_tree = node_is_in_tree(doc, parent);
    if (parent_in_tree && !webr_doc_slot_for_lxb(doc, parent)) {
        webr_status_t pst = doc_ensure_node_slot(doc, parent, true);
        if (pst != WEBR_OK) {
            if (frag_root) {
                (void)lxb_dom_node_destroy_deep(frag_root);
            }
            return pst;
        }
    }

    webr_node_id_t parent_id = webr_doc_id_for_lxb(doc, parent);

    while (parent->first_child != NULL) {
        lxb_dom_node_t *old_c     = parent->first_child;
        bool            has_el    = false;
        bool            aff_style = false;
        subtree_inspect_style_impact(parent, old_c, &has_el, &aff_style);

        webr_node_id_t old_cid = webr_doc_id_for_lxb(doc, old_c);
        lxb_dom_node_remove(old_c);
        webr_dom_set_subtree_in_tree(doc, old_c, false);

        if (aff_style && parent_in_tree) {
            webr_status_t sst = webr_style_collect_doc_styles(doc);
            if (sst != WEBR_OK) {
                if (frag_root) {
                    (void)lxb_dom_node_destroy_deep(frag_root);
                }
                return sst;
            }
        }

        doc_record_mutation(doc, WEBR_MUT_CHILD_REM, parent_id, old_cid, has_el || aff_style);
        doc_notify_observer(doc, WEBR_MUT_CHILD_REM, parent_id, old_cid, NULL, NULL);
    }

    if (frag_root != NULL) {
        while (frag_root->first_child != NULL) {
            lxb_dom_node_t *new_c = frag_root->first_child;
            lxb_dom_node_remove(new_c);
            lxb_dom_node_insert_child(parent, new_c);

            if (parent_in_tree) {
                webr_status_t ist = webr_doc_index_subtree(doc, new_c, true);
                if (ist != WEBR_OK) {
                    (void)lxb_dom_node_destroy_deep(frag_root);
                    return ist;
                }
            } else {
                webr_dom_set_subtree_in_tree(doc, new_c, false);
            }

            bool has_el    = false;
            bool aff_style = false;
            subtree_inspect_style_impact(parent, new_c, &has_el, &aff_style);

            if (aff_style && parent_in_tree) {
                webr_status_t sst = webr_style_collect_doc_styles(doc);
                if (sst != WEBR_OK) {
                    (void)lxb_dom_node_destroy_deep(frag_root);
                    return sst;
                }
            }

            webr_node_id_t new_cid = webr_doc_id_for_lxb(doc, new_c);
            doc_record_mutation(doc, WEBR_MUT_CHILD_ADD, parent_id, new_cid, has_el || aff_style);
            doc_notify_observer(doc, WEBR_MUT_CHILD_ADD, parent_id, new_cid, NULL, NULL);
        }

        (void)lxb_dom_node_destroy(frag_root);
    }

    return WEBR_OK;
}

static lxb_status_t dom_serialize_sbuf_cb(const lxb_char_t *data, size_t len, void *ctx) {
    webr_sbuf_t *out = (webr_sbuf_t *)ctx;
    if (len == 0) {
        return LXB_STATUS_OK;
    }
    if (!webr_sbuf_append(out, (const char *)data, len)) {
        return LXB_STATUS_ERROR_MEMORY_ALLOCATION;
    }
    return LXB_STATUS_OK;
}

bool webr_dom_serialize_html(lxb_dom_node_t *node, bool outer, webr_sbuf_t *out) {
    if (!node || !out) {
        return false;
    }
    lxb_status_t st;
    if (outer) {
        st = lxb_html_serialize_tree_cb(node, dom_serialize_sbuf_cb, out);
    } else {
        st = lxb_html_serialize_deep_cb(node, dom_serialize_sbuf_cb, out);
    }
    if (st != LXB_STATUS_OK) {
        return false;
    }
    return webr_sbuf_reserve(out, 0);
}

/* ==========================================================================
 * Helper Getters
 * ========================================================================== */

webr_str_view_t webr_dom_get_input_value(const webr_document_t *doc, const webr_node_slot_t *slot) {
    webr_str_view_t empty_null = { NULL, 0 };
    webr_str_view_t empty_str  = { "", 0 };

    if (!slot || !slot->lxb_node) {
        return empty_null;
    }

    if (slot->flags & WEBR_NF_DIRTY_VALUE) {
        webr_str_view_t sv = {
            slot->dirty_value ? slot->dirty_value : "",
            (size_t)slot->dirty_val_len
        };
        return sv;
    }

    if (slot->lxb_node->type != LXB_DOM_NODE_TYPE_ELEMENT) {
        return empty_str;
    }

    const lxb_dom_element_t *el  = lxb_dom_interface_element(slot->lxb_node);
    lxb_tag_id_t             tag = slot->lxb_node->local_name;

    if (tag == LXB_TAG_TEXTAREA) {
        lxb_dom_node_t *first = slot->lxb_node->first_child;
        if (!first) {
            return empty_str;
        }
        /* Fast zero-copy path for single text node child */
        if (first->type == LXB_DOM_NODE_TYPE_TEXT && first->next == NULL) {
            const lexbor_str_t *s = &lxb_dom_interface_text(first)->char_data.data;
            webr_str_view_t     sv = { s->data ? (const char *)s->data : "", s->length };
            return sv;
        }

        /* Concatenate multiple text children into document arena */
        size_t total = 0;
        for (lxb_dom_node_t *c = first; c != NULL; c = c->next) {
            if (c->type == LXB_DOM_NODE_TYPE_TEXT) {
                total += lxb_dom_interface_text(c)->char_data.data.length;
            }
        }
        if (total == 0) {
            return empty_str;
        }
        if (doc) {
            char *buf = (char *)webr_arena_alloc_aligned(
                &((webr_document_t *)doc)->arena, total + 1u, 1u);
            if (buf) {
                size_t off = 0;
                for (lxb_dom_node_t *c = first; c != NULL; c = c->next) {
                    if (c->type == LXB_DOM_NODE_TYPE_TEXT) {
                        const lexbor_str_t *s = &lxb_dom_interface_text(c)->char_data.data;
                        if (s->length > 0 && s->data) {
                            memcpy(buf + off, s->data, s->length);
                            off += s->length;
                        }
                    }
                }
                buf[off] = '\0';
                webr_str_view_t sv = { buf, off };
                return sv;
            }
        }
        return empty_str;
    }

    webr_str_view_t attr_val = webr_dom_get_attr(el, "value");
    if (!attr_val.ptr) {
        return empty_str;
    }
    return attr_val;
}

bool webr_dom_get_input_checked(const webr_node_slot_t *slot) {
    if (!slot || !slot->lxb_node) {
        return false;
    }
    if (slot->flags & WEBR_NF_DIRTY_CHECKED) {
        return (slot->flags & WEBR_NF_CHECKED) != 0;
    }
    if (slot->lxb_node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        return webr_dom_has_attr(lxb_dom_interface_element(slot->lxb_node), "checked");
    }
    return false;
}

bool webr_dom_get_option_selected(const webr_node_slot_t *slot) {
    if (!slot || !slot->lxb_node) {
        return false;
    }
    if (slot->flags & WEBR_NF_DIRTY_SELECTED) {
        return (slot->flags & WEBR_NF_SELECTED) != 0;
    }
    if (slot->lxb_node->type == LXB_DOM_NODE_TYPE_ELEMENT) {
        return webr_dom_has_attr(lxb_dom_interface_element(slot->lxb_node), "selected");
    }
    return false;
}

webr_str_view_t webr_dom_get_attr(const lxb_dom_element_t *el, const char *name) {
    webr_str_view_t none = { NULL, 0 };
    if (!el || !name) {
        return none;
    }
    size_t          name_len = strlen(name);
    lxb_dom_attr_t *attr     = lxb_dom_element_attr_by_name(
        (lxb_dom_element_t *)el, (const lxb_char_t *)name, name_len);
    if (!attr) {
        return none;
    }
    size_t            val_len = 0;
    const lxb_char_t *val     = lxb_dom_attr_value(attr, &val_len);
    webr_str_view_t   sv      = { val ? (const char *)val : "", val_len };
    return sv;
}

bool webr_dom_has_attr(const lxb_dom_element_t *el, const char *name) {
    if (!el || !name) {
        return false;
    }
    return lxb_dom_element_has_attribute(
        (lxb_dom_element_t *)el, (const lxb_char_t *)name, strlen(name));
}

bool webr_dom_is_disabled(const lxb_dom_element_t *el) {
    if (!el) {
        return false;
    }
    if (webr_dom_has_attr(el, "disabled")) {
        return true;
    }

    /* Check disabled ancestor <fieldset>, excluding descendants of its first <legend> child */
    const lxb_dom_node_t *child_on_path = &el->node;
    const lxb_dom_node_t *anc           = el->node.parent;

    while (anc) {
        if (anc->type == LXB_DOM_NODE_TYPE_ELEMENT && anc->local_name == LXB_TAG_FIELDSET) {
            const lxb_dom_element_t *fs = lxb_dom_interface_element(anc);
            if (webr_dom_has_attr(fs, "disabled")) {
                /* Find first <legend> element child of this <fieldset> */
                const lxb_dom_node_t *first_legend = NULL;
                for (const lxb_dom_node_t *c = anc->first_child; c != NULL; c = c->next) {
                    if (c->type == LXB_DOM_NODE_TYPE_ELEMENT && c->local_name == LXB_TAG_LEGEND) {
                        first_legend = c;
                        break;
                    }
                }
                if (first_legend == NULL || child_on_path != first_legend) {
                    return true;
                }
            }
        }
        child_on_path = anc;
        anc           = anc->parent;
    }

    return false;
}

bool webr_dom_is_inert(const lxb_dom_element_t *el) {
    if (!el) {
        return false;
    }
    const lxb_dom_node_t *cur = &el->node;
    while (cur) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            if (webr_dom_has_attr(lxb_dom_interface_element(cur), "inert")) {
                return true;
            }
        }
        cur = cur->parent;
    }
    return false;
}

/* ==========================================================================
 * Lexbor CSS Selectors Query API (NO lxb_css_stylesheet_parse!)
 * ========================================================================== */

typedef struct qs_single_ctx {
    webr_document_t *doc;
    webr_node_id_t   found_id;
} qs_single_ctx_t;

static lxb_status_t qs_single_cb(lxb_dom_node_t *node,
                                 lxb_css_selector_specificity_t spec, void *ctx) {
    (void)spec;
    qs_single_ctx_t *qctx = (qs_single_ctx_t *)ctx;
    webr_node_id_t   id   = webr_doc_id_for_lxb(qctx->doc, node);
    if (id != WEBR_NODE_ID_NULL) {
        qctx->found_id = id;
        return LXB_STATUS_STOP;
    }
    return LXB_STATUS_OK;
}

typedef struct qs_all_ctx {
    webr_document_t *doc;
    webr_node_id_t  *ids;
    size_t           count;
    size_t           cap;
    size_t           max_results;
    bool             oom;
} qs_all_ctx_t;

static lxb_status_t qs_all_cb(lxb_dom_node_t *node,
                              lxb_css_selector_specificity_t spec, void *ctx) {
    (void)spec;
    qs_all_ctx_t  *qctx = (qs_all_ctx_t *)ctx;
    webr_node_id_t id   = webr_doc_id_for_lxb(qctx->doc, node);
    if (id == WEBR_NODE_ID_NULL) {
        return LXB_STATUS_OK;
    }

    if (qctx->count == qctx->cap) {
        size_t new_cap = (qctx->cap == 0) ? 16u : qctx->cap * 2u;
        if (qctx->max_results > 0 && new_cap > qctx->max_results) {
            new_cap = qctx->max_results;
        }
        webr_node_id_t *next = (webr_node_id_t *)realloc(
            qctx->ids, new_cap * sizeof(webr_node_id_t));
        if (!next) {
            qctx->oom = true;
            return LXB_STATUS_STOP;
        }
        qctx->ids = next;
        qctx->cap = new_cap;
    }

    qctx->ids[qctx->count++] = id;
    if (qctx->max_results > 0 && qctx->count >= qctx->max_results) {
        return LXB_STATUS_STOP;
    }
    return LXB_STATUS_OK;
}

static webr_status_t run_lexbor_selectors(webr_document_t *doc, lxb_dom_node_t *scope,
                                          const char *selector, size_t selector_len,
                                          lxb_selectors_cb_f cb, void *cb_ctx) {
    if (!doc || !doc->lxb_doc || !selector || selector_len == 0) {
        return WEBR_ERR_INVALID_ARG;
    }

    lxb_dom_node_t *root = scope ? scope : lxb_dom_interface_node(doc->lxb_doc);

    lxb_css_memory_t *mem = lxb_css_memory_create();
    if (!mem || lxb_css_memory_init(mem, 64) != LXB_STATUS_OK) {
        if (mem) {
            (void)lxb_css_memory_destroy(mem, true);
        }
        return WEBR_ERR_OOM;
    }

    lxb_css_parser_t *parser = lxb_css_parser_create();
    if (!parser || lxb_css_parser_init(parser, NULL) != LXB_STATUS_OK) {
        if (parser) {
            (void)lxb_css_parser_destroy(parser, true);
        }
        (void)lxb_css_memory_destroy(mem, true);
        return WEBR_ERR_OOM;
    }
    lxb_css_parser_memory_set(parser, mem);

    webr_status_t result = WEBR_OK;

    if (lxb_css_parser_selectors_init(parser) != LXB_STATUS_OK) {
        result = WEBR_ERR_OOM;
        goto cleanup_parser;
    }

    lxb_css_selector_list_t *list = lxb_css_selectors_parse(
        parser, (const lxb_char_t *)selector, selector_len);
    if (!list) {
        result = WEBR_ERR_INVALID_ARG;
        goto cleanup_sel_parser;
    }

    lxb_selectors_t *selectors = lxb_selectors_create();
    if (!selectors || lxb_selectors_init(selectors) != LXB_STATUS_OK) {
        if (selectors) {
            (void)lxb_selectors_destroy(selectors, true);
        }
        result = WEBR_ERR_OOM;
        goto cleanup_sel_parser;
    }

    lxb_selectors_opt_set(selectors, LXB_SELECTORS_OPT_MATCH_FIRST);
    lxb_status_t find_st = lxb_selectors_find(selectors, root, list, cb, cb_ctx);
    if (find_st != LXB_STATUS_OK && find_st != LXB_STATUS_STOP) {
        result = WEBR_ERR_INTERNAL;
    }

    (void)lxb_selectors_destroy(selectors, true);

cleanup_sel_parser:
    lxb_css_parser_selectors_destroy(parser);
cleanup_parser:
    (void)lxb_css_parser_destroy(parser, true);
    (void)lxb_css_memory_destroy(mem, true);
    return result;
}

webr_status_t webr_dom_query_selector(webr_document_t *doc, lxb_dom_node_t *scope,
                                      const char *selector, size_t selector_len,
                                      webr_node_id_t *out_id) {
    if (!out_id) {
        return WEBR_ERR_INVALID_ARG;
    }
    *out_id = WEBR_NODE_ID_NULL;

    qs_single_ctx_t qctx;
    qctx.doc      = doc;
    qctx.found_id = WEBR_NODE_ID_NULL;

    webr_status_t st = run_lexbor_selectors(doc, scope, selector, selector_len,
                                            qs_single_cb, &qctx);
    if (st != WEBR_OK) {
        return st;
    }
    if (qctx.found_id == WEBR_NODE_ID_NULL) {
        return WEBR_ERR_NOT_FOUND;
    }
    *out_id = qctx.found_id;
    return WEBR_OK;
}

webr_status_t webr_dom_query_selector_all(webr_document_t *doc, lxb_dom_node_t *scope,
                                          const char *selector, size_t selector_len,
                                          webr_node_id_t **out_ids, size_t *out_count,
                                          size_t max_results) {
    if (!out_ids || !out_count) {
        return WEBR_ERR_INVALID_ARG;
    }
    *out_ids   = NULL;
    *out_count = 0;

    qs_all_ctx_t qctx;
    memset(&qctx, 0, sizeof(qctx));
    qctx.doc         = doc;
    qctx.max_results = max_results;

    webr_status_t st = run_lexbor_selectors(doc, scope, selector, selector_len,
                                            qs_all_cb, &qctx);
    if (qctx.oom) {
        free(qctx.ids);
        return WEBR_ERR_OOM;
    }
    if (st != WEBR_OK) {
        free(qctx.ids);
        return st;
    }

    *out_ids   = qctx.ids;
    *out_count = qctx.count;
    return WEBR_OK;
}
