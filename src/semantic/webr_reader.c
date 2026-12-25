#include "semantic/webr_reader.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include <yyjson.h>

/* ==========================================================================
 * RFC-0006: Window-Aware Quantized GBDT Reader & Salience Pruner
 * Pure C11, zero external runtime dependencies beyond Lexbor & yyjson,
 * zero float/double arithmetic.
 * ========================================================================== */

#define WEBR_READER_MAX_BLOCKS     8192u
#define WEBR_READER_MAX_BLOCK_TEXT 16384u
#define WEBR_READER_MAX_AUTHORS    8u
#define WEBR_READER_MAX_JSONLD     (256u * 1024u)
#define WEBR_READER_MAX_DEPTH      96u

/* WEBR_NOINLINE is provided by base/webr_base.h */

/* --------------------------------------------------------------------------
 * 1. Embedded Calibrated Default Quantized GBDT Forest (~1.5 KB .rodata)
 *    15 depth-3 trees across all 24 EN+CJK window-aware features.
 *    base_score = -200, threshold = 0 (keep if logit > 0).
 * -------------------------------------------------------------------------- */

#define GBDT_SPLIT(f, thr, l, r) { (uint8_t)(f), 0u, (int16_t)(thr), (uint16_t)(l), (uint16_t)(r) }
#define GBDT_LEAF(v)             { 0u, WEBR_GBDT_NODE_LEAF, (int16_t)(v), 0u, 0u }

static const webr_gbdt_node_t k_default_nodes[] = {
    /* Tree 0 (13): text_chars x link_density x is_code_or_quote */
    GBDT_SPLIT(WEBR_FEAT_TEXT_CHARS, 35, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_IS_CODE_OR_QUOTE, 0, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_LINK_DENSITY, 450, 5, 6),
    GBDT_SPLIT(WEBR_FEAT_LINK_DENSITY, 400, 7, 8),
    GBDT_LEAF(180),
    GBDT_SPLIT(WEBR_FEAT_TEXT_CHARS, 95, 9, 10),
    GBDT_SPLIT(WEBR_FEAT_LINK_DENSITY, 700, 11, 12),
    GBDT_LEAF(-450),
    GBDT_LEAF(-850),
    GBDT_LEAF(220),
    GBDT_LEAF(520),
    GBDT_LEAF(-340),
    GBDT_LEAF(-780),

    /* Tree 1 (11): long prose x punct_density x word_count */
    GBDT_SPLIT(WEBR_FEAT_TEXT_CHARS, 75, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_WORD_COUNT, 10, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_PUNCT_DENSITY, 6, 5, 6),
    GBDT_LEAF(-180),
    GBDT_LEAF(40),
    GBDT_SPLIT(WEBR_FEAT_IS_CODE_OR_QUOTE, 0, 7, 8),
    GBDT_SPLIT(WEBR_FEAT_TEXT_CHARS, 160, 9, 10),
    GBDT_LEAF(-140),
    GBDT_LEAF(280),
    GBDT_LEAF(260),
    GBDT_LEAF(420),

    /* Tree 2 (15): neg_class_score x in_chrome x pos_class_score x interactive */
    GBDT_SPLIT(WEBR_FEAT_NEG_CLASS_SCORE, 0, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_IN_CHROME, 0, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_NEG_CLASS_SCORE, 7, 5, 6),
    GBDT_SPLIT(WEBR_FEAT_POS_CLASS_SCORE, 0, 7, 8),
    GBDT_SPLIT(WEBR_FEAT_TEXT_CHARS, 180, 9, 10),
    GBDT_SPLIT(WEBR_FEAT_NEG_CLASS_SCORE, 3, 11, 12),
    GBDT_SPLIT(WEBR_FEAT_INTERACTIVE_CNT, 0, 13, 14),
    GBDT_LEAF(40),
    GBDT_LEAF(180),
    GBDT_LEAF(-680),
    GBDT_LEAF(-460),
    GBDT_LEAF(-220),
    GBDT_LEAF(-680),
    GBDT_LEAF(-950),
    GBDT_LEAF(-1200),

    /* Tree 3 (11): in_chrome x in_article x in_main x link_density */
    GBDT_SPLIT(WEBR_FEAT_IN_CHROME, 0, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_IN_ARTICLE, 0, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_IN_ARTICLE, 0, 5, 6),
    GBDT_SPLIT(WEBR_FEAT_IN_MAIN, 0, 7, 8),
    GBDT_SPLIT(WEBR_FEAT_LINK_DENSITY, 450, 9, 10),
    GBDT_LEAF(-460),
    GBDT_LEAF(-180),
    GBDT_LEAF(0),
    GBDT_LEAF(180),
    GBDT_LEAF(240),
    GBDT_LEAF(-200),

    /* Tree 4 (11): interactive_cnt x tag_kind x text_chars */
    GBDT_SPLIT(WEBR_FEAT_INTERACTIVE_CNT, 0, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_TAG_KIND, 5, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_INTERACTIVE_CNT, 1, 5, 6),
    GBDT_LEAF(60),
    GBDT_LEAF(-140),
    GBDT_SPLIT(WEBR_FEAT_TEXT_CHARS, 180, 7, 8),
    GBDT_SPLIT(WEBR_FEAT_TEXT_CHARS, 260, 9, 10),
    GBDT_LEAF(-520),
    GBDT_LEAF(-240),
    GBDT_LEAF(-860),
    GBDT_LEAF(-520),

    /* Tree 5 (15): tag_kind x link_density x is_code_or_quote */
    GBDT_SPLIT(WEBR_FEAT_TAG_KIND, 3, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_TAG_KIND, 1, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_TAG_KIND, 5, 5, 6),
    GBDT_SPLIT(WEBR_FEAT_LINK_DENSITY, 400, 7, 8),
    GBDT_SPLIT(WEBR_FEAT_IS_CODE_OR_QUOTE, 0, 9, 10),
    GBDT_SPLIT(WEBR_FEAT_LINK_DENSITY, 350, 11, 12),
    GBDT_SPLIT(WEBR_FEAT_TAG_KIND, 6, 13, 14),
    GBDT_LEAF(160),
    GBDT_LEAF(-280),
    GBDT_LEAF(-140),
    GBDT_LEAF(340),
    GBDT_LEAF(30),
    GBDT_LEAF(-380),
    GBDT_LEAF(-260),
    GBDT_LEAF(-640),

    /* Tree 6 (11): fine link_density */
    GBDT_SPLIT(WEBR_FEAT_LINK_DENSITY, 250, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_LINK_DENSITY, 50, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_LINK_DENSITY, 600, 5, 6),
    GBDT_LEAF(130),
    GBDT_LEAF(50),
    GBDT_SPLIT(WEBR_FEAT_TEXT_CHARS, 140, 7, 8),
    GBDT_SPLIT(WEBR_FEAT_WORD_COUNT, 25, 9, 10),
    GBDT_LEAF(-300),
    GBDT_LEAF(-80),
    GBDT_LEAF(-720),
    GBDT_LEAF(-480),

    /* Tree 7 (11): previous neighbor window */
    GBDT_SPLIT(WEBR_FEAT_PREV_SAME_PARENT, 0, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_PREV_LINK_DENS, 600, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_PREV_TEXT_CHARS, 70, 5, 6),
    GBDT_LEAF(0),
    GBDT_LEAF(-90),
    GBDT_SPLIT(WEBR_FEAT_PREV_LINK_DENS, 500, 7, 8),
    GBDT_SPLIT(WEBR_FEAT_PREV_LINK_DENS, 350, 9, 10),
    GBDT_LEAF(-40),
    GBDT_LEAF(-220),
    GBDT_LEAF(210),
    GBDT_LEAF(-160),

    /* Tree 8 (11): next neighbor window */
    GBDT_SPLIT(WEBR_FEAT_NEXT_SAME_PARENT, 0, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_NEXT_LINK_DENS, 600, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_NEXT_TEXT_CHARS, 70, 5, 6),
    GBDT_LEAF(0),
    GBDT_LEAF(-90),
    GBDT_SPLIT(WEBR_FEAT_NEXT_LINK_DENS, 500, 7, 8),
    GBDT_SPLIT(WEBR_FEAT_NEXT_LINK_DENS, 350, 9, 10),
    GBDT_LEAF(-40),
    GBDT_LEAF(-220),
    GBDT_LEAF(210),
    GBDT_LEAF(-160),

    /* Tree 9 (9): neighbor negative class contamination */
    GBDT_SPLIT(WEBR_FEAT_PREV_NEG_SCORE, 5, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_NEXT_NEG_SCORE, 5, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_PREV_SAME_PARENT, 0, 5, 6),
    GBDT_LEAF(50),
    GBDT_SPLIT(WEBR_FEAT_NEXT_SAME_PARENT, 0, 7, 8),
    GBDT_LEAF(-40),
    GBDT_LEAF(-260),
    GBDT_LEAF(-40),
    GBDT_LEAF(-260),

    /* Tree 10 (13): relative document position x edge chrome */
    GBDT_SPLIT(WEBR_FEAT_REL_DOC_POS, 120, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_TEXT_CHARS, 85, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_REL_DOC_POS, 880, 5, 6),
    GBDT_SPLIT(WEBR_FEAT_IS_HEADING, 0, 7, 8),
    GBDT_LEAF(60),
    GBDT_SPLIT(WEBR_FEAT_TEXT_CHARS, 50, 9, 10),
    GBDT_SPLIT(WEBR_FEAT_TEXT_CHARS, 110, 11, 12),
    GBDT_LEAF(-220),
    GBDT_LEAF(-40),
    GBDT_LEAF(-40),
    GBDT_LEAF(110),
    GBDT_LEAF(-280),
    GBDT_LEAF(40),

    /* Tree 11 (11): digit_ratio x word_count x is_code_or_quote */
    GBDT_SPLIT(WEBR_FEAT_DIGIT_RATIO, 120, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_WORD_COUNT, 6, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_TEXT_CHARS, 120, 5, 6),
    GBDT_LEAF(-160),
    GBDT_LEAF(90),
    GBDT_SPLIT(WEBR_FEAT_IS_CODE_OR_QUOTE, 0, 7, 8),
    GBDT_SPLIT(WEBR_FEAT_DIGIT_RATIO, 300, 9, 10),
    GBDT_LEAF(-320),
    GBDT_LEAF(100),
    GBDT_LEAF(20),
    GBDT_LEAF(-180),

    /* Tree 12 (15): word_count x punct_density x link_density */
    GBDT_SPLIT(WEBR_FEAT_WORD_COUNT, 14, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_WORD_COUNT, 6, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_PUNCT_DENSITY, 10, 5, 6),
    GBDT_SPLIT(WEBR_FEAT_IS_CODE_OR_QUOTE, 0, 7, 8),
    GBDT_SPLIT(WEBR_FEAT_PUNCT_DENSITY, 10, 9, 10),
    GBDT_SPLIT(WEBR_FEAT_LINK_DENSITY, 300, 11, 12),
    GBDT_SPLIT(WEBR_FEAT_LINK_DENSITY, 350, 13, 14),
    GBDT_LEAF(-220),
    GBDT_LEAF(120),
    GBDT_LEAF(-120),
    GBDT_LEAF(80),
    GBDT_LEAF(60),
    GBDT_LEAF(-200),
    GBDT_LEAF(240),
    GBDT_LEAF(-160),

    /* Tree 13 (11): dom_depth x pos_class_score x neg_class_score */
    GBDT_SPLIT(WEBR_FEAT_DOM_DEPTH, 2, 1, 2),
    GBDT_SPLIT(WEBR_FEAT_TEXT_CHARS, 100, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_POS_CLASS_SCORE, 5, 5, 6),
    GBDT_LEAF(-100),
    GBDT_LEAF(60),
    GBDT_SPLIT(WEBR_FEAT_NEG_CLASS_SCORE, 3, 7, 8),
    GBDT_SPLIT(WEBR_FEAT_NEG_CLASS_SCORE, 3, 9, 10),
    GBDT_LEAF(40),
    GBDT_LEAF(-520),
    GBDT_LEAF(200),
    GBDT_LEAF(-320),

    /* Tree 14 (9): strong negative-class reinforcer */
    GBDT_SPLIT(WEBR_FEAT_NEG_CLASS_SCORE, 3, 1, 2),
    GBDT_LEAF(0),
    GBDT_SPLIT(WEBR_FEAT_NEG_CLASS_SCORE, 7, 3, 4),
    GBDT_SPLIT(WEBR_FEAT_IN_ARTICLE, 0, 5, 6),
    GBDT_SPLIT(WEBR_FEAT_LINK_DENSITY, 100, 7, 8),
    GBDT_LEAF(-520),
    GBDT_LEAF(-220),
    GBDT_LEAF(-680),
    GBDT_LEAF(-920)
};

_Static_assert(sizeof(k_default_nodes) / sizeof(k_default_nodes[0]) == 177u,
               "k_default_nodes count mismatch");

static const uint16_t k_default_sizes[15] = {
    13u, 11u, 15u, 11u, 11u, 15u, 11u, 11u, 11u, 9u, 13u, 11u, 15u, 11u, 9u
};

static const uint32_t k_default_offsets[15] = {
    0u, 13u, 24u, 39u, 50u, 61u, 76u, 87u, 98u, 109u, 118u, 131u, 142u, 157u, 168u
};

static const webr_gbdt_forest_t k_default_forest = {
    WEBR_READER_FEAT_COUNT,
    15u,
    (int16_t)-200,
    (int16_t)0,
    177u,
    k_default_offsets,
    k_default_sizes,
    k_default_nodes,
    NULL
};

const webr_gbdt_forest_t *webr_reader_default_forest(void) {
    return &k_default_forest;
}

int32_t webr_reader_score_block(const webr_gbdt_forest_t *forest_or_null,
                                const int16_t feats[WEBR_READER_FEAT_COUNT]) {
    return webr_gbdt_predict(forest_or_null ? forest_or_null : &k_default_forest,
                             feats, WEBR_READER_FEAT_COUNT);
}

/* --------------------------------------------------------------------------
 * 2. Compact String, UTF-8 & CJK Helpers (pure integer)
 * -------------------------------------------------------------------------- */

static bool is_ws_byte(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static unsigned char lc_byte(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

static int16_t clamp_i16(int32_t v) {
    return (v > 32767) ? 32767 : ((v < -32768) ? -32768 : (int16_t)v);
}

static bool ascii_ieq_n(const char *a, size_t alen, const char *b, size_t blen) {
    if (alen != blen) {
        return false;
    }
    for (size_t i = 0; i < alen; i++) {
        if (lc_byte((unsigned char)a[i]) != lc_byte((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static bool ascii_ieq(const char *a, size_t alen, const char *b) {
    return a != NULL && ascii_ieq_n(a, alen, b, strlen(b));
}

static bool ascii_istarts_with(const char *s, size_t slen, const char *pfx) {
    size_t plen = strlen(pfx);
    return s != NULL && slen >= plen && ascii_ieq_n(s, plen, pfx, plen);
}

static bool ascii_icontains(const char *hay, size_t hlen, const char *needle, size_t nlen) {
    if (!hay || nlen == 0u || hlen < nlen) {
        return false;
    }
    unsigned char first = lc_byte((unsigned char)needle[0]);
    for (size_t i = 0; i + nlen <= hlen; i++) {
        if (lc_byte((unsigned char)hay[i]) == first &&
            ascii_ieq_n(hay + i, nlen, needle, nlen)) {
            return true;
        }
    }
    return false;
}

/* Match token against NUL-delimited packed list (zero pointer relocations) */
static bool match_packed_list(const char *tok, size_t len, const char *list, bool substr) {
    if (!tok || len == 0u) {
        return false;
    }
    for (const char *p = list; *p != '\0'; ) {
        size_t plen = strlen(p);
        if (substr ? ascii_icontains(tok, len, p, plen) : ascii_ieq_n(tok, len, p, plen)) {
            return true;
        }
        p += plen + 1u;
    }
    return false;
}

static bool token_list_contains(webr_str_view_t sv, const char *tok) {
    if (!sv.ptr || sv.len == 0u) {
        return false;
    }
    size_t pos = 0;
    while (pos < sv.len) {
        while (pos < sv.len && is_ws_byte((unsigned char)sv.ptr[pos])) {
            pos++;
        }
        size_t start = pos;
        while (pos < sv.len && !is_ws_byte((unsigned char)sv.ptr[pos])) {
            pos++;
        }
        if (pos > start && ascii_ieq(sv.ptr + start, pos - start, tok)) {
            return true;
        }
    }
    return false;
}

static uint32_t utf8_next_cp(const char *s, size_t len, size_t *pos) {
    size_t        i = *pos;
    unsigned char c = (unsigned char)s[i];
    if (c < 0x80u) {
        *pos = i + 1u;
        return (uint32_t)c;
    }
    size_t extra = 0;
    uint32_t cp  = c;
    if ((c & 0xE0u) == 0xC0u) {
        extra = 1u;
        cp    = c & 0x1Fu;
    } else if ((c & 0xF0u) == 0xE0u) {
        extra = 2u;
        cp    = c & 0x0Fu;
    } else if ((c & 0xF8u) == 0xF0u) {
        extra = 3u;
        cp    = c & 0x07u;
    }
    if (extra > 0u && i + extra < len) {
        bool valid = true;
        for (size_t k = 1u; k <= extra; k++) {
            unsigned char b = (unsigned char)s[i + k];
            if ((b & 0xC0u) != 0x80u) {
                valid = false;
                break;
            }
            cp = (cp << 6) | (uint32_t)(b & 0x3Fu);
        }
        if (valid) {
            *pos = i + 1u + extra;
            return cp;
        }
    }
    *pos = i + 1u;
    return (uint32_t)c;
}

static bool is_cjk_cp(uint32_t cp) {
    return (cp >= 0x4E00u && cp <= 0x9FFFu) ||
           (cp >= 0x3400u && cp <= 0x4DBFu) ||
           (cp >= 0x3040u && cp <= 0x30FFu) ||
           (cp >= 0xAC00u && cp <= 0xD7AFu) ||
           (cp >= 0xF900u && cp <= 0xFAFFu) ||
           (cp >= 0x20000u && cp <= 0x2FA1Fu);
}

static bool is_sentence_punct_cp(uint32_t cp) {
    if (cp < 0x80u) {
        return cp == '.' || cp == '!' || cp == '?' ||
               cp == ',' || cp == ';' || cp == ':';
    }
    return cp == 0x3002u || cp == 0xFF01u || cp == 0xFF1Fu ||
           cp == 0xFF0Cu || cp == 0x3001u || cp == 0xFF1Bu || cp == 0xFF1Au;
}

typedef struct text_metrics {
    uint32_t info_chars;  /* CJK = 2, other = 1 */
    uint32_t word_count;  /* ASCII words + CJK codepoints */
    uint32_t punct_count;
    uint32_t digit_count;
} text_metrics_t;

static void measure_utf8_text(const char *s, size_t len, text_metrics_t *m) {
    memset(m, 0, sizeof(*m));
    bool   in_word = false;
    size_t pos     = 0;

    while (pos < len) {
        uint32_t cp = utf8_next_cp(s, len, &pos);
        if (is_cjk_cp(cp)) {
            m->info_chars += 2u;
            m->word_count += 1u;
            in_word        = false;
        } else {
            m->info_chars += 1u;
            if (is_sentence_punct_cp(cp)) {
                m->punct_count += 1u;
                in_word         = false;
            } else if (cp >= '0' && cp <= '9') {
                m->digit_count += 1u;
                if (!in_word) {
                    m->word_count += 1u;
                    in_word        = true;
                }
            } else if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') ||
                       (cp >= 0xC0u && cp <= 0x024Fu)) {
                if (!in_word) {
                    m->word_count += 1u;
                    in_word        = true;
                }
            } else if (cp != '\'' && cp != '-') {
                in_word = false;
            }
        }
    }
}

/* --------------------------------------------------------------------------
 * 3. Incremental Class/ID Scoring & Ancestor Context (O(1) per block!)
 * -------------------------------------------------------------------------- */

static const char k_neg_exact[] =
    "ad\0ads\0cta\0rail\0aside\0hot\0meta\0foot\0side\0tag\0tags\0";

static const char k_neg_sub[] =
    "nav\0menu\0sidebar\0footer\0promo\0sponsor\0related\0recommend\0"
    "trending\0popular\0comment\0disqus\0share\0social\0cookie\0consent\0"
    "gdpr\0subscribe\0newsletter\0signup\0login\0popup\0modal\0overlay\0"
    "widget\0toolbar\0breadcrumb\0advert\0banner\0copyright\0byline\0"
    "author\0writer\0zuozhe\0paywall\0pagination\0pager\0topbar\0subnav\0"
    "adbox\0adslot\0adunit\0tuijian\0guanggao\0pinglun\0ranking\0";

static const char k_pos_exact[] =
    "body\0text\0detail\0news\0blog\0main\0para\0";

static const char k_pos_sub[] =
    "article\0content\0post\0story\0prose\0markdown\0entry\0"
    "editorial\0essay\0chapter\0richtext\0paragraph\0zhengwen\0wenzhang\0";

/* Returns bitmask: bit0 = pos (suppressed if neg), bit1 = neg, bit2 = byline hint */
static uint8_t score_el_class_id(const lxb_dom_element_t *el) {
    static const char k_byline_deny[] = "comment\0bio\0desc\0avatar\0footer\0";
    static const char k_byline_ok[]   = "byline\0author\0writer\0zuozhe\0";

    webr_str_view_t attrs[2];
    attrs[0] = webr_dom_get_attr(el, "class");
    attrs[1] = webr_dom_get_attr(el, "id");
    if ((!attrs[0].ptr || attrs[0].len == 0u) && (!attrs[1].ptr || attrs[1].len == 0u)) {
        return 0u;
    }

    bool hit_pos    = false;
    bool hit_neg    = false;
    bool hit_byline = false;
    bool deny_by    = false;
    for (size_t a = 0; a < 2u; a++) {
        webr_str_view_t sv = attrs[a];
        if (!sv.ptr || sv.len == 0u) {
            continue;
        }
        if (match_packed_list(sv.ptr, sv.len, k_byline_deny, true)) {
            deny_by = true;
        }
        size_t pos = 0;
        while (pos < sv.len) {
            while (pos < sv.len && !isalnum((unsigned char)sv.ptr[pos])) {
                pos++;
            }
            size_t start = pos;
            while (pos < sv.len && isalnum((unsigned char)sv.ptr[pos])) {
                pos++;
            }
            if (pos > start) {
                const char *tok = sv.ptr + start;
                size_t      len = pos - start;
                if (!hit_neg &&
                    (match_packed_list(tok, len, k_neg_exact, false) ||
                     match_packed_list(tok, len, k_neg_sub, true))) {
                    hit_neg = true;
                }
                if (!hit_pos &&
                    (match_packed_list(tok, len, k_pos_exact, false) ||
                     match_packed_list(tok, len, k_pos_sub, true))) {
                    hit_pos = true;
                }
                if (!deny_by && !hit_byline &&
                    match_packed_list(tok, len, k_byline_ok, false)) {
                    hit_byline = true;
                }
            }
        }
    }
    uint8_t res = hit_neg ? 2u : (hit_pos ? 1u : 0u);
    if (hit_byline && !deny_by) {
        res |= 4u;
    }
    return res;
}

typedef struct walk_ctx {
    uint8_t depth;
    uint8_t in_main;
    uint8_t in_article;
    uint8_t in_chrome;
    uint8_t saw_header;
    uint8_t hit_stack[WEBR_READER_MAX_DEPTH + 2u]; /* 1=pos, 2=neg per depth */
} walk_ctx_t;

static void walk_ctx_scores(const walk_ctx_t *ctx, uint8_t *out_pos, uint8_t *out_neg) {
    static const uint8_t k_w[7] = { 10u, 6u, 4u, 2u, 2u, 2u, 2u };
    uint32_t pos = 0;
    uint32_t neg = 0;
    uint8_t  d   = ctx->depth;
    for (uint8_t dist = 0; dist < 7u && d > 0u; dist++, d--) {
        uint8_t h = ctx->hit_stack[d - 1u] & 3u;
        if (h == 1u) {
            pos += k_w[dist];
        } else if (h == 2u) {
            neg += k_w[dist];
        }
    }
    *out_pos = (pos > 100u) ? 100u : (uint8_t)pos;
    *out_neg = (neg > 100u) ? 100u : (uint8_t)neg;
}

/* --------------------------------------------------------------------------
 * 4. Visible Block Collector & Text/Link/Control Accumulator
 * -------------------------------------------------------------------------- */

static bool is_skipped_tag(lxb_tag_id_t tag) {
    return tag == LXB_TAG_HEAD || tag == LXB_TAG_SCRIPT || tag == LXB_TAG_STYLE ||
           tag == LXB_TAG_NOSCRIPT || tag == LXB_TAG_TEMPLATE || tag == LXB_TAG_SVG ||
           tag == LXB_TAG_CANVAS || tag == LXB_TAG_IFRAME || tag == LXB_TAG_OBJECT ||
           tag == LXB_TAG_EMBED || tag == LXB_TAG_AUDIO || tag == LXB_TAG_VIDEO ||
           tag == LXB_TAG_MAP;
}

static bool is_block_boundary_tag(lxb_tag_id_t tag) {
    return tag == LXB_TAG_P || (tag >= LXB_TAG_H1 && tag <= LXB_TAG_H6) ||
           tag == LXB_TAG_DIV || tag == LXB_TAG_SECTION || tag == LXB_TAG_ARTICLE ||
           tag == LXB_TAG_MAIN || tag == LXB_TAG_NAV || tag == LXB_TAG_FOOTER ||
           tag == LXB_TAG_ASIDE || tag == LXB_TAG_HEADER || tag == LXB_TAG_UL ||
           tag == LXB_TAG_OL || tag == LXB_TAG_LI || tag == LXB_TAG_BLOCKQUOTE ||
           tag == LXB_TAG_PRE || tag == LXB_TAG_TABLE || tag == LXB_TAG_TR ||
           tag == LXB_TAG_TD || tag == LXB_TAG_TH || tag == LXB_TAG_FIGURE ||
           tag == LXB_TAG_FIGCAPTION || tag == LXB_TAG_FORM || tag == LXB_TAG_DL ||
           tag == LXB_TAG_DT || tag == LXB_TAG_DD || tag == LXB_TAG_HR;
}

static bool is_interactive_control_el(lxb_dom_element_t *el, lxb_tag_id_t tag) {
    if (tag == LXB_TAG_BUTTON || tag == LXB_TAG_INPUT ||
        tag == LXB_TAG_SELECT || tag == LXB_TAG_TEXTAREA) {
        return true;
    }
    webr_str_view_t role = webr_dom_get_attr(el, "role");
    return match_packed_list(role.ptr, role.len,
                             "button\0textbox\0searchbox\0checkbox\0combobox\0", false);
}

static bool is_link_el(lxb_dom_element_t *el, lxb_tag_id_t tag) {
    if (tag == LXB_TAG_A && webr_dom_has_attr(el, "href")) {
        return true;
    }
    webr_str_view_t role = webr_dom_get_attr(el, "role");
    return ascii_ieq(role.ptr, role.len, "link");
}

static uint8_t classify_tag_kind(lxb_tag_id_t tag) {
    switch (tag) {
    case LXB_TAG_P:
        return WEBR_RTAG_P;
    case LXB_TAG_H1: case LXB_TAG_H2: case LXB_TAG_H3:
    case LXB_TAG_H4: case LXB_TAG_H5: case LXB_TAG_H6:
        return WEBR_RTAG_HEADING;
    case LXB_TAG_BLOCKQUOTE: case LXB_TAG_PRE:
        return WEBR_RTAG_QUOTE;
    case LXB_TAG_LI:
        return WEBR_RTAG_LI;
    case LXB_TAG_DIV: case LXB_TAG_SECTION: case LXB_TAG_ARTICLE: case LXB_TAG_MAIN:
        return WEBR_RTAG_DIV;
    case LXB_TAG_TD: case LXB_TAG_TH: case LXB_TAG_FIGCAPTION:
    case LXB_TAG_DT: case LXB_TAG_DD:
        return WEBR_RTAG_CELL;
    case LXB_TAG_NAV: case LXB_TAG_FOOTER: case LXB_TAG_ASIDE: case LXB_TAG_HEADER:
        return WEBR_RTAG_CHROME;
    default:
        return WEBR_RTAG_OTHER;
    }
}

typedef struct block_text_acc {
    webr_sbuf_t *sb;
    uint32_t     link_info_chars;
    uint32_t     interactive_cnt;
    bool         preserve_nl;
    bool         in_ws;
    bool         direct_inline_only;
    bool         skip_time_el;
} block_text_acc_t;

static void append_text_chunk(block_text_acc_t *acc, const char *data, size_t len, bool in_link) {
    size_t pos = 0;
    while (pos < len && acc->sb->len < WEBR_READER_MAX_BLOCK_TEXT) {
        unsigned char c = (unsigned char)data[pos];
        if (acc->preserve_nl) {
            if (c == '\r') {
                pos++;
                if (pos < len && data[pos] == '\n') {
                    continue;
                }
                c = '\n';
            }
            if (c < 0x80u) {
                (void)webr_sbuf_append_char(acc->sb, (char)c);
                if (in_link) {
                    acc->link_info_chars += 1u;
                }
                pos++;
                continue;
            }
        } else if (is_ws_byte(c)) {
            if (!acc->in_ws && acc->sb->len > 0u) {
                (void)webr_sbuf_append_char(acc->sb, ' ');
                acc->in_ws = true;
                if (in_link) {
                    acc->link_info_chars += 1u;
                }
            }
            pos++;
            continue;
        }
        size_t   start = pos;
        uint32_t cp    = utf8_next_cp(data, len, &pos);
        size_t   clen  = pos - start;
        if (acc->sb->len + clen > WEBR_READER_MAX_BLOCK_TEXT) {
            break;
        }
        (void)webr_sbuf_append(acc->sb, data + start, clen);
        acc->in_ws = false;
        if (in_link) {
            acc->link_info_chars += is_cjk_cp(cp) ? 2u : 1u;
        }
    }
}

static void collect_block_text_rec(webr_document_t *doc, lxb_dom_node_t *root,
                                   bool in_link, bool parent_visible,
                                   block_text_acc_t *acc, uint32_t depth) {
    if (!root || depth > 48u) {
        return;
    }
    for (lxb_dom_node_t *ch = root->first_child; ch != NULL; ch = ch->next) {
        if (ch->type == LXB_DOM_NODE_TYPE_TEXT) {
            if (parent_visible) {
                lxb_dom_character_data_t *cd = lxb_dom_interface_character_data(ch);
                if (cd->data.data && cd->data.length > 0u) {
                    append_text_chunk(acc, (const char *)cd->data.data, cd->data.length, in_link);
                }
            }
        } else if (ch->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_tag_id_t tag = lxb_dom_node_tag_id(ch);
            if (is_skipped_tag(tag) || (acc->skip_time_el && tag == LXB_TAG_TIME) ||
                (acc->direct_inline_only && is_block_boundary_tag(tag))) {
                continue;
            }
            webr_node_slot_t *cslot = webr_doc_slot_for_lxb(doc, ch);
            if (cslot && webr_style_is_subtree_pruned(doc, cslot)) {
                continue;
            }
            bool vis = cslot ? webr_style_is_visible(doc, cslot) : parent_visible;
            lxb_dom_element_t *cel = lxb_dom_interface_element(ch);

            if (vis && is_interactive_control_el(cel, tag)) {
                acc->interactive_cnt++;
                if (tag == LXB_TAG_SELECT || tag == LXB_TAG_INPUT || tag == LXB_TAG_TEXTAREA) {
                    continue;
                }
            }
            if (tag == LXB_TAG_BR && vis) {
                if (acc->preserve_nl) {
                    (void)webr_sbuf_append_char(acc->sb, '\n');
                } else if (!acc->in_ws && acc->sb->len > 0u) {
                    (void)webr_sbuf_append_char(acc->sb, ' ');
                    acc->in_ws = true;
                }
                continue;
            }
            collect_block_text_rec(doc, ch, in_link || (vis && is_link_el(cel, tag)),
                                   vis, acc, depth + 1u);
        }
    }
}

static void collect_el_text(webr_document_t *doc, lxb_dom_node_t *node,
                            bool preserve_nl, bool direct_only, bool skip_time,
                            webr_sbuf_t *sb, block_text_acc_t *out_acc) {
    webr_sbuf_clear(sb);
    memset(out_acc, 0, sizeof(*out_acc));
    out_acc->sb                 = sb;
    out_acc->preserve_nl        = preserve_nl;
    out_acc->in_ws              = true;
    out_acc->direct_inline_only = direct_only;
    out_acc->skip_time_el       = skip_time;

    lxb_dom_element_t *el      = lxb_dom_interface_element(node);
    bool               in_link = is_link_el(el, lxb_dom_node_tag_id(node));
    collect_block_text_rec(doc, node, in_link, true, out_acc, 0u);

    if (sb->len == 0u) {
        return;
    }
    if (preserve_nl) {
        size_t start = 0;
        while (start < sb->len && sb->data[start] == '\n') {
            start++;
        }
        size_t end = sb->len;
        while (end > start && (sb->data[end - 1u] == '\n' || sb->data[end - 1u] == ' ' ||
                               sb->data[end - 1u] == '\t')) {
            end--;
        }
        if (start > 0u && end > start) {
            memmove(sb->data, sb->data + start, end - start);
        }
        sb->len = end - start;
    } else {
        while (sb->len > 0u && is_ws_byte((unsigned char)sb->data[sb->len - 1u])) {
            sb->len--;
        }
    }
    sb->data[sb->len] = '\0';
}

static bool has_block_child_el(webr_document_t *doc, lxb_dom_node_t *node) {
    for (lxb_dom_node_t *ch = node->first_child; ch != NULL; ch = ch->next) {
        if (ch->type != LXB_DOM_NODE_TYPE_ELEMENT) {
            continue;
        }
        lxb_tag_id_t tag = lxb_dom_node_tag_id(ch);
        if (is_skipped_tag(tag) || !is_block_boundary_tag(tag)) {
            continue;
        }
        webr_node_slot_t *cslot = webr_doc_slot_for_lxb(doc, ch);
        if (!cslot || !webr_style_is_subtree_pruned(doc, cslot)) {
            return true;
        }
    }
    return false;
}

typedef struct block_vec {
    webr_reader_block_t *items;
    size_t               count;
    size_t               cap;
    bool                 oom;
} block_vec_t;

static void emit_block(webr_document_t *doc, lxb_dom_node_t *node, lxb_tag_id_t tag,
                       bool direct_inline_only, const walk_ctx_t *ctx,
                       webr_sbuf_t *scratch, webr_arena_t *arena, block_vec_t *vec) {
    if (vec->oom || vec->count >= WEBR_READER_MAX_BLOCKS) {
        return;
    }

    block_text_acc_t acc;
    collect_el_text(doc, node, (tag == LXB_TAG_PRE), direct_inline_only, false, scratch, &acc);
    if (scratch->len == 0u) {
        return;
    }

    if (vec->count == vec->cap) {
        size_t next_cap = (vec->cap == 0u) ? 64u : (vec->cap * 2u);
        webr_reader_block_t *next = (webr_reader_block_t *)realloc(
            vec->items, next_cap * sizeof(webr_reader_block_t));
        if (!next) {
            vec->oom = true;
            return;
        }
        vec->items = next;
        vec->cap   = next_cap;
    }

    char *text_copy = webr_arena_strndup(arena, scratch->data, scratch->len);
    if (!text_copy) {
        vec->oom = true;
        return;
    }

    text_metrics_t tm;
    measure_utf8_text(text_copy, scratch->len, &tm);
    if (tm.info_chars == 0u) {
        return;
    }

    uint8_t pos_score = 0;
    uint8_t neg_score = 0;
    walk_ctx_scores(ctx, &pos_score, &neg_score);
    uint8_t in_chrome = (ctx->in_chrome || (ctx->saw_header && !ctx->in_article)) ? 1u : 0u;

    uint32_t link_chars = (acc.link_info_chars > tm.info_chars) ? tm.info_chars : acc.link_info_chars;
    uint32_t link_dens  = (link_chars * 1000u) / tm.info_chars;
    uint32_t punct_dens = (tm.punct_count * 1000u) / tm.info_chars;
    uint32_t digit_rat  = (tm.digit_count * 1000u) / tm.info_chars;
    if (punct_dens > 1000u) {
        punct_dens = 1000u;
    }

    uint8_t tkind  = classify_tag_kind(tag);
    uint8_t hlevel = (tag >= LXB_TAG_H1 && tag <= LXB_TAG_H6)
                         ? (uint8_t)(tag - LXB_TAG_H1 + 1u)
                         : 0u;

    webr_reader_block_t *blk = &vec->items[vec->count++];
    memset(blk, 0, sizeof(*blk));
    blk->node_id       = webr_doc_id_for_lxb(doc, node);
    blk->lxb_node      = node;
    blk->tag_kind      = tkind;
    blk->heading_level = hlevel;
    blk->text.ptr      = text_copy;
    blk->text.len      = scratch->len;

    blk->features[WEBR_FEAT_TEXT_CHARS]       = clamp_i16((int32_t)tm.info_chars);
    blk->features[WEBR_FEAT_WORD_COUNT]       = clamp_i16((int32_t)tm.word_count);
    blk->features[WEBR_FEAT_LINK_DENSITY]     = (int16_t)link_dens;
    blk->features[WEBR_FEAT_PUNCT_DENSITY]    = (int16_t)punct_dens;
    blk->features[WEBR_FEAT_DOM_DEPTH]        = (int16_t)ctx->depth;
    blk->features[WEBR_FEAT_TAG_KIND]         = (int16_t)tkind;
    blk->features[WEBR_FEAT_IN_MAIN]          = (int16_t)ctx->in_main;
    blk->features[WEBR_FEAT_IN_ARTICLE]       = (int16_t)ctx->in_article;
    blk->features[WEBR_FEAT_IN_CHROME]        = (int16_t)in_chrome;
    blk->features[WEBR_FEAT_POS_CLASS_SCORE]  = (int16_t)pos_score;
    blk->features[WEBR_FEAT_NEG_CLASS_SCORE]  = (int16_t)neg_score;
    blk->features[WEBR_FEAT_IS_HEADING]       = (int16_t)(hlevel > 0u);
    blk->features[WEBR_FEAT_IS_CODE_OR_QUOTE] =
        (int16_t)(tag == LXB_TAG_PRE || tag == LXB_TAG_BLOCKQUOTE);
    blk->features[WEBR_FEAT_INTERACTIVE_CNT]  = clamp_i16((int32_t)acc.interactive_cnt);
    blk->features[WEBR_FEAT_DIGIT_RATIO]      = (int16_t)digit_rat;
}

/* --------------------------------------------------------------------------
 * 5. Metadata Extractors (JSON-LD, Title, Author Gate, Published Date)
 * -------------------------------------------------------------------------- */

typedef struct meta_state {
    const char *jsonld_title;
    const char *og_title;
    const char *h1_title;
    int32_t     h1_score;
    const char *doc_title;

    const char *jsonld_date;
    const char *meta_date;
    const char *time_date;

    const char *authors[4][WEBR_READER_MAX_AUTHORS];
    size_t      author_cnt[4];

    bool        jsonld_is_article;
} meta_state_t;

static const char *arena_trim_norm(webr_arena_t *arena, const char *s, size_t len, size_t max_len) {
    if (!s || len == 0u) {
        return NULL;
    }
    char   buf[512];
    size_t cap = (max_len < sizeof(buf) - 1u) ? max_len : (sizeof(buf) - 1u);
    size_t out = 0;
    bool   ws  = true;

    for (size_t i = 0; i < len && out < cap; i++) {
        unsigned char c = (unsigned char)s[i];
        if (is_ws_byte(c)) {
            if (!ws) {
                buf[out++] = ' ';
                ws         = true;
            }
        } else {
            buf[out++] = (char)c;
            ws         = false;
        }
    }
    while (out > 0u && is_ws_byte((unsigned char)buf[out - 1u])) {
        out--;
    }
    return (out > 0u) ? webr_arena_strndup(arena, buf, out) : NULL;
}

static const char *normalize_iso_date(webr_arena_t *arena, const char *s, size_t len) {
    static const char k_pat[10] = "dddd-dd-dd";
    if (!s || len < 10u) {
        return NULL;
    }
    for (size_t i = 0; i + 10u <= len; i++) {
        bool ok = true;
        for (size_t k = 0; k < 10u; k++) {
            char c = s[i + k];
            if (k_pat[k] == 'd') {
                if (c < '0' || c > '9') {
                    ok = false;
                    break;
                }
            } else if (c != '-' && c != '/') {
                ok = false;
                break;
            }
        }
        if (!ok) {
            continue;
        }
        int yr = (s[i] - '0') * 1000 + (s[i + 1u] - '0') * 100 +
                 (s[i + 2u] - '0') * 10 + (s[i + 3u] - '0');
        int mo = (s[i + 5u] - '0') * 10 + (s[i + 6u] - '0');
        int dy = (s[i + 8u] - '0') * 10 + (s[i + 9u] - '0');
        if (yr >= 1970 && yr <= 2100 && mo >= 1 && mo <= 12 && dy >= 1 && dy <= 31) {
            char out[11];
            memcpy(out, s + i, 10u);
            out[4]  = '-';
            out[7]  = '-';
            out[10] = '\0';
            return webr_arena_strndup(arena, out, 10u);
        }
    }
    return NULL;
}

static void add_author_clean(webr_arena_t *arena, meta_state_t *ms, size_t tier,
                             const char *raw, size_t raw_len) {
    size_t *cnt = &ms->author_cnt[tier];
    if (!raw || raw_len == 0u || *cnt >= WEBR_READER_MAX_AUTHORS) {
        return;
    }
    const char *norm = arena_trim_norm(arena, raw, raw_len, 96u);
    if (!norm) {
        return;
    }

    const char *p    = norm;
    size_t      plen = strlen(p);

    static const char k_prefixes[] =
        "written by \0author: \0by \0"
        "\xE4\xBD\x9C\xE8\x80\x85\xEF\xBC\x9A\0" /* 作者： */
        "\xE4\xBD\x9C\xE8\x80\x85:\0"             /* 作者: */
        "\xE6\x96\x87\xEF\xBC\x9A\0"             /* 文： */
        "\xE6\x96\x87/\0";                       /* 文/ */
    for (const char *kp = k_prefixes; *kp != '\0'; ) {
        size_t klen = strlen(kp);
        if (plen > klen && ascii_istarts_with(p, plen, kp)) {
            p    += klen;
            plen -= klen;
            while (plen > 0u && is_ws_byte((unsigned char)*p)) {
                p++;
                plen--;
            }
            break;
        }
        kp += klen + 1u;
    }

    static const char k_seps[] =
        " \xC2\xB7 \0 | \0 \xE2\x80\x94 \0 - \0 \xE2\x80\x93 \0\xC2\xB7\0|\0";
    for (const char *sp = k_seps; *sp != '\0'; ) {
        const char *hit = strstr(p, sp);
        if (hit && hit > p && (size_t)(hit - p) < plen) {
            plen = (size_t)(hit - p);
        }
        sp += strlen(sp) + 1u;
    }
    while (plen > 0u && is_ws_byte((unsigned char)p[plen - 1u])) {
        plen--;
    }

    /* Author Presence Gate checks */
    static const char k_bad_authors[] =
        "login\0sign in\0register\0subscribe\0trending\0recommended\0"
        "comments\0share\0more\0home\0menu\0search\0skip\0admin\0"
        "editor's pick\0related\0advertisement\0sponsored\0"
        "\xE7\xBC\x96\xE8\xBE\x91\xE6\x8E\xA8\xE8\x8D\x90\0"
        "\xE7\x99\xBB\xE5\xBD\x95\0\xE6\xB3\xA8\xE5\x86\x8C\0"
        "\xE7\x83\xAD\xE9\x97\xA8\xE6\xA6\x9C\xE5\x8D\x95\0";
    if (plen < 2u || plen > 64u ||
        ascii_istarts_with(p, plen, "http://") || ascii_istarts_with(p, plen, "https://") ||
        ascii_icontains(p, plen, "www.", 4u) || memchr(p, '@', plen) != NULL ||
        match_packed_list(p, plen, k_bad_authors, false)) {
        return;
    }

    text_metrics_t tm;
    measure_utf8_text(p, plen, &tm);
    if (tm.word_count == 0u || tm.word_count > 12u || tm.digit_count * 2u >= tm.info_chars) {
        return;
    }

    for (size_t i = 0; i < *cnt; i++) {
        if (ascii_ieq_n(ms->authors[tier][i], strlen(ms->authors[tier][i]), p, plen)) {
            return;
        }
    }
    const char *dup = webr_arena_strndup(arena, p, plen);
    if (dup) {
        ms->authors[tier][(*cnt)++] = dup;
    }
}

/* Single out-of-line wrapper avoids expanding yyjson_obj_get at 7 call sites */
static WEBR_NOINLINE yyjson_val *j_obj_get(yyjson_val *obj, const char *key) {
    return yyjson_obj_get(obj, key);
}

static bool jsonld_type_is_article(yyjson_val *type_val) {
    static const char k_types[] =
        "Article\0NewsArticle\0BlogPosting\0TechArticle\0Report\0ScholarlyArticle\0";
    if (!type_val) {
        return false;
    }
    if (yyjson_is_str(type_val)) {
        return match_packed_list(yyjson_get_str(type_val), yyjson_get_len(type_val),
                                 k_types, false);
    }
    if (yyjson_is_arr(type_val)) {
        size_t      idx = 0;
        size_t      max = 0;
        yyjson_val *it  = NULL;
        yyjson_arr_foreach(type_val, idx, max, it) {
            if (jsonld_type_is_article(it)) {
                return true;
            }
        }
    }
    return false;
}

static void extract_jsonld_author_val(yyjson_val *av, webr_arena_t *arena, meta_state_t *ms) {
    if (!av) {
        return;
    }
    if (yyjson_is_str(av)) {
        add_author_clean(arena, ms, 0u, yyjson_get_str(av), yyjson_get_len(av));
    } else if (yyjson_is_obj(av)) {
        yyjson_val *nv = j_obj_get(av, "name");
        if (nv && yyjson_is_str(nv)) {
            add_author_clean(arena, ms, 0u, yyjson_get_str(nv), yyjson_get_len(nv));
        }
    } else if (yyjson_is_arr(av)) {
        size_t      idx = 0;
        size_t      max = 0;
        yyjson_val *it  = NULL;
        yyjson_arr_foreach(av, idx, max, it) {
            extract_jsonld_author_val(it, arena, ms);
        }
    }
}

static void inspect_jsonld_val(yyjson_val *val, webr_arena_t *arena, meta_state_t *ms, int depth) {
    if (!val || depth > 4) {
        return;
    }
    if (yyjson_is_arr(val)) {
        size_t      idx = 0;
        size_t      max = 0;
        yyjson_val *it  = NULL;
        yyjson_arr_foreach(val, idx, max, it) {
            inspect_jsonld_val(it, arena, ms, depth + 1);
        }
        return;
    }
    if (!yyjson_is_obj(val)) {
        return;
    }

    yyjson_val *graph = j_obj_get(val, "@graph");
    if (graph) {
        inspect_jsonld_val(graph, arena, ms, depth + 1);
    }

    bool is_art = jsonld_type_is_article(j_obj_get(val, "@type"));
    if (is_art) {
        ms->jsonld_is_article = true;
    }

    yyjson_val *hl = j_obj_get(val, "headline");
    if (!hl && is_art) {
        hl = j_obj_get(val, "name");
    }
    if (!ms->jsonld_title && hl && yyjson_is_str(hl)) {
        ms->jsonld_title = arena_trim_norm(arena, yyjson_get_str(hl), yyjson_get_len(hl), 240u);
    }

    if (!ms->jsonld_date) {
        yyjson_val *dp = j_obj_get(val, "datePublished");
        if (!dp) {
            dp = j_obj_get(val, "dateCreated");
        }
        if (dp && yyjson_is_str(dp)) {
            ms->jsonld_date = normalize_iso_date(arena, yyjson_get_str(dp), yyjson_get_len(dp));
        }
    }

    extract_jsonld_author_val(j_obj_get(val, "author"), arena, ms);
}

static void check_jsonld_script(lxb_dom_node_t *node, const lxb_dom_element_t *el,
                                webr_arena_t *arena, meta_state_t *ms) {
    webr_str_view_t st = webr_dom_get_attr(el, "type");
    if (!st.ptr || !ascii_icontains(st.ptr, st.len, "ld+json", 7u)) {
        return;
    }
    size_t      tlen = 0;
    lxb_char_t *txt  = lxb_dom_node_text_content(node, &tlen);
    if (!txt) {
        return;
    }
    if (tlen > 0u && tlen <= WEBR_READER_MAX_JSONLD) {
        yyjson_doc *ld = yyjson_read((const char *)txt, tlen, 0);
        if (ld) {
            inspect_jsonld_val(yyjson_doc_get_root(ld), arena, ms, 0);
            yyjson_doc_free(ld);
        }
    }
    (void)lxb_dom_document_destroy_text(node->owner_document, txt);
}

static void collect_head_meta(webr_document_t *doc, webr_arena_t *arena, meta_state_t *ms) {
    static const char k_meta_dates[] =
        "publish-date\0pubdate\0date\0dc.date.issued\0";

    lxb_dom_node_t *head = doc->lxb_doc->head
                               ? lxb_dom_interface_node(doc->lxb_doc->head)
                               : NULL;
    if (!head) {
        return;
    }
    for (lxb_dom_node_t *cur = head->first_child; cur != NULL; cur = cur->next) {
        if (cur->type != LXB_DOM_NODE_TYPE_ELEMENT) {
            continue;
        }
        lxb_tag_id_t       tag = lxb_dom_node_tag_id(cur);
        lxb_dom_element_t *el  = lxb_dom_interface_element(cur);
        if (tag == LXB_TAG_TITLE && !ms->doc_title) {
            size_t      tlen = 0;
            lxb_char_t *txt  = lxb_dom_node_text_content(cur, &tlen);
            if (txt) {
                ms->doc_title = arena_trim_norm(arena, (const char *)txt, tlen, 240u);
                (void)lxb_dom_document_destroy_text(cur->owner_document, txt);
            }
        } else if (tag == LXB_TAG_SCRIPT) {
            check_jsonld_script(cur, el, arena, ms);
        } else if (tag == LXB_TAG_META) {
            webr_str_view_t content = webr_dom_get_attr(el, "content");
            if (content.ptr && content.len > 0u) {
                webr_str_view_t prop  = webr_dom_get_attr(el, "property");
                webr_str_view_t name  = webr_dom_get_attr(el, "name");
                webr_str_view_t iprop = webr_dom_get_attr(el, "itemprop");
                if (!ms->og_title &&
                    (ascii_ieq(prop.ptr, prop.len, "og:title") ||
                     ascii_ieq(name.ptr, name.len, "twitter:title"))) {
                    ms->og_title = arena_trim_norm(arena, content.ptr, content.len, 240u);
                }
                if (ascii_ieq(name.ptr, name.len, "author") ||
                    ascii_ieq(name.ptr, name.len, "dc.creator") ||
                    ascii_ieq(prop.ptr, prop.len, "article:author")) {
                    add_author_clean(arena, ms, 1u, content.ptr, content.len);
                }
                if (!ms->meta_date &&
                    (ascii_ieq(prop.ptr, prop.len, "article:published_time") ||
                     match_packed_list(name.ptr, name.len, k_meta_dates, false) ||
                     ascii_ieq(iprop.ptr, iprop.len, "datePublished"))) {
                    ms->meta_date = normalize_iso_date(arena, content.ptr, content.len);
                }
            }
        }
    }
}

static void scan_inline_meta(webr_document_t *doc, lxb_dom_node_t *parent,
                             webr_sbuf_t *scratch, webr_arena_t *arena, meta_state_t *ms) {
    if (ms->time_date && ms->author_cnt[2] > 0u) {
        return;
    }
    for (lxb_dom_node_t *sub = parent->first_child; sub != NULL; sub = sub->next) {
        if (sub->type != LXB_DOM_NODE_TYPE_ELEMENT) {
            continue;
        }
        lxb_tag_id_t       stag = lxb_dom_node_tag_id(sub);
        lxb_dom_element_t *sel  = lxb_dom_interface_element(sub);
        if (stag == LXB_TAG_TIME && !ms->time_date) {
            webr_str_view_t dt = webr_dom_get_attr(sel, "datetime");
            if (dt.ptr && dt.len > 0u) {
                ms->time_date = normalize_iso_date(arena, dt.ptr, dt.len);
            }
        } else if (token_list_contains(webr_dom_get_attr(sel, "rel"), "author")) {
            block_text_acc_t tmp;
            collect_el_text(doc, sub, false, false, true, scratch, &tmp);
            add_author_clean(arena, ms, 2u, scratch->data, scratch->len);
        }
    }
}

/* Single unified DFS over <body>: collects visible blocks + incremental context + body metadata! */
static void walk_body_blocks(webr_document_t *doc, lxb_dom_node_t *root,
                             walk_ctx_t *ctx, webr_sbuf_t *scratch,
                             webr_arena_t *arena, block_vec_t *vec,
                             meta_state_t *ms, uint32_t *out_interactive_total) {
    if (!root || vec->oom || ctx->depth >= WEBR_READER_MAX_DEPTH) {
        return;
    }

    for (lxb_dom_node_t *cur = root->first_child; cur != NULL && !vec->oom; cur = cur->next) {
        if (cur->type != LXB_DOM_NODE_TYPE_ELEMENT) {
            continue;
        }

        lxb_tag_id_t       tag = lxb_dom_node_tag_id(cur);
        lxb_dom_element_t *el  = lxb_dom_interface_element(cur);
        if (tag == LXB_TAG_SCRIPT) {
            check_jsonld_script(cur, el, arena, ms);
            continue;
        }
        if (is_skipped_tag(tag)) {
            continue;
        }

        webr_node_slot_t *slot = webr_doc_slot_for_lxb(doc, cur);
        if (slot && webr_style_is_subtree_pruned(doc, slot)) {
            continue;
        }

        bool visible = slot ? webr_style_is_visible(doc, slot) : true;
        if (visible && is_interactive_control_el(el, tag)) {
            (*out_interactive_total)++;
        }

        /* Save & push incremental ancestor context */
        uint8_t saved_main   = ctx->in_main;
        uint8_t saved_art    = ctx->in_article;
        uint8_t saved_chrome = ctx->in_chrome;
        uint8_t saved_hdr    = ctx->saw_header;
        uint8_t d            = ctx->depth;

        if (tag == LXB_TAG_MAIN) {
            ctx->in_main = 1u;
        } else if (tag == LXB_TAG_ARTICLE) {
            ctx->in_article = 1u;
        } else if (tag == LXB_TAG_NAV || tag == LXB_TAG_FOOTER || tag == LXB_TAG_ASIDE) {
            ctx->in_chrome = 1u;
        } else if (tag == LXB_TAG_HEADER) {
            ctx->saw_header = 1u;
        }

        webr_str_view_t role = webr_dom_get_attr(el, "role");
        if (role.ptr && role.len > 0u) {
            if (ascii_ieq(role.ptr, role.len, "main")) {
                ctx->in_main = 1u;
            } else if (ascii_ieq(role.ptr, role.len, "article")) {
                ctx->in_article = 1u;
            } else if (match_packed_list(role.ptr, role.len,
                                         "navigation\0banner\0contentinfo\0complementary\0", false)) {
                ctx->in_chrome = 1u;
            }
        }

        uint8_t cls_hit   = score_el_class_id(el);
        ctx->hit_stack[d] = cls_hit;
        ctx->depth        = (uint8_t)(d + 1u);

        bool in_chrome_now = (ctx->in_chrome || (ctx->saw_header && !ctx->in_article));

        /* Body metadata hooks (fast-pathed by cls_hit == 2 for byline/author) */
        if (visible && !in_chrome_now) {
            if (tag == LXB_TAG_TIME && !ms->time_date) {
                webr_str_view_t dt = webr_dom_get_attr(el, "datetime");
                if (dt.ptr && dt.len > 0u) {
                    ms->time_date = normalize_iso_date(arena, dt.ptr, dt.len);
                }
            }
            webr_str_view_t rel   = webr_dom_get_attr(el, "rel");
            webr_str_view_t iprop = webr_dom_get_attr(el, "itemprop");
            if (token_list_contains(rel, "author") ||
                ascii_ieq(iprop.ptr, iprop.len, "author")) {
                block_text_acc_t tmp;
                collect_el_text(doc, cur, false, false, true, scratch, &tmp);
                add_author_clean(arena, ms, 2u, scratch->data, scratch->len);
            } else if ((cls_hit & 4u) != 0u && ms->author_cnt[3] < WEBR_READER_MAX_AUTHORS) {
                block_text_acc_t tmp;
                collect_el_text(doc, cur, false, false, true, scratch, &tmp);
                add_author_clean(arena, ms, 3u, scratch->data, scratch->len);
            }
        }

        if (!visible) {
            walk_body_blocks(doc, cur, ctx, scratch, arena, vec, ms, out_interactive_total);
        } else if (tag == LXB_TAG_P || (tag >= LXB_TAG_H1 && tag <= LXB_TAG_H6) ||
                   tag == LXB_TAG_BLOCKQUOTE || tag == LXB_TAG_PRE ||
                   tag == LXB_TAG_FIGCAPTION || tag == LXB_TAG_TD || tag == LXB_TAG_TH ||
                   tag == LXB_TAG_DT || tag == LXB_TAG_DD) {
            size_t before = vec->count;
            emit_block(doc, cur, tag, false, ctx, scratch, arena, vec);
            if (tag == LXB_TAG_H1 && vec->count > before) {
                const webr_reader_block_t *hb = &vec->items[before];
                if (hb->text.len >= 4u && hb->text.len <= 240u) {
                    int32_t sc = 80 + ((ctx->in_article || ctx->in_main) ? 15 : 0)
                                 - ((in_chrome_now || hb->features[WEBR_FEAT_NEG_CLASS_SCORE] > 0) ? 35 : 0)
                                 + ((hb->text.len >= 12u) ? 8 : 0);
                    if (!ms->h1_title || sc > ms->h1_score) {
                        ms->h1_title = hb->text.ptr;
                        ms->h1_score = sc;
                    }
                }
            }
            if (!in_chrome_now) {
                scan_inline_meta(doc, cur, scratch, arena, ms);
            }
        } else if (tag == LXB_TAG_LI && !has_block_child_el(doc, cur)) {
            emit_block(doc, cur, tag, false, ctx, scratch, arena, vec);
        } else {
            bool is_cont = (tag == LXB_TAG_DIV || tag == LXB_TAG_SECTION ||
                            tag == LXB_TAG_ARTICLE || tag == LXB_TAG_MAIN ||
                            tag == LXB_TAG_NAV || tag == LXB_TAG_FOOTER ||
                            tag == LXB_TAG_ASIDE || tag == LXB_TAG_HEADER ||
                            tag == LXB_TAG_FORM);
            if (is_cont && !has_block_child_el(doc, cur)) {
                emit_block(doc, cur, tag, false, ctx, scratch, arena, vec);
                if (!in_chrome_now) {
                    scan_inline_meta(doc, cur, scratch, arena, ms);
                }
            } else {
                if (is_cont) {
                    emit_block(doc, cur, tag, true, ctx, scratch, arena, vec);
                }
                walk_body_blocks(doc, cur, ctx, scratch, arena, vec, ms, out_interactive_total);
            }
        }

        ctx->depth      = d;
        ctx->in_main    = saved_main;
        ctx->in_article = saved_art;
        ctx->in_chrome  = saved_chrome;
        ctx->saw_header = saved_hdr;
    }
}

static const char *strip_title_suffix(webr_arena_t *arena, const char *raw) {
    if (!raw || raw[0] == '\0') {
        return NULL;
    }
    static const char k_seps[] =
        " | \0 - \0 \xE2\x80\x94 \0 \xE2\x80\x93 \0 :: \0 \xC2\xB7 \0";
    size_t best_len = strlen(raw);
    for (const char *sp = k_seps; *sp != '\0'; ) {
        const char *hit = strstr(raw, sp);
        if (hit) {
            size_t left = (size_t)(hit - raw);
            if (left >= 6u && left < best_len) {
                best_len = left;
            }
        }
        sp += strlen(sp) + 1u;
    }
    while (best_len > 0u && is_ws_byte((unsigned char)raw[best_len - 1u])) {
        best_len--;
    }
    return webr_arena_strndup(arena, raw, best_len);
}

static const char *select_best_title(webr_arena_t *arena, const meta_state_t *ms) {
    if (ms->jsonld_title && strlen(ms->jsonld_title) >= 4u) {
        return ms->jsonld_title;
    }
    if (ms->og_title && strlen(ms->og_title) >= 4u) {
        return strip_title_suffix(arena, ms->og_title);
    }
    if (ms->h1_title && ms->h1_score >= 60) {
        return ms->h1_title;
    }
    if (ms->doc_title) {
        return strip_title_suffix(arena, ms->doc_title);
    }
    return ms->h1_title ? ms->h1_title : "";
}

/* --------------------------------------------------------------------------
 * 6. Kept Node ID Binary Search & Markdown Renderer
 * -------------------------------------------------------------------------- */

static int cmp_node_id(const void *a, const void *b) {
    webr_node_id_t va = *(const webr_node_id_t *)a;
    webr_node_id_t vb = *(const webr_node_id_t *)b;
    return (va < vb) ? -1 : ((va > vb) ? 1 : 0);
}

bool webr_reader_is_node_kept(const webr_reader_result_t *res, webr_node_id_t id) {
    if (!res || !res->kept_node_ids || res->kept_node_id_count == 0u ||
        id == WEBR_NODE_ID_NULL) {
        return false;
    }
    size_t lo = 0;
    size_t hi = res->kept_node_id_count;
    while (lo < hi) {
        size_t         mid = lo + (hi - lo) / 2u;
        webr_node_id_t v   = res->kept_node_ids[mid];
        if (v == id) {
            return true;
        }
        if (v < id) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return false;
}

static const char *render_markdown(const webr_reader_block_t *blocks, size_t block_count,
                                   webr_sbuf_t *sb, webr_arena_t *arena) {
    webr_sbuf_clear(sb);
    bool prev_was_li = false;

    for (size_t i = 0; i < block_count; i++) {
        const webr_reader_block_t *b = &blocks[i];
        if (!b->kept || !b->text.ptr || b->text.len == 0u) {
            continue;
        }
        if (prev_was_li && b->tag_kind != WEBR_RTAG_LI) {
            (void)webr_sbuf_append_char(sb, '\n');
            prev_was_li = false;
        }
        if (b->heading_level >= 1u && b->heading_level <= 6u) {
            for (uint8_t h = 0; h < b->heading_level; h++) {
                (void)webr_sbuf_append_char(sb, '#');
            }
            (void)webr_sbuf_append_char(sb, ' ');
            (void)webr_sbuf_append(sb, b->text.ptr, b->text.len);
            (void)webr_sbuf_append(sb, "\n\n", 2u);
        } else if (b->tag_kind == WEBR_RTAG_QUOTE) {
            lxb_tag_id_t tag = b->lxb_node ? lxb_dom_node_tag_id(b->lxb_node) : LXB_TAG_BLOCKQUOTE;
            if (tag == LXB_TAG_PRE) {
                (void)webr_sbuf_append(sb, "```\n", 4u);
                (void)webr_sbuf_append(sb, b->text.ptr, b->text.len);
                (void)webr_sbuf_append(sb, "\n```\n\n", 6u);
            } else {
                (void)webr_sbuf_append(sb, "> ", 2u);
                for (size_t k = 0; k < b->text.len; k++) {
                    char c = b->text.ptr[k];
                    (void)webr_sbuf_append_char(sb, c);
                    if (c == '\n') {
                        (void)webr_sbuf_append(sb, "> ", 2u);
                    }
                }
                (void)webr_sbuf_append(sb, "\n\n", 2u);
            }
        } else if (b->tag_kind == WEBR_RTAG_LI) {
            (void)webr_sbuf_append(sb, "- ", 2u);
            (void)webr_sbuf_append(sb, b->text.ptr, b->text.len);
            (void)webr_sbuf_append_char(sb, '\n');
            prev_was_li = true;
        } else {
            (void)webr_sbuf_append(sb, b->text.ptr, b->text.len);
            (void)webr_sbuf_append(sb, "\n\n", 2u);
        }
    }

    while (sb->len > 0u && (sb->data[sb->len - 1u] == '\n' || sb->data[sb->len - 1u] == '\r')) {
        sb->len--;
    }
    return (sb->len > 0u) ? webr_arena_strndup(arena, sb->data, sb->len) : "";
}

/* --------------------------------------------------------------------------
 * 7. Main Reader Pipeline & JSON Serializer
 * -------------------------------------------------------------------------- */

webr_status_t webr_reader_extract(webr_document_t *doc,
                                  const char *page_url,
                                  const webr_gbdt_forest_t *custom_forest_or_null,
                                  webr_arena_t *arena,
                                  webr_reader_result_t *out_res) {
    (void)page_url;
    if (!doc || !doc->lxb_doc || !arena || !out_res) {
        return WEBR_ERR_INVALID_ARG;
    }

    memset(out_res, 0, sizeof(*out_res));

    const webr_gbdt_forest_t *forest = custom_forest_or_null
                                           ? custom_forest_or_null
                                           : &k_default_forest;

    webr_sbuf_t scratch;
    webr_sbuf_init(&scratch, NULL);

    meta_state_t ms;
    memset(&ms, 0, sizeof(ms));
    collect_head_meta(doc, arena, &ms);

    lxb_dom_node_t *body_root = doc->lxb_doc->body
                                    ? lxb_dom_interface_node(doc->lxb_doc->body)
                                    : lxb_dom_interface_node(doc->lxb_doc);

    walk_ctx_t wctx;
    memset(&wctx, 0, sizeof(wctx));
    block_vec_t vec;
    memset(&vec, 0, sizeof(vec));
    uint32_t total_interactive = 0;

    walk_body_blocks(doc, body_root, &wctx, &scratch, arena, &vec, &ms, &total_interactive);
    if (vec.oom) {
        free(vec.items);
        webr_sbuf_free(&scratch);
        return WEBR_ERR_OOM;
    }

    size_t n = vec.count;

    /* Fill relative document position & 8 sliding-window neighbor features */
    for (size_t i = 0; i < n; i++) {
        webr_reader_block_t *b = &vec.items[i];
        int32_t rpos = (n > 1u) ? (int32_t)((i * 1000u) / (n - 1u)) : 500;
        b->features[WEBR_FEAT_REL_DOC_POS] = clamp_i16(rpos);

        if (i > 0u) {
            const webr_reader_block_t *p = &vec.items[i - 1u];
            b->features[WEBR_FEAT_PREV_TEXT_CHARS]  = p->features[WEBR_FEAT_TEXT_CHARS];
            b->features[WEBR_FEAT_PREV_LINK_DENS]   = p->features[WEBR_FEAT_LINK_DENSITY];
            b->features[WEBR_FEAT_PREV_NEG_SCORE]   = p->features[WEBR_FEAT_NEG_CLASS_SCORE];
            b->features[WEBR_FEAT_PREV_SAME_PARENT] =
                (p->lxb_node && b->lxb_node && p->lxb_node->parent == b->lxb_node->parent) ? 1 : 0;
        }
        if (i + 1u < n) {
            const webr_reader_block_t *nx = &vec.items[i + 1u];
            b->features[WEBR_FEAT_NEXT_TEXT_CHARS]  = nx->features[WEBR_FEAT_TEXT_CHARS];
            b->features[WEBR_FEAT_NEXT_LINK_DENS]   = nx->features[WEBR_FEAT_LINK_DENSITY];
            b->features[WEBR_FEAT_NEXT_NEG_SCORE]   = nx->features[WEBR_FEAT_NEG_CLASS_SCORE];
            b->features[WEBR_FEAT_NEXT_SAME_PARENT] =
                (nx->lxb_node && b->lxb_node && nx->lxb_node->parent == b->lxb_node->parent) ? 1 : 0;
        }
    }

    /* Pure-integer GBDT inference */
    int32_t thresh = (int32_t)forest->threshold;
    for (size_t i = 0; i < n; i++) {
        vec.items[i].logit = webr_gbdt_predict(forest, vec.items[i].features,
                                               WEBR_READER_FEAT_COUNT);
        vec.items[i].kept  = (vec.items[i].logit > thresh);
    }

    /* Context smoothing: prune isolated low-confidence orphans; keep headings before kept prose */
    for (size_t i = 0; i < n; i++) {
        webr_reader_block_t *b = &vec.items[i];
        if (!b->kept || b->features[WEBR_FEAT_IS_HEADING] != 0) {
            continue;
        }
        bool prev_kept = (i > 0u) && vec.items[i - 1u].kept;
        bool next_kept = (i + 1u < n) && vec.items[i + 1u].kept;
        if (!prev_kept && !next_kept && b->logit < thresh + 250 &&
            b->features[WEBR_FEAT_WORD_COUNT] < 12 &&
            b->features[WEBR_FEAT_IN_ARTICLE] == 0 &&
            b->features[WEBR_FEAT_IN_MAIN] == 0 &&
            b->features[WEBR_FEAT_POS_CLASS_SCORE] == 0) {
            b->kept = false;
        }
    }

    for (size_t i = 0; i < n; i++) {
        webr_reader_block_t *b = &vec.items[i];
        if (b->features[WEBR_FEAT_IS_HEADING] == 0 || b->kept ||
            b->features[WEBR_FEAT_IN_CHROME] != 0 ||
            b->features[WEBR_FEAT_NEG_CLASS_SCORE] >= 6 ||
            b->features[WEBR_FEAT_LINK_DENSITY] > 400 ||
            b->features[WEBR_FEAT_INTERACTIVE_CNT] > 0) {
            continue;
        }
        size_t look_end = (i + 4u < n) ? (i + 4u) : n;
        for (size_t j = i + 1u; j < look_end; j++) {
            const webr_reader_block_t *nb = &vec.items[j];
            if (nb->kept && nb->features[WEBR_FEAT_IS_HEADING] == 0) {
                b->kept = true;
                break;
            }
            if (nb->features[WEBR_FEAT_IS_HEADING] != 0 ||
                nb->features[WEBR_FEAT_IN_CHROME] != 0) {
                break;
            }
        }
    }

    webr_reader_block_t *arena_blocks = NULL;
    if (n > 0u) {
        arena_blocks = (webr_reader_block_t *)webr_arena_alloc_aligned(
            arena, n * sizeof(webr_reader_block_t), sizeof(void *));
        if (!arena_blocks) {
            free(vec.items);
            webr_sbuf_free(&scratch);
            return WEBR_ERR_OOM;
        }
        memcpy(arena_blocks, vec.items, n * sizeof(webr_reader_block_t));
    }
    free(vec.items);

    uint32_t kept_cnt       = 0;
    uint32_t pruned_cnt     = 0;
    uint32_t kept_prose_cnt = 0;
    uint32_t kept_words     = 0;
    uint32_t link_heavy_cnt = 0;
    uint32_t nontrivial_cnt = 0;
    bool     any_in_article = false;

    for (size_t i = 0; i < n; i++) {
        const webr_reader_block_t *b = &arena_blocks[i];
        if (b->features[WEBR_FEAT_TEXT_CHARS] >= 10) {
            nontrivial_cnt++;
        }
        if (b->features[WEBR_FEAT_LINK_DENSITY] >= 500) {
            link_heavy_cnt++;
        }
        if (b->kept) {
            kept_cnt++;
            kept_words += (uint32_t)b->features[WEBR_FEAT_WORD_COUNT];
            if (b->features[WEBR_FEAT_IS_HEADING] == 0 &&
                (b->features[WEBR_FEAT_TEXT_CHARS] >= 40 ||
                 b->features[WEBR_FEAT_WORD_COUNT] >= 8)) {
                kept_prose_cnt++;
            }
            if (b->features[WEBR_FEAT_IN_ARTICLE] != 0) {
                any_in_article = true;
            }
        } else {
            pruned_cnt++;
        }
    }

    webr_node_id_t *kept_ids    = NULL;
    size_t          kept_id_cnt = 0;
    if (kept_cnt > 0u) {
        kept_ids = (webr_node_id_t *)webr_arena_alloc_aligned(
            arena, (size_t)kept_cnt * sizeof(webr_node_id_t), sizeof(webr_node_id_t));
        if (!kept_ids) {
            webr_sbuf_free(&scratch);
            return WEBR_ERR_OOM;
        }
        for (size_t i = 0; i < n; i++) {
            if (arena_blocks[i].kept && arena_blocks[i].node_id != WEBR_NODE_ID_NULL) {
                kept_ids[kept_id_cnt++] = arena_blocks[i].node_id;
            }
        }
        if (kept_id_cnt > 1u) {
            qsort(kept_ids, kept_id_cnt, sizeof(webr_node_id_t), cmp_node_id);
        }
    }

    const char **arena_authors = NULL;
    size_t       src_au_cnt    = 0;
    for (size_t t = 0; t < 4u; t++) {
        if (ms.author_cnt[t] > 0u) {
            src_au_cnt    = ms.author_cnt[t];
            arena_authors = (const char **)webr_arena_alloc_aligned(
                arena, src_au_cnt * sizeof(const char *), sizeof(const char *));
            if (!arena_authors) {
                webr_sbuf_free(&scratch);
                return WEBR_ERR_OOM;
            }
            memcpy(arena_authors, ms.authors[t], src_au_cnt * sizeof(const char *));
            break;
        }
    }

    const char *pub_date    = ms.jsonld_date ? ms.jsonld_date
                                             : (ms.meta_date ? ms.meta_date : ms.time_date);
    bool        has_art_sig = any_in_article || ms.jsonld_is_article ||
                              (pub_date != NULL) || (src_au_cnt > 0u);
    const char *page_type   = "other";

    if (kept_prose_cnt >= 2u && kept_words >= 60u &&
        (kept_words >= 120u || kept_prose_cnt >= 3u || has_art_sig) &&
        ((size_t)kept_prose_cnt * 100u >= n * 12u || kept_words >= 180u)) {
        page_type = "article";
    } else if (n >= 5u && link_heavy_cnt >= 5u &&
               ((size_t)link_heavy_cnt * 100u >= (size_t)nontrivial_cnt * 35u ||
                (size_t)link_heavy_cnt * 100u >= n * 25u)) {
        page_type = "listing";
    } else if (total_interactive >= 6u && kept_words < 120u) {
        page_type = "app";
    }

    out_res->page_type          = page_type;
    out_res->title              = select_best_title(arena, &ms);
    out_res->authors            = arena_authors;
    out_res->author_count       = src_au_cnt;
    out_res->published_at       = pub_date;
    out_res->body_markdown      = render_markdown(arena_blocks, n, &scratch, arena);
    out_res->word_count         = kept_words;
    out_res->kept_blocks        = kept_cnt;
    out_res->pruned_blocks      = pruned_cnt;
    out_res->blocks             = arena_blocks;
    out_res->block_count        = n;
    out_res->kept_node_ids      = kept_ids;
    out_res->kept_node_id_count = kept_id_cnt;

    webr_sbuf_free(&scratch);
    return WEBR_OK;
}

/* Single out-of-line yyjson key/val setter collapses pool-alloc expansions under -Os */
static WEBR_NOINLINE void j_set_field(yyjson_mut_doc *jdoc, yyjson_mut_val *obj,
                                      const char *k, int kind,
                                      const char *s, uint32_t u, yyjson_mut_val *v) {
    yyjson_mut_val *val = v;
    if (kind == 0) {
        val = yyjson_mut_str(jdoc, s ? s : "");
    } else if (kind == 1) {
        val = yyjson_mut_uint(jdoc, (uint64_t)u);
    } else if (kind == 2) {
        val = yyjson_mut_null(jdoc);
    }
    if (val) {
        yyjson_mut_obj_add_val(jdoc, obj, k, val);
    }
}

const char *webr_reader_to_json(const webr_reader_result_t *res, webr_arena_t *arena) {
    if (!res || !arena) {
        return NULL;
    }

    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!jdoc) {
        return NULL;
    }

    yyjson_mut_val *root = yyjson_mut_obj(jdoc);
    yyjson_mut_doc_set_root(jdoc, root);

    j_set_field(jdoc, root, "page_type", 0, res->page_type ? res->page_type : "other", 0u, NULL);
    j_set_field(jdoc, root, "title", 0, res->title, 0u, NULL);

    yyjson_mut_val *au_arr = yyjson_mut_arr(jdoc);
    for (size_t i = 0; i < res->author_count; i++) {
        if (res->authors && res->authors[i]) {
            yyjson_mut_arr_add_str(jdoc, au_arr, res->authors[i]);
        }
    }
    j_set_field(jdoc, root, "authors", 3, NULL, 0u, au_arr);
    if (res->published_at && res->published_at[0] != '\0') {
        j_set_field(jdoc, root, "published_at", 0, res->published_at, 0u, NULL);
    } else {
        j_set_field(jdoc, root, "published_at", 2, NULL, 0u, NULL);
    }
    j_set_field(jdoc, root, "word_count", 1, NULL, res->word_count, NULL);
    j_set_field(jdoc, root, "kept_blocks", 1, NULL, res->kept_blocks, NULL);
    j_set_field(jdoc, root, "pruned_blocks", 1, NULL, res->pruned_blocks, NULL);
    j_set_field(jdoc, root, "body_markdown", 0, res->body_markdown, 0u, NULL);

    size_t jlen = 0;
    char  *jstr = yyjson_mut_write(jdoc, 0, &jlen);
    yyjson_mut_doc_free(jdoc);
    if (!jstr) {
        return NULL;
    }

    char *copy = webr_arena_strndup(arena, jstr, jlen);
    free(jstr);
    return copy;
}
