#include "dom/webr_dom.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * WebR 7-Property Min-Style Visibility Engine (Pure C11, zero Lexbor CSSOM)
 *
 * Supported CSS properties (RFC-0002 §3.1):
 *   1. display            (none / contents / block / inline / other)
 *   2. visibility         (visible / hidden / collapse)
 *   3. opacity            (opacity == 0)
 *   4. pointer-events     (none / auto)
 *   5. content-visibility (hidden / visible)
 *   6. cursor             (pointer / other)
 *   7. HTML semantic hidden ([hidden], aria-hidden="true", inert,
 *      <template>, <script>, <style>, <noscript>, <head>)
 * ========================================================================== */

#define WEBR_VIEWPORT_WIDTH_PX   1280.0
#define WEBR_VIEWPORT_HEIGHT_PX  800.0
#define WEBR_CSS_MAX_NEST_DEPTH  32u
#define WEBR_SEL_MAX_DEPTH       16u
#define WEBR_BUCKET_CHUNK_CAP    8u

/* Special sentinel for CSS `inherit` keyword inside declaration values */
#define WEBR_VAL_INHERIT         0xFFu

typedef enum webr_prop_id {
    WEBR_PROP_DISPLAY = 0,
    WEBR_PROP_VISIBILITY,
    WEBR_PROP_OPACITY,
    WEBR_PROP_POINTER_EVENTS,
    WEBR_PROP_CONTENT_VISIBILITY,
    WEBR_PROP_CURSOR,
    WEBR_PROP_COUNT
} webr_prop_id_t;

typedef struct webr_decl_set {
    uint8_t present_mask;   /* bit i set if property i declared */
    uint8_t important_mask; /* bit i set if property i declared !important */
    uint8_t values[WEBR_PROP_COUNT];
} webr_decl_set_t;

/* Selector AST (allocated in webr_minstyle_t.arena) */
typedef enum webr_comb {
    WEBR_COMB_NONE = 0,
    WEBR_COMB_DESCENDANT,  /* ' ' */
    WEBR_COMB_CHILD,       /* '>' */
    WEBR_COMB_ADJ_SIBLING, /* '+' */
    WEBR_COMB_GEN_SIBLING  /* '~' */
} webr_comb_t;

typedef enum webr_attr_op {
    WEBR_ATTR_EXISTS = 0, /* [a] */
    WEBR_ATTR_EQ,         /* [a=v] */
    WEBR_ATTR_WORD,       /* [a~=v] */
    WEBR_ATTR_DASH,       /* [a|=v] */
    WEBR_ATTR_PREFIX,     /* [a^=v] */
    WEBR_ATTR_SUFFIX,     /* [a$=v] */
    WEBR_ATTR_SUBSTR      /* [a*=v] */
} webr_attr_op_t;

typedef enum webr_pseudo_kind {
    WEBR_PSEUDO_NONE = 0,
    WEBR_PSEUDO_FIRST_CHILD,
    WEBR_PSEUDO_LAST_CHILD,
    WEBR_PSEUDO_ONLY_CHILD,
    WEBR_PSEUDO_FIRST_OF_TYPE,
    WEBR_PSEUDO_LAST_OF_TYPE,
    WEBR_PSEUDO_NTH_CHILD,
    WEBR_PSEUDO_CHECKED,
    WEBR_PSEUDO_DISABLED,
    WEBR_PSEUDO_ENABLED,
    WEBR_PSEUDO_EMPTY,
    WEBR_PSEUDO_HIDDEN,
    WEBR_PSEUDO_ROOT,
    WEBR_PSEUDO_FOCUS,
    WEBR_PSEUDO_LINK,
    WEBR_PSEUDO_NOT,
    WEBR_PSEUDO_IS,
    WEBR_PSEUDO_WHERE,
    WEBR_PSEUDO_NEVER_MATCH /* :hover, :active, :visited, unknown */
} webr_pseudo_kind_t;

typedef enum webr_simple_kind {
    WEBR_SIMPLE_TAG = 1,
    WEBR_SIMPLE_ID,
    WEBR_SIMPLE_CLASS,
    WEBR_SIMPLE_ATTR,
    WEBR_SIMPLE_PSEUDO
} webr_simple_kind_t;

typedef struct webr_sel_chain webr_sel_chain_t;

typedef struct webr_sel_list {
    webr_sel_chain_t     *chain;
    struct webr_sel_list *next;
} webr_sel_list_t;

typedef struct webr_simple_sel {
    webr_simple_kind_t      kind;
    const char             *name;
    size_t                  name_len;
    const char             *value;
    size_t                  value_len;
    webr_attr_op_t          attr_op;
    bool                    attr_ci; /* case-insensitive flag */
    webr_pseudo_kind_t      pseudo;
    int32_t                 nth_a;
    int32_t                 nth_b;
    webr_sel_list_t        *sub_list; /* for :not(), :is(), :where() */
    struct webr_simple_sel *next;
} webr_simple_sel_t;

typedef struct webr_compound_sel {
    webr_simple_sel_t *first;
    webr_comb_t        comb_to_prev; /* combinator between [i-1] and [i] */
} webr_compound_sel_t;

struct webr_sel_chain {
    webr_compound_sel_t *parts; /* left-to-right; parts[count-1] is rightmost */
    uint16_t             count;
    uint32_t             specificity; /* (a << 16) | (b << 8) | c */
};

typedef struct webr_style_rule {
    webr_sel_chain_t *selector;
    webr_decl_set_t   decls;
    uint32_t          specificity;
    uint32_t          order;
    uint8_t           is_doc_style;
    uint8_t           inactive;
} webr_style_rule_t;

typedef struct webr_bucket_chunk {
    uint32_t                  rule_ids[WEBR_BUCKET_CHUNK_CAP];
    uint32_t                  count;
    struct webr_bucket_chunk *next;
} webr_bucket_chunk_t;

typedef struct webr_bucket_head {
    webr_bucket_chunk_t *first;
    webr_bucket_chunk_t *last;
} webr_bucket_head_t;

struct webr_minstyle {
    webr_budget_t     *budget;
    webr_arena_t       arena;
    webr_style_rule_t *rules;
    uint32_t           rule_count;
    uint32_t           rule_cap;
    uint32_t           next_order;
    uint32_t           external_rule_count;
    webr_map_t         by_id;
    webr_map_t         by_class;
    webr_map_t         by_tag;
    webr_bucket_head_t universal;
};

/* ==========================================================================
 * ASCII & String Helpers
 * ========================================================================== */

static bool css_is_ws(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static unsigned char css_lower(unsigned char c) {
    if (c >= 'A' && c <= 'Z') {
        return (unsigned char)(c + ('a' - 'A'));
    }
    return c;
}

static bool css_ieq_n(const char *a, size_t a_len, const char *b, size_t b_len) {
    if (a_len != b_len) {
        return false;
    }
    for (size_t i = 0; i < a_len; i++) {
        if (css_lower((unsigned char)a[i]) != css_lower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static bool css_ieq(const char *a, size_t a_len, const char *b_cstr) {
    return css_ieq_n(a, a_len, b_cstr, strlen(b_cstr));
}

static bool css_is_ident_char(unsigned char c) {
    return isalnum(c) || c == '-' || c == '_' || c >= 0x80u;
}

static char *arena_strdup_lower(webr_arena_t *a, const char *s, size_t len) {
    char *dst = (char *)webr_arena_alloc_aligned(a, len + 1u, 1u);
    if (!dst) {
        return NULL;
    }
    for (size_t i = 0; i < len; i++) {
        dst[i] = (char)css_lower((unsigned char)s[i]);
    }
    dst[len] = '\0';
    return dst;
}

static void skip_ws_and_comments(const char *s, size_t len, size_t *pos) {
    size_t i = *pos;
    while (i < len) {
        if (css_is_ws((unsigned char)s[i])) {
            i++;
        } else if (i + 1u < len && s[i] == '/' && s[i + 1u] == '*') {
            i += 2u;
            while (i + 1u < len && !(s[i] == '*' && s[i + 1u] == '/')) {
                i++;
            }
            if (i + 1u < len) {
                i += 2u;
            } else {
                i = len;
            }
        } else {
            break;
        }
    }
    *pos = i;
}

/* Strip CSS comments into stack buffer `dst` (null-terminated) and trim outer ws */
static size_t css_strip_comments_and_trim(const char *src, size_t len,
                                          char *dst, size_t dst_cap) {
    if (dst_cap == 0) {
        return 0;
    }
    size_t out = 0;
    size_t i   = 0;
    while (i < len && out + 1u < dst_cap) {
        if (i + 1u < len && src[i] == '/' && src[i + 1u] == '*') {
            i += 2u;
            while (i + 1u < len && !(src[i] == '*' && src[i + 1u] == '/')) {
                i++;
            }
            if (i + 1u < len) {
                i += 2u;
            } else {
                break;
            }
            continue;
        }
        if (src[i] == '"' || src[i] == '\'') {
            char q = src[i];
            dst[out++] = src[i++];
            while (i < len && out + 1u < dst_cap) {
                if (src[i] == '\\' && i + 1u < len && out + 2u < dst_cap) {
                    dst[out++] = src[i++];
                    dst[out++] = src[i++];
                    continue;
                }
                char c = src[i++];
                dst[out++] = c;
                if (c == q) {
                    break;
                }
            }
            continue;
        }
        dst[out++] = src[i++];
    }

    size_t start = 0;
    while (start < out && css_is_ws((unsigned char)dst[start])) {
        start++;
    }
    while (out > start && css_is_ws((unsigned char)dst[out - 1u])) {
        out--;
    }

    size_t final_len = out - start;
    if (start > 0 && final_len > 0) {
        memmove(dst, dst + start, final_len);
    }
    dst[final_len] = '\0';
    return final_len;
}

/* ==========================================================================
 * 6-Property CSS Declaration Parser (shared by Stylesheets & Inline style="")
 * ========================================================================== */

static bool parse_css_prop_value(webr_prop_id_t prop, const char *val, size_t len,
                                 uint8_t *out_val) {
    if (len == 0) {
        return false;
    }

    if (css_ieq(val, len, "inherit")) {
        *out_val = WEBR_VAL_INHERIT;
        return true;
    }

    switch (prop) {
        case WEBR_PROP_DISPLAY:
            if (css_ieq(val, len, "none")) {
                *out_val = WEBR_DISPLAY_NONE;
                return true;
            }
            if (css_ieq(val, len, "contents")) {
                *out_val = WEBR_DISPLAY_CONTENTS;
                return true;
            }
            if (css_ieq(val, len, "inline") || css_ieq(val, len, "inline-block")
                || css_ieq(val, len, "inline-flex") || css_ieq(val, len, "inline-grid")
                || css_ieq(val, len, "inline-table") || css_ieq(val, len, "initial")
                || css_ieq(val, len, "unset"))
            {
                *out_val = WEBR_DISPLAY_INLINE;
                return true;
            }
            if (css_ieq(val, len, "block") || css_ieq(val, len, "flow-root")
                || css_ieq(val, len, "flex") || css_ieq(val, len, "grid")
                || css_ieq(val, len, "table") || css_ieq(val, len, "list-item")
                || css_ieq(val, len, "table-row") || css_ieq(val, len, "table-cell")
                || css_ieq(val, len, "table-row-group") || css_ieq(val, len, "table-header-group")
                || css_ieq(val, len, "table-footer-group") || css_ieq(val, len, "table-caption"))
            {
                *out_val = WEBR_DISPLAY_BLOCK;
                return true;
            }
            /* Reject obvious junk tokens containing spaces/punctuation other than - */
            for (size_t i = 0; i < len; i++) {
                unsigned char c = (unsigned char)val[i];
                if (!isalpha(c) && c != '-' && !css_is_ws(c)) {
                    return false;
                }
            }
            *out_val = WEBR_DISPLAY_OTHER;
            return true;

        case WEBR_PROP_VISIBILITY:
            if (css_ieq(val, len, "visible") || css_ieq(val, len, "initial")) {
                *out_val = WEBR_VIS_VISIBLE;
                return true;
            }
            if (css_ieq(val, len, "hidden")) {
                *out_val = WEBR_VIS_HIDDEN;
                return true;
            }
            if (css_ieq(val, len, "collapse")) {
                *out_val = WEBR_VIS_COLLAPSE;
                return true;
            }
            if (css_ieq(val, len, "unset")) {
                *out_val = WEBR_VAL_INHERIT;
                return true;
            }
            return false;

        case WEBR_PROP_OPACITY: {
            if (css_ieq(val, len, "initial") || css_ieq(val, len, "unset")) {
                *out_val = 0u;
                return true;
            }
            char num_buf[64];
            if (len >= sizeof(num_buf)) {
                return false;
            }
            memcpy(num_buf, val, len);
            num_buf[len] = '\0';
            char  *endp = NULL;
            double v    = strtod(num_buf, &endp);
            if (endp == num_buf || isnan(v)) {
                return false;
            }
            while (*endp && css_is_ws((unsigned char)*endp)) {
                endp++;
            }
            if (*endp == '%') {
                endp++;
                while (*endp && css_is_ws((unsigned char)*endp)) {
                    endp++;
                }
            }
            if (*endp != '\0') {
                return false;
            }
            *out_val = (v <= 0.0) ? 1u : 0u;
            return true;
        }

        case WEBR_PROP_POINTER_EVENTS:
            if (css_ieq(val, len, "none")) {
                *out_val = 1u;
                return true;
            }
            if (css_ieq(val, len, "unset")) {
                *out_val = WEBR_VAL_INHERIT;
                return true;
            }
            if (css_ieq(val, len, "auto") || css_ieq(val, len, "initial")
                || css_ieq(val, len, "all") || css_ieq(val, len, "visible")
                || css_ieq(val, len, "visiblepainted") || css_ieq(val, len, "visiblefill")
                || css_ieq(val, len, "visiblestroke") || css_ieq(val, len, "painted")
                || css_ieq(val, len, "fill") || css_ieq(val, len, "stroke")
                || css_ieq(val, len, "bounding-box"))
            {
                *out_val = 0u;
                return true;
            }
            return false;

        case WEBR_PROP_CONTENT_VISIBILITY:
            if (css_ieq(val, len, "hidden")) {
                *out_val = 1u;
                return true;
            }
            if (css_ieq(val, len, "visible") || css_ieq(val, len, "auto")
                || css_ieq(val, len, "initial") || css_ieq(val, len, "unset"))
            {
                *out_val = 0u;
                return true;
            }
            return false;

        case WEBR_PROP_CURSOR: {
            /* Handle fallback list such as `url(foo.png), pointer` */
            const char *last_tok = val;
            size_t      last_len = len;
            for (size_t i = len; i > 0; i--) {
                if (val[i - 1u] == ',') {
                    last_tok = val + i;
                    last_len = len - i;
                    break;
                }
            }
            while (last_len > 0 && css_is_ws((unsigned char)*last_tok)) {
                last_tok++;
                last_len--;
            }
            while (last_len > 0 && css_is_ws((unsigned char)last_tok[last_len - 1u])) {
                last_len--;
            }
            if (last_len == 0) {
                return false;
            }
            if (css_ieq(last_tok, last_len, "pointer")) {
                *out_val = 1u;
                return true;
            }
            if (css_ieq(last_tok, last_len, "unset") || css_ieq(last_tok, last_len, "inherit")) {
                *out_val = WEBR_VAL_INHERIT;
                return true;
            }
            *out_val = 0u;
            return true;
        }

        default:
            return false;
    }
}

static bool match_supported_prop(const char *name, size_t len, webr_prop_id_t *out_prop) {
    if (len == 7u && css_ieq_n(name, 7u, "display", 7u)) {
        *out_prop = WEBR_PROP_DISPLAY;
        return true;
    }
    if (len == 10u && css_ieq_n(name, 10u, "visibility", 10u)) {
        *out_prop = WEBR_PROP_VISIBILITY;
        return true;
    }
    if (len == 7u && css_ieq_n(name, 7u, "opacity", 7u)) {
        *out_prop = WEBR_PROP_OPACITY;
        return true;
    }
    if (len == 14u && css_ieq_n(name, 14u, "pointer-events", 14u)) {
        *out_prop = WEBR_PROP_POINTER_EVENTS;
        return true;
    }
    if (len == 18u && css_ieq_n(name, 18u, "content-visibility", 18u)) {
        *out_prop = WEBR_PROP_CONTENT_VISIBILITY;
        return true;
    }
    if (len == 6u && css_ieq_n(name, 6u, "cursor", 6u)) {
        *out_prop = WEBR_PROP_CURSOR;
        return true;
    }
    return false;
}

/* Parse a CSS declaration block (without outer braces) keeping ONLY the 6
 * tracked properties. */
static void parse_declarations(const char *src, size_t len, webr_decl_set_t *out) {
    memset(out, 0, sizeof(*out));

    size_t i = 0;
    while (i < len) {
        skip_ws_and_comments(src, len, &i);
        if (i >= len) {
            break;
        }
        if (src[i] == ';') {
            i++;
            continue;
        }

        /* Scan property name up to ':' or ';' */
        size_t name_start = i;
        while (i < len && src[i] != ':' && src[i] != ';') {
            if (src[i] == '/' && i + 1u < len && src[i + 1u] == '*') {
                skip_ws_and_comments(src, len, &i);
                continue;
            }
            i++;
        }
        size_t name_end = i;

        if (i >= len || src[i] == ';') {
            if (i < len) {
                i++;
            }
            continue;
        }

        /* Consume ':' */
        i++;

        /* Scan value up to top-level ';' (respecting quotes, comments, parens) */
        size_t val_start   = i;
        int    paren_depth = 0;
        while (i < len) {
            if (src[i] == '/' && i + 1u < len && src[i + 1u] == '*') {
                i += 2u;
                while (i + 1u < len && !(src[i] == '*' && src[i + 1u] == '/')) {
                    i++;
                }
                i = (i + 1u < len) ? (i + 2u) : len;
                continue;
            }
            if (src[i] == '"' || src[i] == '\'') {
                char q = src[i++];
                while (i < len) {
                    if (src[i] == '\\' && i + 1u < len) {
                        i += 2u;
                        continue;
                    }
                    if (src[i++] == q) {
                        break;
                    }
                }
                continue;
            }
            if (src[i] == '(') {
                paren_depth++;
            } else if (src[i] == ')' && paren_depth > 0) {
                paren_depth--;
            } else if (src[i] == ';' && paren_depth == 0) {
                break;
            }
            i++;
        }
        size_t val_end = i;
        if (i < len && src[i] == ';') {
            i++;
        }

        char   clean_name[64];
        size_t cn_len = css_strip_comments_and_trim(
            src + name_start, name_end - name_start, clean_name, sizeof(clean_name));

        webr_prop_id_t prop;
        if (!match_supported_prop(clean_name, cn_len, &prop)) {
            continue;
        }

        char   clean_val[256];
        size_t cv_len = css_strip_comments_and_trim(
            src + val_start, val_end - val_start, clean_val, sizeof(clean_val));
        if (cv_len == 0) {
            continue;
        }

        /* Check for trailing !important */
        bool is_important = false;
        if (cv_len >= 10u) {
            /* Match trailing "important" (9 chars), optional ws, '!' */
            if (css_ieq_n(clean_val + cv_len - 9u, 9u, "important", 9u)) {
                size_t bang = cv_len - 9u;
                while (bang > 0 && css_is_ws((unsigned char)clean_val[bang - 1u])) {
                    bang--;
                }
                if (bang > 0 && clean_val[bang - 1u] == '!') {
                    is_important = true;
                    cv_len       = bang - 1u;
                    while (cv_len > 0 && css_is_ws((unsigned char)clean_val[cv_len - 1u])) {
                        cv_len--;
                    }
                    clean_val[cv_len] = '\0';
                }
            }
        }

        uint8_t parsed = 0;
        if (!parse_css_prop_value(prop, clean_val, cv_len, &parsed)) {
            continue;
        }

        uint8_t bit = (uint8_t)(1u << (unsigned)prop);
        if ((out->important_mask & bit) != 0 && !is_important) {
            /* Earlier !important beats later normal declaration in same block */
            continue;
        }
        out->present_mask |= bit;
        out->values[prop]  = parsed;
        if (is_important) {
            out->important_mask |= bit;
        }
    }
}

/* ==========================================================================
 * Lightweight @media Query Evaluator (Virtual 1280x800 Viewport)
 * ========================================================================== */

static bool parse_media_length_px(const char *s, size_t len, double *out_px) {
    char buf[64];
    if (len == 0 || len >= sizeof(buf)) {
        return false;
    }
    memcpy(buf, s, len);
    buf[len] = '\0';

    char  *endp = NULL;
    double val  = strtod(buf, &endp);
    if (endp == buf || isnan(val)) {
        return false;
    }
    while (*endp && css_is_ws((unsigned char)*endp)) {
        endp++;
    }
    size_t ulen = strlen(endp);
    while (ulen > 0 && css_is_ws((unsigned char)endp[ulen - 1u])) {
        ulen--;
    }

    if (ulen == 0 || css_ieq(endp, ulen, "px")) {
        *out_px = val;
        return true;
    }
    if (css_ieq(endp, ulen, "em") || css_ieq(endp, ulen, "rem")) {
        *out_px = val * 16.0;
        return true;
    }
    if (css_ieq(endp, ulen, "vw")) {
        *out_px = val * (WEBR_VIEWPORT_WIDTH_PX / 100.0);
        return true;
    }
    if (css_ieq(endp, ulen, "vh")) {
        *out_px = val * (WEBR_VIEWPORT_HEIGHT_PX / 100.0);
        return true;
    }
    if (css_ieq(endp, ulen, "pt")) {
        *out_px = val * (4.0 / 3.0);
        return true;
    }
    if (css_ieq(endp, ulen, "in")) {
        *out_px = val * 96.0;
        return true;
    }
    if (css_ieq(endp, ulen, "cm")) {
        *out_px = val * (96.0 / 2.54);
        return true;
    }
    if (css_ieq(endp, ulen, "mm")) {
        *out_px = val * (96.0 / 25.4);
        return true;
    }
    return false;
}

static bool eval_media_feature(const char *feat, size_t len) {
    char clean[256];
    size_t clen = css_strip_comments_and_trim(feat, len, clean, sizeof(clean));
    if (clen == 0) {
        return true;
    }

    /* Colon form: (name: value) */
    const char *colon = (const char *)memchr(clean, ':', clen);
    if (colon) {
        const char *k    = clean;
        size_t      klen = (size_t)(colon - clean);
        while (klen > 0 && css_is_ws((unsigned char)k[klen - 1u])) {
            klen--;
        }
        const char *v    = colon + 1;
        size_t      vlen = clen - (size_t)(v - clean);
        while (vlen > 0 && css_is_ws((unsigned char)*v)) {
            v++;
            vlen--;
        }

        double px = 0.0;
        if (css_ieq(k, klen, "min-width")) {
            return parse_media_length_px(v, vlen, &px) ? (WEBR_VIEWPORT_WIDTH_PX >= px) : false;
        }
        if (css_ieq(k, klen, "max-width")) {
            return parse_media_length_px(v, vlen, &px) ? (WEBR_VIEWPORT_WIDTH_PX <= px) : false;
        }
        if (css_ieq(k, klen, "width")) {
            return parse_media_length_px(v, vlen, &px) ? (WEBR_VIEWPORT_WIDTH_PX == px) : false;
        }
        if (css_ieq(k, klen, "min-height")) {
            return parse_media_length_px(v, vlen, &px) ? (WEBR_VIEWPORT_HEIGHT_PX >= px) : false;
        }
        if (css_ieq(k, klen, "max-height")) {
            return parse_media_length_px(v, vlen, &px) ? (WEBR_VIEWPORT_HEIGHT_PX <= px) : false;
        }
        if (css_ieq(k, klen, "height")) {
            return parse_media_length_px(v, vlen, &px) ? (WEBR_VIEWPORT_HEIGHT_PX == px) : false;
        }
        if (css_ieq(k, klen, "orientation")) {
            return css_ieq(v, vlen, "landscape");
        }
        if (css_ieq(k, klen, "prefers-color-scheme")) {
            return css_ieq(v, vlen, "light");
        }
        if (css_ieq(k, klen, "prefers-reduced-motion")) {
            return css_ieq(v, vlen, "reduce");
        }
        if (css_ieq(k, klen, "pointer") || css_ieq(k, klen, "any-pointer")) {
            return css_ieq(v, vlen, "fine");
        }
        if (css_ieq(k, klen, "hover") || css_ieq(k, klen, "any-hover")) {
            return css_ieq(v, vlen, "hover");
        }
        if (css_ieq(k, klen, "display-mode")) {
            return css_ieq(v, vlen, "browser");
        }
        return true;
    }

    /* Media Queries Level 4 range form: e.g. (width >= 1024px) or (width < 768px) */
    const char *op_pos = NULL;
    size_t      op_len = 0;
    for (size_t i = 0; i < clen; i++) {
        if (clean[i] == '<' || clean[i] == '>' || clean[i] == '=') {
            op_pos = clean + i;
            op_len = (i + 1u < clen && clean[i + 1u] == '=') ? 2u : 1u;
            break;
        }
    }
    if (op_pos) {
        const char *lhs  = clean;
        size_t      llen = (size_t)(op_pos - clean);
        while (llen > 0 && css_is_ws((unsigned char)lhs[llen - 1u])) {
            llen--;
        }
        const char *rhs  = op_pos + op_len;
        size_t      rlen = clen - (size_t)(rhs - clean);
        while (rlen > 0 && css_is_ws((unsigned char)*rhs)) {
            rhs++;
            rlen--;
        }

        double dim = 0.0;
        double val = 0.0;
        bool   dim_on_left = false;

        if (css_ieq(lhs, llen, "width") && parse_media_length_px(rhs, rlen, &val)) {
            dim = WEBR_VIEWPORT_WIDTH_PX;
            dim_on_left = true;
        } else if (css_ieq(lhs, llen, "height") && parse_media_length_px(rhs, rlen, &val)) {
            dim = WEBR_VIEWPORT_HEIGHT_PX;
            dim_on_left = true;
        } else if (css_ieq(rhs, rlen, "width") && parse_media_length_px(lhs, llen, &val)) {
            dim = WEBR_VIEWPORT_WIDTH_PX;
            dim_on_left = false;
        } else if (css_ieq(rhs, rlen, "height") && parse_media_length_px(lhs, llen, &val)) {
            dim = WEBR_VIEWPORT_HEIGHT_PX;
            dim_on_left = false;
        } else {
            return true;
        }

        double a = dim_on_left ? dim : val;
        double b = dim_on_left ? val : dim;
        if (op_len == 2u && op_pos[0] == '>' && op_pos[1] == '=') {
            return a >= b;
        }
        if (op_len == 2u && op_pos[0] == '<' && op_pos[1] == '=') {
            return a <= b;
        }
        if (op_len == 1u && op_pos[0] == '>') {
            return a > b;
        }
        if (op_len == 1u && op_pos[0] == '<') {
            return a < b;
        }
        return a == b;
    }

    return true;
}

static bool eval_single_media_query(const char *q, size_t len) {
    size_t i = 0;
    skip_ws_and_comments(q, len, &i);
    if (i >= len) {
        return true;
    }

    bool negate = false;
    bool result = true;

    /* Check leading "not" or "only" */
    if (i + 3u < len && css_ieq_n(q + i, 3u, "not", 3u) && css_is_ws((unsigned char)q[i + 3u])) {
        negate = true;
        i += 3u;
        skip_ws_and_comments(q, len, &i);
    } else if (i + 4u < len && css_ieq_n(q + i, 4u, "only", 4u)
               && css_is_ws((unsigned char)q[i + 4u]))
    {
        i += 4u;
        skip_ws_and_comments(q, len, &i);
    }

    while (i < len) {
        skip_ws_and_comments(q, len, &i);
        if (i >= len) {
            break;
        }
        if (q[i] == '(') {
            size_t start = ++i;
            int    depth = 1;
            while (i < len && depth > 0) {
                if (q[i] == '(') {
                    depth++;
                } else if (q[i] == ')') {
                    depth--;
                    if (depth == 0) {
                        break;
                    }
                }
                i++;
            }
            if (!eval_media_feature(q + start, i - start)) {
                result = false;
            }
            if (i < len && q[i] == ')') {
                i++;
            }
        } else {
            size_t tstart = i;
            while (i < len && !css_is_ws((unsigned char)q[i]) && q[i] != '(') {
                i++;
            }
            size_t tlen = i - tstart;
            if (css_ieq(q + tstart, tlen, "and")) {
                continue;
            }
            if (css_ieq(q + tstart, tlen, "all") || css_ieq(q + tstart, tlen, "screen")) {
                /* matches */
            } else if (css_ieq(q + tstart, tlen, "print") || css_ieq(q + tstart, tlen, "speech")
                       || css_ieq(q + tstart, tlen, "aural") || css_ieq(q + tstart, tlen, "braille")
                       || css_ieq(q + tstart, tlen, "tty") || css_ieq(q + tstart, tlen, "tv")
                       || css_ieq(q + tstart, tlen, "handheld")
                       || css_ieq(q + tstart, tlen, "projection"))
            {
                result = false;
            }
        }
    }

    return negate ? !result : result;
}

static bool eval_media_query_list(const char *prelude, size_t len) {
    size_t i = 0;
    skip_ws_and_comments(prelude, len, &i);
    if (i >= len) {
        return true;
    }

    size_t start = 0;
    int    depth = 0;
    for (size_t p = 0; p <= len; p++) {
        if (p < len) {
            if (prelude[p] == '(') {
                depth++;
                continue;
            }
            if (prelude[p] == ')' && depth > 0) {
                depth--;
                continue;
            }
            if (prelude[p] != ',' || depth != 0) {
                continue;
            }
        }
        if (eval_single_media_query(prelude + start, p - start)) {
            return true;
        }
        start = p + 1u;
    }
    return false;
}

/* ==========================================================================
 * Pure C11 Selector Parser (for Min-Style Rule Matching)
 * ========================================================================== */

static uint32_t spec_pack(uint32_t a, uint32_t b, uint32_t c) {
    if (a > 255u) a = 255u;
    if (b > 255u) b = 255u;
    if (c > 255u) c = 255u;
    return (a << 16) | (b << 8) | c;
}

static void spec_unpack(uint32_t s, uint32_t *a, uint32_t *b, uint32_t *c) {
    *a = (s >> 16) & 0xFFu;
    *b = (s >> 8) & 0xFFu;
    *c = s & 0xFFu;
}

static bool parse_nth_expr(const char *s, size_t len, int32_t *out_a, int32_t *out_b) {
    char buf[64];
    size_t n = 0;
    for (size_t i = 0; i < len && n + 1u < sizeof(buf); i++) {
        if (!css_is_ws((unsigned char)s[i])) {
            buf[n++] = (char)css_lower((unsigned char)s[i]);
        }
    }
    buf[n] = '\0';
    if (n == 0) {
        return false;
    }
    if (strcmp(buf, "odd") == 0) {
        *out_a = 2;
        *out_b = 1;
        return true;
    }
    if (strcmp(buf, "even") == 0) {
        *out_a = 2;
        *out_b = 0;
        return true;
    }

    const char *n_pos = strchr(buf, 'n');
    if (!n_pos) {
        char *endp = NULL;
        long  v    = strtol(buf, &endp, 10);
        if (endp == buf || *endp != '\0') {
            return false;
        }
        *out_a = 0;
        *out_b = (int32_t)v;
        return true;
    }

    /* Parse A before 'n' */
    if (n_pos == buf || (n_pos == buf + 1 && buf[0] == '+')) {
        *out_a = 1;
    } else if (n_pos == buf + 1 && buf[0] == '-') {
        *out_a = -1;
    } else {
        char *endp = NULL;
        long  va   = strtol(buf, &endp, 10);
        if (endp != n_pos) {
            return false;
        }
        *out_a = (int32_t)va;
    }

    /* Parse B after 'n' */
    if (n_pos[1] == '\0') {
        *out_b = 0;
        return true;
    }
    char *endp = NULL;
    long  vb   = strtol(n_pos + 1, &endp, 10);
    if (endp == n_pos + 1 || *endp != '\0') {
        return false;
    }
    *out_b = (int32_t)vb;
    return true;
}

static webr_sel_list_t *parse_selector_list(webr_arena_t *arena,
                                            const char *src, size_t len,
                                            uint32_t depth);

static webr_sel_chain_t *parse_complex_selector(webr_arena_t *arena,
                                                const char *src, size_t len,
                                                uint32_t depth) {
    if (depth > WEBR_SEL_MAX_DEPTH) {
        return NULL;
    }

    size_t i = 0;
    skip_ws_and_comments(src, len, &i);
    if (i >= len) {
        return NULL;
    }

    /* Temporary array of compound selectors on stack (typical <= 16) */
    webr_compound_sel_t tmp_parts[32];
    uint16_t            part_count = 0;
    uint32_t            spec_a     = 0;
    uint32_t            spec_b     = 0;
    uint32_t            spec_c     = 0;
    webr_comb_t         pending_comb = WEBR_COMB_NONE;

    while (i < len) {
        if (part_count >= 32u) {
            return NULL;
        }

        webr_simple_sel_t *head = NULL;
        webr_simple_sel_t *tail = NULL;
        bool               got_simple = false;

        /* Optional type selector or universal '*' at start of compound */
        if (src[i] == '*') {
            i++;
            got_simple = true;
        } else if (css_is_ident_char((unsigned char)src[i])
                   && !isdigit((unsigned char)src[i]))
        {
            size_t tstart = i;
            while (i < len && css_is_ident_char((unsigned char)src[i])) {
                i++;
            }
            /* Skip optional namespace prefix like svg|rect */
            if (i < len && src[i] == '|') {
                i++;
                if (i < len && src[i] == '*') {
                    i++;
                    got_simple = true;
                    goto after_tag;
                }
                tstart = i;
                while (i < len && css_is_ident_char((unsigned char)src[i])) {
                    i++;
                }
            }
            size_t tlen = i - tstart;
            if (tlen == 0) {
                return NULL;
            }
            webr_simple_sel_t *s = (webr_simple_sel_t *)webr_arena_calloc(
                arena, 1u, sizeof(webr_simple_sel_t));
            if (!s) {
                return NULL;
            }
            s->kind     = WEBR_SIMPLE_TAG;
            s->name     = arena_strdup_lower(arena, src + tstart, tlen);
            s->name_len = tlen;
            if (!s->name) {
                return NULL;
            }
            head = tail = s;
            spec_c++;
            got_simple = true;
        }

    after_tag:
        /* Zero or more #id, .class, [attr...], :pseudo */
        while (i < len) {
            char ch = src[i];
            if (ch == '#' || ch == '.') {
                i++;
                size_t nstart = i;
                while (i < len) {
                    if (src[i] == '\\' && i + 1u < len) {
                        i += 2u;
                        continue;
                    }
                    if (!css_is_ident_char((unsigned char)src[i])) {
                        break;
                    }
                    i++;
                }
                if (i == nstart) {
                    return NULL;
                }
                /* Unescape simple CSS backslash escapes (e.g. Tailwind `sm\:hidden`) */
                size_t raw_len = i - nstart;
                char  *buf     = (char *)webr_arena_alloc_aligned(arena, raw_len + 1u, 1u);
                if (!buf) {
                    return NULL;
                }
                size_t out_l = 0;
                for (size_t k = nstart; k < i; k++) {
                    if (src[k] == '\\' && k + 1u < i) {
                        k++;
                    }
                    buf[out_l++] = src[k];
                }
                buf[out_l] = '\0';

                webr_simple_sel_t *s = (webr_simple_sel_t *)webr_arena_calloc(
                    arena, 1u, sizeof(webr_simple_sel_t));
                if (!s) {
                    return NULL;
                }
                s->kind     = (ch == '#') ? WEBR_SIMPLE_ID : WEBR_SIMPLE_CLASS;
                s->name     = buf;
                s->name_len = out_l;
                if (tail) {
                    tail->next = s;
                } else {
                    head = s;
                }
                tail = s;
                if (ch == '#') {
                    spec_a++;
                } else {
                    spec_b++;
                }
                got_simple = true;
            } else if (ch == '[') {
                i++;
                skip_ws_and_comments(src, len, &i);
                size_t astart = i;
                while (i < len && css_is_ident_char((unsigned char)src[i])) {
                    i++;
                }
                size_t alen = i - astart;
                if (alen == 0) {
                    return NULL;
                }
                char *aname = arena_strdup_lower(arena, src + astart, alen);
                if (!aname) {
                    return NULL;
                }

                skip_ws_and_comments(src, len, &i);

                webr_attr_op_t op    = WEBR_ATTR_EXISTS;
                const char    *vptr  = NULL;
                size_t         vlen  = 0;
                bool           ci    = false;

                if (i < len && src[i] != ']') {
                    if (src[i] == '=') {
                        op = WEBR_ATTR_EQ;
                        i++;
                    } else if (i + 1u < len && src[i + 1u] == '=') {
                        if (src[i] == '~')      op = WEBR_ATTR_WORD;
                        else if (src[i] == '|') op = WEBR_ATTR_DASH;
                        else if (src[i] == '^') op = WEBR_ATTR_PREFIX;
                        else if (src[i] == '$') op = WEBR_ATTR_SUFFIX;
                        else if (src[i] == '*') op = WEBR_ATTR_SUBSTR;
                        else return NULL;
                        i += 2u;
                    } else {
                        return NULL;
                    }

                    skip_ws_and_comments(src, len, &i);
                    if (i >= len) {
                        return NULL;
                    }

                    if (src[i] == '"' || src[i] == '\'') {
                        char   q      = src[i++];
                        size_t vstart = i;
                        while (i < len && src[i] != q) {
                            if (src[i] == '\\' && i + 1u < len) {
                                i += 2u;
                                continue;
                            }
                            i++;
                        }
                        if (i >= len) {
                            return NULL;
                        }
                        char *vcopy = (char *)webr_arena_alloc_aligned(
                            arena, (i - vstart) + 1u, 1u);
                        if (!vcopy) {
                            return NULL;
                        }
                        size_t vl = 0;
                        for (size_t k = vstart; k < i; k++) {
                            if (src[k] == '\\' && k + 1u < i) {
                                k++;
                            }
                            vcopy[vl++] = src[k];
                        }
                        vcopy[vl] = '\0';
                        vptr      = vcopy;
                        vlen      = vl;
                        i++; /* closing quote */
                    } else {
                        size_t vstart = i;
                        while (i < len && !css_is_ws((unsigned char)src[i]) && src[i] != ']') {
                            i++;
                        }
                        vlen = i - vstart;
                        char *vcopy = webr_arena_strndup(arena, src + vstart, vlen);
                        if (!vcopy) {
                            return NULL;
                        }
                        vptr = vcopy;
                    }

                    skip_ws_and_comments(src, len, &i);
                    if (i < len && (src[i] == 'i' || src[i] == 'I')) {
                        ci = true;
                        i++;
                        skip_ws_and_comments(src, len, &i);
                    } else if (i < len && (src[i] == 's' || src[i] == 'S')) {
                        ci = false;
                        i++;
                        skip_ws_and_comments(src, len, &i);
                    }
                }

                if (i >= len || src[i] != ']') {
                    return NULL;
                }
                i++; /* ']' */

                webr_simple_sel_t *s = (webr_simple_sel_t *)webr_arena_calloc(
                    arena, 1u, sizeof(webr_simple_sel_t));
                if (!s) {
                    return NULL;
                }
                s->kind      = WEBR_SIMPLE_ATTR;
                s->name      = aname;
                s->name_len  = alen;
                s->value     = vptr;
                s->value_len = vlen;
                s->attr_op   = op;
                s->attr_ci   = ci;
                if (tail) {
                    tail->next = s;
                } else {
                    head = s;
                }
                tail = s;
                spec_b++;
                got_simple = true;
            } else if (ch == ':') {
                bool is_double_colon = (i + 1u < len && src[i + 1u] == ':');
                i += is_double_colon ? 2u : 1u;

                size_t pstart = i;
                while (i < len && css_is_ident_char((unsigned char)src[i])) {
                    i++;
                }
                size_t plen = i - pstart;
                if (plen == 0) {
                    return NULL;
                }
                const char *pname = src + pstart;

                /* Optional functional argument (...) */
                const char *arg_ptr = NULL;
                size_t      arg_len = 0;
                if (i < len && src[i] == '(') {
                    i++;
                    size_t astart = i;
                    int    pdepth = 1;
                    while (i < len && pdepth > 0) {
                        if (src[i] == '"' || src[i] == '\'') {
                            char q = src[i++];
                            while (i < len && src[i] != q) {
                                if (src[i] == '\\' && i + 1u < len) {
                                    i++;
                                }
                                i++;
                            }
                        } else if (src[i] == '(') {
                            pdepth++;
                        } else if (src[i] == ')') {
                            pdepth--;
                            if (pdepth == 0) {
                                break;
                            }
                        }
                        i++;
                    }
                    if (pdepth != 0) {
                        return NULL;
                    }
                    arg_ptr = src + astart;
                    arg_len = i - astart;
                    i++; /* ')' */
                }

                /* Pseudo-elements (::before, ::after, :before, :after, etc.) never
                 * apply visibility properties to the host element itself. */
                if (is_double_colon
                    || css_ieq(pname, plen, "before")
                    || css_ieq(pname, plen, "after")
                    || css_ieq(pname, plen, "first-line")
                    || css_ieq(pname, plen, "first-letter"))
                {
                    return NULL;
                }

                webr_simple_sel_t *s = (webr_simple_sel_t *)webr_arena_calloc(
                    arena, 1u, sizeof(webr_simple_sel_t));
                if (!s) {
                    return NULL;
                }
                s->kind = WEBR_SIMPLE_PSEUDO;

                if (css_ieq(pname, plen, "first-child")) {
                    s->pseudo = WEBR_PSEUDO_FIRST_CHILD;
                    spec_b++;
                } else if (css_ieq(pname, plen, "last-child")) {
                    s->pseudo = WEBR_PSEUDO_LAST_CHILD;
                    spec_b++;
                } else if (css_ieq(pname, plen, "only-child")) {
                    s->pseudo = WEBR_PSEUDO_ONLY_CHILD;
                    spec_b++;
                } else if (css_ieq(pname, plen, "first-of-type")) {
                    s->pseudo = WEBR_PSEUDO_FIRST_OF_TYPE;
                    spec_b++;
                } else if (css_ieq(pname, plen, "last-of-type")) {
                    s->pseudo = WEBR_PSEUDO_LAST_OF_TYPE;
                    spec_b++;
                } else if (css_ieq(pname, plen, "nth-child") && arg_ptr) {
                    if (!parse_nth_expr(arg_ptr, arg_len, &s->nth_a, &s->nth_b)) {
                        return NULL;
                    }
                    s->pseudo = WEBR_PSEUDO_NTH_CHILD;
                    spec_b++;
                } else if (css_ieq(pname, plen, "checked")) {
                    s->pseudo = WEBR_PSEUDO_CHECKED;
                    spec_b++;
                } else if (css_ieq(pname, plen, "disabled")) {
                    s->pseudo = WEBR_PSEUDO_DISABLED;
                    spec_b++;
                } else if (css_ieq(pname, plen, "enabled")) {
                    s->pseudo = WEBR_PSEUDO_ENABLED;
                    spec_b++;
                } else if (css_ieq(pname, plen, "empty")) {
                    s->pseudo = WEBR_PSEUDO_EMPTY;
                    spec_b++;
                } else if (css_ieq(pname, plen, "hidden")) {
                    s->pseudo = WEBR_PSEUDO_HIDDEN;
                    spec_b++;
                } else if (css_ieq(pname, plen, "root")) {
                    s->pseudo = WEBR_PSEUDO_ROOT;
                    spec_b++;
                } else if (css_ieq(pname, plen, "focus") || css_ieq(pname, plen, "focus-visible")) {
                    s->pseudo = WEBR_PSEUDO_FOCUS;
                    spec_b++;
                } else if (css_ieq(pname, plen, "link") || css_ieq(pname, plen, "any-link")) {
                    s->pseudo = WEBR_PSEUDO_LINK;
                    spec_b++;
                } else if ((css_ieq(pname, plen, "not") || css_ieq(pname, plen, "is")
                            || css_ieq(pname, plen, "where")) && arg_ptr)
                {
                    s->sub_list = parse_selector_list(arena, arg_ptr, arg_len, depth + 1u);
                    if (!s->sub_list) {
                        return NULL;
                    }
                    uint32_t max_sub_spec = 0;
                    for (webr_sel_list_t *sl = s->sub_list; sl != NULL; sl = sl->next) {
                        if (sl->chain->specificity > max_sub_spec) {
                            max_sub_spec = sl->chain->specificity;
                        }
                    }
                    if (css_ieq(pname, plen, "not")) {
                        s->pseudo = WEBR_PSEUDO_NOT;
                        uint32_t sa, sb, sc;
                        spec_unpack(max_sub_spec, &sa, &sb, &sc);
                        spec_a += sa;
                        spec_b += sb;
                        spec_c += sc;
                    } else if (css_ieq(pname, plen, "is")) {
                        s->pseudo = WEBR_PSEUDO_IS;
                        uint32_t sa, sb, sc;
                        spec_unpack(max_sub_spec, &sa, &sb, &sc);
                        spec_a += sa;
                        spec_b += sb;
                        spec_c += sc;
                    } else {
                        s->pseudo = WEBR_PSEUDO_WHERE;
                        /* :where() always contributes 0 specificity */
                    }
                } else {
                    /* Dynamic or unsupported pseudo-classes (:hover, :active, :visited...) */
                    s->pseudo = WEBR_PSEUDO_NEVER_MATCH;
                    spec_b++;
                }

                if (tail) {
                    tail->next = s;
                } else {
                    head = s;
                }
                tail = s;
                got_simple = true;
            } else {
                break;
            }
        }

        if (!got_simple) {
            return NULL;
        }

        tmp_parts[part_count].first        = head;
        tmp_parts[part_count].comb_to_prev = pending_comb;
        part_count++;

        /* Scan combinator or end of selector */
        size_t before_ws = i;
        skip_ws_and_comments(src, len, &i);
        if (i >= len) {
            break;
        }

        if (src[i] == '>') {
            pending_comb = WEBR_COMB_CHILD;
            i++;
            skip_ws_and_comments(src, len, &i);
        } else if (src[i] == '+') {
            pending_comb = WEBR_COMB_ADJ_SIBLING;
            i++;
            skip_ws_and_comments(src, len, &i);
        } else if (src[i] == '~') {
            pending_comb = WEBR_COMB_GEN_SIBLING;
            i++;
            skip_ws_and_comments(src, len, &i);
        } else if (i > before_ws) {
            pending_comb = WEBR_COMB_DESCENDANT;
        } else {
            return NULL;
        }

        if (i >= len) {
            /* Trailing dangling combinator is invalid */
            return NULL;
        }
    }

    if (part_count == 0) {
        return NULL;
    }

    webr_sel_chain_t *chain = (webr_sel_chain_t *)webr_arena_alloc(
        arena, sizeof(webr_sel_chain_t));
    if (!chain) {
        return NULL;
    }
    chain->parts = (webr_compound_sel_t *)webr_arena_alloc(
        arena, (size_t)part_count * sizeof(webr_compound_sel_t));
    if (!chain->parts) {
        return NULL;
    }
    memcpy(chain->parts, tmp_parts, (size_t)part_count * sizeof(webr_compound_sel_t));
    chain->count       = part_count;
    chain->specificity = spec_pack(spec_a, spec_b, spec_c);
    return chain;
}

static webr_sel_list_t *parse_selector_list(webr_arena_t *arena,
                                            const char *src, size_t len,
                                            uint32_t depth) {
    webr_sel_list_t *head = NULL;
    webr_sel_list_t *tail = NULL;

    size_t start   = 0;
    int    pdepth  = 0;
    int    bdepth  = 0;

    for (size_t i = 0; i <= len; i++) {
        if (i < len) {
            if (src[i] == '/' && i + 1u < len && src[i + 1u] == '*') {
                i += 2u;
                while (i + 1u < len && !(src[i] == '*' && src[i + 1u] == '/')) {
                    i++;
                }
                if (i + 1u < len) {
                    i++;
                }
                continue;
            }
            if (src[i] == '"' || src[i] == '\'') {
                char q = src[i++];
                while (i < len && src[i] != q) {
                    if (src[i] == '\\' && i + 1u < len) {
                        i++;
                    }
                    i++;
                }
                continue;
            }
            if (src[i] == '(') {
                pdepth++;
                continue;
            }
            if (src[i] == ')' && pdepth > 0) {
                pdepth--;
                continue;
            }
            if (src[i] == '[') {
                bdepth++;
                continue;
            }
            if (src[i] == ']' && bdepth > 0) {
                bdepth--;
                continue;
            }
            if (src[i] != ',' || pdepth != 0 || bdepth != 0) {
                continue;
            }
        }

        webr_sel_chain_t *ch = parse_complex_selector(arena, src + start, i - start, depth);
        if (ch) {
            webr_sel_list_t *node = (webr_sel_list_t *)webr_arena_alloc(
                arena, sizeof(webr_sel_list_t));
            if (!node) {
                return head;
            }
            node->chain = ch;
            node->next  = NULL;
            if (tail) {
                tail->next = node;
            } else {
                head = node;
            }
            tail = node;
        }
        start = i + 1u;
    }

    return head;
}

/* ==========================================================================
 * Inverted Rule Bucketing & Stylesheet Ingestion
 * ========================================================================== */

static bool bucket_append_rule(webr_minstyle_t *ms, webr_bucket_head_t *head, uint32_t rule_id) {
    if (!head->last || head->last->count >= WEBR_BUCKET_CHUNK_CAP) {
        webr_bucket_chunk_t *chk = (webr_bucket_chunk_t *)webr_arena_calloc(
            &ms->arena, 1u, sizeof(webr_bucket_chunk_t));
        if (!chk) {
            return false;
        }
        if (head->last) {
            head->last->next = chk;
        } else {
            head->first = chk;
        }
        head->last = chk;
    }
    head->last->rule_ids[head->last->count++] = rule_id;
    return true;
}

static bool map_bucket_append(webr_minstyle_t *ms, webr_map_t *map,
                              const char *key, size_t key_len, uint32_t rule_id) {
    void               *existing = NULL;
    webr_bucket_head_t *head     = NULL;
    if (webr_map_get(map, key, key_len, &existing) && existing) {
        head = (webr_bucket_head_t *)existing;
    } else {
        head = (webr_bucket_head_t *)webr_arena_calloc(&ms->arena, 1u, sizeof(webr_bucket_head_t));
        if (!head) {
            return false;
        }
        if (!webr_map_set(map, key, key_len, head, NULL)) {
            return false;
        }
    }
    return bucket_append_rule(ms, head, rule_id);
}

static webr_status_t add_parsed_rule(webr_minstyle_t *ms, webr_sel_chain_t *chain,
                                     const webr_decl_set_t *decls, bool is_doc_style) {
    if (ms->rule_count >= WEBR_STYLE_MAX_RULES) {
        return WEBR_OK; /* enforce rule cap gracefully */
    }

    if (ms->rule_count == ms->rule_cap) {
        uint32_t new_cap = (ms->rule_cap == 0) ? 64u : ms->rule_cap * 2u;
        if (new_cap > WEBR_STYLE_MAX_RULES) {
            new_cap = WEBR_STYLE_MAX_RULES;
        }
        size_t old_sz = (size_t)ms->rule_cap * sizeof(webr_style_rule_t);
        size_t new_sz = (size_t)new_cap * sizeof(webr_style_rule_t);
        webr_style_rule_t *next = (webr_style_rule_t *)webr_budget_realloc(
            ms->budget, ms->rules, old_sz, new_sz);
        if (!next) {
            return (ms->budget && ms->budget->limit_bytes > 0)
                 ? WEBR_ERR_RESOURCE_LIMIT : WEBR_ERR_OOM;
        }
        ms->rules    = next;
        ms->rule_cap = new_cap;
    }

    uint32_t           rid = ms->rule_count++;
    webr_style_rule_t *r   = &ms->rules[rid];
    r->selector            = chain;
    r->decls               = *decls;
    r->specificity         = chain->specificity;
    r->order               = ms->next_order++;
    r->is_doc_style        = is_doc_style ? 1u : 0u;
    r->inactive            = 0u;
    if (!is_doc_style) {
        ms->external_rule_count++;
    }

    /* Bucket by rightmost compound selector: #id > .class > tag > universal */
    const webr_compound_sel_t *rightmost = &chain->parts[chain->count - 1u];
    const webr_simple_sel_t   *id_sel    = NULL;
    const webr_simple_sel_t   *cls_sel   = NULL;
    const webr_simple_sel_t   *tag_sel   = NULL;

    for (const webr_simple_sel_t *s = rightmost->first; s != NULL; s = s->next) {
        if (s->kind == WEBR_SIMPLE_ID && !id_sel) {
            id_sel = s;
        } else if (s->kind == WEBR_SIMPLE_CLASS && !cls_sel) {
            cls_sel = s;
        } else if (s->kind == WEBR_SIMPLE_TAG && !tag_sel) {
            tag_sel = s;
        }
    }

    bool ok = false;
    if (id_sel) {
        ok = map_bucket_append(ms, &ms->by_id, id_sel->name, id_sel->name_len, rid);
    } else if (cls_sel) {
        ok = map_bucket_append(ms, &ms->by_class, cls_sel->name, cls_sel->name_len, rid);
    } else if (tag_sel) {
        ok = map_bucket_append(ms, &ms->by_tag, tag_sel->name, tag_sel->name_len, rid);
    } else {
        ok = bucket_append_rule(ms, &ms->universal, rid);
    }

    if (!ok) {
        return (ms->budget && ms->budget->limit_bytes > 0)
             ? WEBR_ERR_RESOURCE_LIMIT : WEBR_ERR_OOM;
    }
    return WEBR_OK;
}

/* Scan from an opening '{' at `src[*pos]` to its matching '}' */
static size_t find_matching_brace(const char *src, size_t len, size_t open_pos) {
    size_t i     = open_pos + 1u;
    int    depth = 1;
    while (i < len && depth > 0) {
        if (src[i] == '/' && i + 1u < len && src[i + 1u] == '*') {
            i += 2u;
            while (i + 1u < len && !(src[i] == '*' && src[i + 1u] == '/')) {
                i++;
            }
            i = (i + 1u < len) ? (i + 2u) : len;
            continue;
        }
        if (src[i] == '"' || src[i] == '\'') {
            char q = src[i++];
            while (i < len) {
                if (src[i] == '\\' && i + 1u < len) {
                    i += 2u;
                    continue;
                }
                if (src[i++] == q) {
                    break;
                }
            }
            continue;
        }
        if (src[i] == '{') {
            depth++;
        } else if (src[i] == '}') {
            depth--;
            if (depth == 0) {
                return i;
            }
        }
        i++;
    }
    return len;
}

static webr_status_t parse_css_block_list(webr_minstyle_t *ms, const char *css, size_t len,
                                          bool is_doc_style, uint32_t nest_depth) {
    if (nest_depth > WEBR_CSS_MAX_NEST_DEPTH) {
        return WEBR_OK;
    }

    size_t i = 0;
    while (i < len && ms->rule_count < WEBR_STYLE_MAX_RULES) {
        skip_ws_and_comments(css, len, &i);
        if (i >= len) {
            break;
        }

        if (css[i] == '}') {
            i++;
            continue;
        }

        /* At-rules (@media, @supports, @layer, @font-face, @keyframes, @import, ...) */
        if (css[i] == '@') {
            i++;
            size_t kw_start = i;
            while (i < len && css_is_ident_char((unsigned char)css[i])) {
                i++;
            }
            const char *kw     = css + kw_start;
            size_t      kw_len = i - kw_start;

            size_t prelude_start = i;
            while (i < len && css[i] != '{' && css[i] != ';') {
                if (css[i] == '/' && i + 1u < len && css[i + 1u] == '*') {
                    i += 2u;
                    while (i + 1u < len && !(css[i] == '*' && css[i + 1u] == '/')) {
                        i++;
                    }
                    i = (i + 1u < len) ? (i + 2u) : len;
                    continue;
                }
                if (css[i] == '"' || css[i] == '\'') {
                    char q = css[i++];
                    while (i < len) {
                        if (css[i] == '\\' && i + 1u < len) {
                            i += 2u;
                            continue;
                        }
                        if (css[i++] == q) {
                            break;
                        }
                    }
                    continue;
                }
                i++;
            }
            size_t prelude_end = i;

            if (i >= len) {
                break;
            }
            if (css[i] == ';') {
                i++; /* statement at-rule (@charset, @import, @namespace, ...) */
                continue;
            }

            /* Block at-rule `{ ... }` */
            size_t body_start = i + 1u;
            size_t close_pos  = find_matching_brace(css, len, i);
            i = (close_pos < len) ? (close_pos + 1u) : len;

            bool descend = false;
            if (css_ieq(kw, kw_len, "media")) {
                descend = eval_media_query_list(css + prelude_start, prelude_end - prelude_start);
            } else if (css_ieq(kw, kw_len, "supports") || css_ieq(kw, kw_len, "layer")
                       || css_ieq(kw, kw_len, "scope") || css_ieq(kw, kw_len, "container"))
            {
                descend = true;
            } else {
                /* Skip @font-face, @keyframes, @-webkit-keyframes, @page, @property, etc. */
                descend = false;
            }

            if (descend && close_pos > body_start) {
                webr_status_t st = parse_css_block_list(
                    ms, css + body_start, close_pos - body_start, is_doc_style, nest_depth + 1u);
                if (st != WEBR_OK) {
                    return st;
                }
            }
            continue;
        }

        /* Qualified style rule: <selector-list> { <declarations> } */
        size_t sel_start = i;
        while (i < len && css[i] != '{' && css[i] != '}') {
            if (css[i] == '/' && i + 1u < len && css[i + 1u] == '*') {
                i += 2u;
                while (i + 1u < len && !(css[i] == '*' && css[i + 1u] == '/')) {
                    i++;
                }
                i = (i + 1u < len) ? (i + 2u) : len;
                continue;
            }
            if (css[i] == '"' || css[i] == '\'') {
                char q = css[i++];
                while (i < len) {
                    if (css[i] == '\\' && i + 1u < len) {
                        i += 2u;
                        continue;
                    }
                    if (css[i++] == q) {
                        break;
                    }
                }
                continue;
            }
            i++;
        }

        if (i >= len || css[i] != '{') {
            if (i < len) {
                i++;
            }
            continue;
        }

        size_t sel_end    = i;
        size_t body_start = i + 1u;
        size_t close_pos  = find_matching_brace(css, len, i);
        i = (close_pos < len) ? (close_pos + 1u) : len;

        /* Fast path: parse declarations first; skip entire rule if none of the 6
         * visibility/interactivity properties appear! */
        webr_decl_set_t decls;
        parse_declarations(css + body_start, close_pos - body_start, &decls);
        if (decls.present_mask == 0) {
            continue;
        }

        webr_sel_list_t *slist = parse_selector_list(
            &ms->arena, css + sel_start, sel_end - sel_start, 0);
        for (webr_sel_list_t *sl = slist; sl != NULL; sl = sl->next) {
            webr_status_t st = add_parsed_rule(ms, sl->chain, &decls, is_doc_style);
            if (st != WEBR_OK) {
                return st;
            }
            if (ms->rule_count >= WEBR_STYLE_MAX_RULES) {
                break;
            }
        }
    }

    return WEBR_OK;
}

/* ==========================================================================
 * Selector Matching Against Live Lexbor DOM Elements
 * ========================================================================== */

static const lxb_dom_element_t *prev_element_sibling(const lxb_dom_node_t *node) {
    const lxb_dom_node_t *p = node ? node->prev : NULL;
    while (p) {
        if (p->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            return lxb_dom_interface_element(p);
        }
        p = p->prev;
    }
    return NULL;
}

static const lxb_dom_element_t *next_element_sibling(const lxb_dom_node_t *node) {
    const lxb_dom_node_t *n = node ? node->next : NULL;
    while (n) {
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            return lxb_dom_interface_element(n);
        }
        n = n->next;
    }
    return NULL;
}

static bool element_has_class_token(const lxb_dom_element_t *el,
                                    const char *cls, size_t cls_len) {
    if (!el || !el->attr_class || !el->attr_class->value || cls_len == 0) {
        return false;
    }
    const char *data = (const char *)el->attr_class->value->data;
    size_t      len  = el->attr_class->value->length;
    size_t      i    = 0;

    while (i < len) {
        while (i < len && css_is_ws((unsigned char)data[i])) {
            i++;
        }
        size_t start = i;
        while (i < len && !css_is_ws((unsigned char)data[i])) {
            i++;
        }
        if ((i - start) == cls_len && memcmp(data + start, cls, cls_len) == 0) {
            return true;
        }
    }
    return false;
}

static bool str_eq_ci(const char *a, size_t alen, const char *b, size_t blen, bool ci) {
    if (alen != blen) {
        return false;
    }
    if (ci) {
        return css_ieq_n(a, alen, b, blen);
    }
    return memcmp(a, b, alen) == 0;
}

static bool match_attr_simple(const lxb_dom_element_t *el, const webr_simple_sel_t *s) {
    webr_str_view_t av = webr_dom_get_attr(el, s->name);
    if (!av.ptr) {
        return false;
    }
    if (s->attr_op == WEBR_ATTR_EXISTS) {
        return true;
    }
    const char *want = s->value ? s->value : "";
    size_t      wlen = s->value_len;

    switch (s->attr_op) {
        case WEBR_ATTR_EQ:
            return str_eq_ci(av.ptr, av.len, want, wlen, s->attr_ci);

        case WEBR_ATTR_WORD: {
            if (wlen == 0) {
                return false;
            }
            for (size_t k = 0; k < wlen; k++) {
                if (css_is_ws((unsigned char)want[k])) {
                    return false;
                }
            }
            size_t i = 0;
            while (i < av.len) {
                while (i < av.len && css_is_ws((unsigned char)av.ptr[i])) {
                    i++;
                }
                size_t st = i;
                while (i < av.len && !css_is_ws((unsigned char)av.ptr[i])) {
                    i++;
                }
                if (str_eq_ci(av.ptr + st, i - st, want, wlen, s->attr_ci)) {
                    return true;
                }
            }
            return false;
        }

        case WEBR_ATTR_DASH:
            if (str_eq_ci(av.ptr, av.len, want, wlen, s->attr_ci)) {
                return true;
            }
            return av.len > wlen && av.ptr[wlen] == '-'
                && str_eq_ci(av.ptr, wlen, want, wlen, s->attr_ci);

        case WEBR_ATTR_PREFIX:
            if (wlen == 0 || av.len < wlen) {
                return false;
            }
            return str_eq_ci(av.ptr, wlen, want, wlen, s->attr_ci);

        case WEBR_ATTR_SUFFIX:
            if (wlen == 0 || av.len < wlen) {
                return false;
            }
            return str_eq_ci(av.ptr + (av.len - wlen), wlen, want, wlen, s->attr_ci);

        case WEBR_ATTR_SUBSTR:
            if (wlen == 0 || av.len < wlen) {
                return false;
            }
            for (size_t i = 0; i + wlen <= av.len; i++) {
                if (str_eq_ci(av.ptr + i, wlen, want, wlen, s->attr_ci)) {
                    return true;
                }
            }
            return false;

        default:
            return false;
    }
}

static bool element_is_semantic_hidden(const lxb_dom_element_t *el) {
    if (!el) {
        return false;
    }
    lxb_tag_id_t tag = el->node.local_name;
    if (tag == LXB_TAG_TEMPLATE || tag == LXB_TAG_SCRIPT || tag == LXB_TAG_STYLE
        || tag == LXB_TAG_NOSCRIPT || tag == LXB_TAG_HEAD || tag == LXB_TAG_DATALIST)
    {
        return true;
    }
    if (webr_dom_has_attr(el, "hidden") || webr_dom_has_attr(el, "inert")) {
        return true;
    }
    webr_str_view_t ah = webr_dom_get_attr(el, "aria-hidden");
    if (ah.ptr && css_ieq(ah.ptr, ah.len, "true")) {
        return true;
    }
    return false;
}

static bool element_is_css_empty(const lxb_dom_element_t *el) {
    for (const lxb_dom_node_t *c = el->node.first_child; c != NULL; c = c->next) {
        if (c->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            return false;
        }
        if (c->type == LXB_DOM_NODE_TYPE_TEXT) {
            const lexbor_str_t *s = &lxb_dom_interface_text(c)->char_data.data;
            if (s->length > 0) {
                return false;
            }
        }
    }
    return true;
}

static bool match_chain(webr_document_t *doc, const lxb_dom_element_t *el,
                        const webr_sel_chain_t *chain, uint16_t part_idx);

static bool match_pseudo_simple(webr_document_t *doc, const lxb_dom_element_t *el,
                                const webr_simple_sel_t *s) {
    switch (s->pseudo) {
        case WEBR_PSEUDO_FIRST_CHILD:
            return prev_element_sibling(&el->node) == NULL;

        case WEBR_PSEUDO_LAST_CHILD:
            return next_element_sibling(&el->node) == NULL;

        case WEBR_PSEUDO_ONLY_CHILD:
            return prev_element_sibling(&el->node) == NULL
                && next_element_sibling(&el->node) == NULL;

        case WEBR_PSEUDO_FIRST_OF_TYPE: {
            const lxb_dom_element_t *p = prev_element_sibling(&el->node);
            while (p) {
                if (p->node.local_name == el->node.local_name) {
                    return false;
                }
                p = prev_element_sibling(&p->node);
            }
            return true;
        }

        case WEBR_PSEUDO_LAST_OF_TYPE: {
            const lxb_dom_element_t *n = next_element_sibling(&el->node);
            while (n) {
                if (n->node.local_name == el->node.local_name) {
                    return false;
                }
                n = next_element_sibling(&n->node);
            }
            return true;
        }

        case WEBR_PSEUDO_NTH_CHILD: {
            int32_t idx = 1;
            const lxb_dom_element_t *p = prev_element_sibling(&el->node);
            while (p) {
                idx++;
                p = prev_element_sibling(&p->node);
            }
            if (s->nth_a == 0) {
                return idx == s->nth_b;
            }
            int32_t diff = idx - s->nth_b;
            if (s->nth_a > 0) {
                return diff >= 0 && (diff % s->nth_a) == 0;
            }
            return diff <= 0 && (diff % s->nth_a) == 0;
        }

        case WEBR_PSEUDO_CHECKED: {
            webr_node_slot_t *slot = webr_doc_slot_for_lxb(doc, (lxb_dom_node_t *)&el->node);
            if (!slot) {
                return webr_dom_has_attr(el, "checked") || webr_dom_has_attr(el, "selected");
            }
            if (el->node.local_name == LXB_TAG_OPTION) {
                return webr_dom_get_option_selected(slot);
            }
            return webr_dom_get_input_checked(slot);
        }

        case WEBR_PSEUDO_DISABLED:
            return webr_dom_is_disabled(el);

        case WEBR_PSEUDO_ENABLED: {
            lxb_tag_id_t tag = el->node.local_name;
            if (tag == LXB_TAG_BUTTON || tag == LXB_TAG_INPUT || tag == LXB_TAG_SELECT
                || tag == LXB_TAG_TEXTAREA || tag == LXB_TAG_OPTION || tag == LXB_TAG_OPTGROUP
                || tag == LXB_TAG_FIELDSET)
            {
                return !webr_dom_is_disabled(el);
            }
            return false;
        }

        case WEBR_PSEUDO_EMPTY:
            return element_is_css_empty(el);

        case WEBR_PSEUDO_HIDDEN:
            if (element_is_semantic_hidden(el)) {
                return true;
            }
            if (el->node.local_name == LXB_TAG_INPUT) {
                webr_str_view_t t = webr_dom_get_attr(el, "type");
                if (t.ptr && css_ieq(t.ptr, t.len, "hidden")) {
                    return true;
                }
            }
            return false;

        case WEBR_PSEUDO_ROOT:
            return el->node.parent != NULL
                && el->node.parent->type == LXB_DOM_NODE_TYPE_DOCUMENT;

        case WEBR_PSEUDO_FOCUS: {
            if (doc->active_node_id == WEBR_NODE_ID_NULL) {
                return false;
            }
            webr_node_slot_t *active = webr_doc_resolve_id(doc, doc->active_node_id);
            return active != NULL && active->lxb_node == &el->node;
        }

        case WEBR_PSEUDO_LINK:
            return (el->node.local_name == LXB_TAG_A || el->node.local_name == LXB_TAG_AREA)
                && webr_dom_has_attr(el, "href");

        case WEBR_PSEUDO_NOT:
            for (const webr_sel_list_t *sl = s->sub_list; sl != NULL; sl = sl->next) {
                if (match_chain(doc, el, sl->chain, (uint16_t)(sl->chain->count - 1u))) {
                    return false;
                }
            }
            return true;

        case WEBR_PSEUDO_IS:
        case WEBR_PSEUDO_WHERE:
            for (const webr_sel_list_t *sl = s->sub_list; sl != NULL; sl = sl->next) {
                if (match_chain(doc, el, sl->chain, (uint16_t)(sl->chain->count - 1u))) {
                    return true;
                }
            }
            return false;

        case WEBR_PSEUDO_NEVER_MATCH:
        default:
            return false;
    }
}

static bool match_compound(webr_document_t *doc, const lxb_dom_element_t *el,
                           const webr_compound_sel_t *comp) {
    for (const webr_simple_sel_t *s = comp->first; s != NULL; s = s->next) {
        switch (s->kind) {
            case WEBR_SIMPLE_TAG: {
                size_t            tlen = 0;
                const lxb_char_t *tname = lxb_dom_element_local_name(
                    (lxb_dom_element_t *)el, &tlen);
                if (!tname || !css_ieq_n((const char *)tname, tlen, s->name, s->name_len)) {
                    return false;
                }
                break;
            }

            case WEBR_SIMPLE_ID: {
                size_t            ilen = 0;
                const lxb_char_t *id   = lxb_dom_element_id((lxb_dom_element_t *)el, &ilen);
                if (!id || ilen != s->name_len || memcmp(id, s->name, ilen) != 0) {
                    return false;
                }
                break;
            }

            case WEBR_SIMPLE_CLASS:
                if (!element_has_class_token(el, s->name, s->name_len)) {
                    return false;
                }
                break;

            case WEBR_SIMPLE_ATTR:
                if (!match_attr_simple(el, s)) {
                    return false;
                }
                break;

            case WEBR_SIMPLE_PSEUDO:
                if (!match_pseudo_simple(doc, el, s)) {
                    return false;
                }
                break;
        }
    }
    return true;
}

static bool match_chain(webr_document_t *doc, const lxb_dom_element_t *el,
                        const webr_sel_chain_t *chain, uint16_t part_idx) {
    const webr_compound_sel_t *part = &chain->parts[part_idx];
    if (!match_compound(doc, el, part)) {
        return false;
    }
    if (part_idx == 0) {
        return true;
    }

    uint16_t prev_idx = (uint16_t)(part_idx - 1u);
    switch (part->comb_to_prev) {
        case WEBR_COMB_CHILD: {
            const lxb_dom_node_t *p = el->node.parent;
            if (!p || p->type != LXB_DOM_NODE_TYPE_ELEMENT) {
                return false;
            }
            return match_chain(doc, lxb_dom_interface_element(p), chain, prev_idx);
        }

        case WEBR_COMB_DESCENDANT: {
            const lxb_dom_node_t *p = el->node.parent;
            while (p) {
                if (p->type == LXB_DOM_NODE_TYPE_ELEMENT) {
                    if (match_chain(doc, lxb_dom_interface_element(p), chain, prev_idx)) {
                        return true;
                    }
                }
                p = p->parent;
            }
            return false;
        }

        case WEBR_COMB_ADJ_SIBLING: {
            const lxb_dom_element_t *sib = prev_element_sibling(&el->node);
            if (!sib) {
                return false;
            }
            return match_chain(doc, sib, chain, prev_idx);
        }

        case WEBR_COMB_GEN_SIBLING: {
            const lxb_dom_element_t *sib = prev_element_sibling(&el->node);
            while (sib) {
                if (match_chain(doc, sib, chain, prev_idx)) {
                    return true;
                }
                sib = prev_element_sibling(&sib->node);
            }
            return false;
        }

        default:
            return false;
    }
}

/* ==========================================================================
 * Cascade Resolution
 * ========================================================================== */

typedef struct webr_cascade_winner {
    bool     has_value;
    uint8_t  tier; /* 1=author normal, 2=inline normal, 3=author !important, 4=inline !important */
    uint32_t specificity;
    uint32_t order;
    uint8_t  value;
} webr_cascade_winner_t;

static void cascade_apply_decls(webr_cascade_winner_t winners[WEBR_PROP_COUNT],
                                const webr_decl_set_t *decls,
                                bool is_inline, uint32_t specificity, uint32_t order) {
    uint8_t mask = decls->present_mask;
    if (mask == 0) {
        return;
    }

    for (unsigned p = 0; p < WEBR_PROP_COUNT; p++) {
        uint8_t bit = (uint8_t)(1u << p);
        if ((mask & bit) == 0) {
            continue;
        }
        bool    imp  = (decls->important_mask & bit) != 0;
        uint8_t tier = is_inline ? (imp ? 4u : 2u) : (imp ? 3u : 1u);

        webr_cascade_winner_t *w = &winners[p];
        bool beats = false;
        if (!w->has_value) {
            beats = true;
        } else if (tier > w->tier) {
            beats = true;
        } else if (tier == w->tier) {
            if (specificity > w->specificity) {
                beats = true;
            } else if (specificity == w->specificity && order >= w->order) {
                beats = true;
            }
        }

        if (beats) {
            w->has_value   = true;
            w->tier        = tier;
            w->specificity = specificity;
            w->order       = order;
            w->value       = decls->values[p];
        }
    }
}

static void eval_bucket_against_el(webr_document_t *doc, const webr_minstyle_t *ms,
                                   const lxb_dom_element_t *el,
                                   const webr_bucket_head_t *head,
                                   webr_cascade_winner_t winners[WEBR_PROP_COUNT]) {
    if (!head) {
        return;
    }
    for (const webr_bucket_chunk_t *chk = head->first; chk != NULL; chk = chk->next) {
        for (uint32_t i = 0; i < chk->count; i++) {
            const webr_style_rule_t *r = &ms->rules[chk->rule_ids[i]];
            if (r->inactive) {
                continue;
            }
            if (match_chain(doc, el, r->selector, (uint16_t)(r->selector->count - 1u))) {
                cascade_apply_decls(winners, &r->decls, false, r->specificity, r->order);
            }
        }
    }
}

static uint8_t ua_default_display(const lxb_dom_element_t *el) {
    lxb_tag_id_t tag = el->node.local_name;
    switch (tag) {
        case LXB_TAG_INPUT: {
            webr_str_view_t t = webr_dom_get_attr(el, "type");
            if (t.ptr && css_ieq(t.ptr, t.len, "hidden")) {
                return WEBR_DISPLAY_NONE;
            }
            return WEBR_DISPLAY_INLINE;
        }
        case LXB_TAG_HTML:
        case LXB_TAG_BODY:
        case LXB_TAG_DIV:
        case LXB_TAG_P:
        case LXB_TAG_MAIN:
        case LXB_TAG_SECTION:
        case LXB_TAG_ARTICLE:
        case LXB_TAG_ASIDE:
        case LXB_TAG_HEADER:
        case LXB_TAG_FOOTER:
        case LXB_TAG_NAV:
        case LXB_TAG_FORM:
        case LXB_TAG_FIELDSET:
        case LXB_TAG_LEGEND:
        case LXB_TAG_H1:
        case LXB_TAG_H2:
        case LXB_TAG_H3:
        case LXB_TAG_H4:
        case LXB_TAG_H5:
        case LXB_TAG_H6:
        case LXB_TAG_UL:
        case LXB_TAG_OL:
        case LXB_TAG_LI:
        case LXB_TAG_DL:
        case LXB_TAG_DT:
        case LXB_TAG_DD:
        case LXB_TAG_TABLE:
        case LXB_TAG_THEAD:
        case LXB_TAG_TBODY:
        case LXB_TAG_TFOOT:
        case LXB_TAG_TR:
        case LXB_TAG_TD:
        case LXB_TAG_TH:
        case LXB_TAG_CAPTION:
        case LXB_TAG_BLOCKQUOTE:
        case LXB_TAG_PRE:
        case LXB_TAG_HR:
        case LXB_TAG_FIGURE:
        case LXB_TAG_FIGCAPTION:
        case LXB_TAG_DETAILS:
        case LXB_TAG_SUMMARY:
        case LXB_TAG_DIALOG:
        case LXB_TAG_ADDRESS:
        case LXB_TAG_SEARCH:
        case LXB_TAG_HGROUP:
            return WEBR_DISPLAY_BLOCK;
        default:
            return WEBR_DISPLAY_INLINE;
    }
}

static uint16_t compute_node_style(webr_document_t *doc, webr_node_slot_t *slot,
                                   uint16_t parent_style) {
    lxb_dom_node_t *node = slot->lxb_node;
    if (!node) {
        return WEBR_DISPLAY_NONE | WEBR_STYLE_SUBTREE_PRUNED;
    }

    if (node->type != LXB_DOM_NODE_TYPE_ELEMENT) {
        if (node->type == LXB_DOM_NODE_TYPE_DOCUMENT) {
            return WEBR_DISPLAY_BLOCK;
        }
        if (node->type == LXB_DOM_NODE_TYPE_TEXT) {
            uint16_t s = WEBR_DISPLAY_INLINE;
            s |= (uint16_t)((WEBR_STYLE_VIS(parent_style) & 0x3u) << 3);
            s |= (uint16_t)(parent_style & (WEBR_STYLE_OPACITY_ZERO
                                            | WEBR_STYLE_POINTER_NONE
                                            | WEBR_STYLE_CURSOR_POINTER
                                            | WEBR_STYLE_SUBTREE_PRUNED));
            return s;
        }
        return WEBR_DISPLAY_NONE | WEBR_STYLE_SEMANTIC_HIDDEN | WEBR_STYLE_SUBTREE_PRUNED;
    }

    const lxb_dom_element_t *el              = lxb_dom_interface_element(node);
    bool                     semantic_hidden = element_is_semantic_hidden(el);

    /* If parent subtree is already pruned, propagate WEBR_STYLE_SUBTREE_PRUNED immediately */
    if ((parent_style & WEBR_STYLE_SUBTREE_PRUNED) != 0) {
        uint16_t s = WEBR_STYLE_SUBTREE_PRUNED;
        if (semantic_hidden) {
            s |= WEBR_STYLE_SEMANTIC_HIDDEN;
        }
        s |= (uint16_t)((WEBR_STYLE_VIS(parent_style) & 0x3u) << 3);
        s |= (uint16_t)(parent_style & (WEBR_STYLE_OPACITY_ZERO
                                        | WEBR_STYLE_POINTER_NONE
                                        | WEBR_STYLE_CURSOR_POINTER));
        return s;
    }

    webr_cascade_winner_t winners[WEBR_PROP_COUNT];
    memset(winners, 0, sizeof(winners));

    const webr_minstyle_t *ms = doc->minstyle;
    if (ms && ms->rule_count > 0) {
        /* 1. #id bucket */
        size_t            id_len = 0;
        const lxb_char_t *id_val = lxb_dom_element_id((lxb_dom_element_t *)el, &id_len);
        if (id_val && id_len > 0) {
            void *b = NULL;
            if (webr_map_get(&ms->by_id, (const char *)id_val, id_len, &b)) {
                eval_bucket_against_el(doc, ms, el, (const webr_bucket_head_t *)b, winners);
            }
        }

        /* 2. .class buckets */
        if (el->attr_class && el->attr_class->value && el->attr_class->value->length > 0) {
            const char *cdata = (const char *)el->attr_class->value->data;
            size_t      clen  = el->attr_class->value->length;
            size_t      i     = 0;
            while (i < clen) {
                while (i < clen && css_is_ws((unsigned char)cdata[i])) {
                    i++;
                }
                size_t start = i;
                while (i < clen && !css_is_ws((unsigned char)cdata[i])) {
                    i++;
                }
                if (i > start) {
                    void *b = NULL;
                    if (webr_map_get(&ms->by_class, cdata + start, i - start, &b)) {
                        eval_bucket_against_el(doc, ms, el, (const webr_bucket_head_t *)b, winners);
                    }
                }
            }
        }

        /* 3. tag bucket */
        size_t            tag_len  = 0;
        const lxb_char_t *tag_name = lxb_dom_element_local_name((lxb_dom_element_t *)el, &tag_len);
        if (tag_name && tag_len > 0) {
            char low_tag[64];
            if (tag_len < sizeof(low_tag)) {
                for (size_t k = 0; k < tag_len; k++) {
                    low_tag[k] = (char)css_lower(tag_name[k]);
                }
                void *b = NULL;
                if (webr_map_get(&ms->by_tag, low_tag, tag_len, &b)) {
                    eval_bucket_against_el(doc, ms, el, (const webr_bucket_head_t *)b, winners);
                }
            }
        }

        /* 4. universal / attribute / pseudo bucket */
        if (ms->universal.first) {
            eval_bucket_against_el(doc, ms, el, &ms->universal, winners);
        }
    }

    /* 5. Inline style="..." attribute */
    webr_str_view_t inline_style = webr_dom_get_attr(el, "style");
    if (inline_style.ptr && inline_style.len > 0) {
        webr_decl_set_t inline_decls;
        parse_declarations(inline_style.ptr, inline_style.len, &inline_decls);
        cascade_apply_decls(winners, &inline_decls, true, 0, UINT32_MAX);
    }

    /* Resolve final 7 properties with strict CSS inheritance */
    uint8_t display = ua_default_display(el);
    if (winners[WEBR_PROP_DISPLAY].has_value) {
        uint8_t v = winners[WEBR_PROP_DISPLAY].value;
        display   = (v == WEBR_VAL_INHERIT) ? (uint8_t)WEBR_STYLE_DISPLAY(parent_style) : v;
    }

    /* visibility inherits from parent unless explicitly overridden (e.g. visible) */
    uint8_t vis = (uint8_t)WEBR_STYLE_VIS(parent_style);
    if (winners[WEBR_PROP_VISIBILITY].has_value) {
        uint8_t v = winners[WEBR_PROP_VISIBILITY].value;
        if (v != WEBR_VAL_INHERIT) {
            vis = v;
        }
    }

    /* opacity: 0 on parent renders descendants fully transparent too */
    bool own_opacity_zero = false;
    if (winners[WEBR_PROP_OPACITY].has_value) {
        uint8_t v = winners[WEBR_PROP_OPACITY].value;
        own_opacity_zero = (v == WEBR_VAL_INHERIT)
                         ? ((parent_style & WEBR_STYLE_OPACITY_ZERO) != 0)
                         : (v != 0);
    }
    bool opacity_zero = own_opacity_zero || ((parent_style & WEBR_STYLE_OPACITY_ZERO) != 0);

    /* pointer-events inherits from parent unless overridden */
    bool pointer_none = (parent_style & WEBR_STYLE_POINTER_NONE) != 0;
    if (winners[WEBR_PROP_POINTER_EVENTS].has_value) {
        uint8_t v = winners[WEBR_PROP_POINTER_EVENTS].value;
        if (v != WEBR_VAL_INHERIT) {
            pointer_none = (v != 0);
        }
    }

    /* content-visibility does not inherit directly, but hidden prunes subtree */
    bool content_vis_hidden = false;
    if (winners[WEBR_PROP_CONTENT_VISIBILITY].has_value) {
        uint8_t v = winners[WEBR_PROP_CONTENT_VISIBILITY].value;
        content_vis_hidden = (v == WEBR_VAL_INHERIT)
                           ? ((parent_style & WEBR_STYLE_CONTENT_VIS_HIDDEN) != 0)
                           : (v != 0);
    }

    /* cursor inherits from parent unless overridden */
    bool cursor_pointer = (parent_style & WEBR_STYLE_CURSOR_POINTER) != 0;
    if (winners[WEBR_PROP_CURSOR].has_value) {
        uint8_t v = winners[WEBR_PROP_CURSOR].value;
        if (v != WEBR_VAL_INHERIT) {
            cursor_pointer = (v != 0);
        }
    }

    uint16_t style = (uint16_t)(display & 0x7u);
    style |= (uint16_t)((vis & 0x3u) << 3);
    if (opacity_zero)       style |= WEBR_STYLE_OPACITY_ZERO;
    if (pointer_none)       style |= WEBR_STYLE_POINTER_NONE;
    if (content_vis_hidden) style |= WEBR_STYLE_CONTENT_VIS_HIDDEN;
    if (cursor_pointer)     style |= WEBR_STYLE_CURSOR_POINTER;
    if (semantic_hidden)    style |= WEBR_STYLE_SEMANTIC_HIDDEN;
    if (display == WEBR_DISPLAY_NONE || content_vis_hidden || semantic_hidden) {
        style |= WEBR_STYLE_SUBTREE_PRUNED;
    }

    return style;
}

/* ==========================================================================
 * Public Min-Style API (webr_dom.h)
 * ========================================================================== */

webr_minstyle_t *webr_minstyle_create(webr_budget_t *budget) {
    webr_minstyle_t *ms = (webr_minstyle_t *)webr_budget_calloc(
        budget, 1u, sizeof(webr_minstyle_t));
    if (!ms) {
        return NULL;
    }
    ms->budget = budget;
    webr_arena_init(&ms->arena, 16384u, budget);
    webr_map_init(&ms->by_id, budget);
    webr_map_init(&ms->by_class, budget);
    webr_map_init(&ms->by_tag, budget);
    return ms;
}

void webr_minstyle_destroy(webr_minstyle_t *ms) {
    if (!ms) {
        return;
    }
    webr_budget_t *b = ms->budget;
    webr_map_destroy(&ms->by_id);
    webr_map_destroy(&ms->by_class);
    webr_map_destroy(&ms->by_tag);
    if (ms->rules) {
        webr_budget_free(b, ms->rules, (size_t)ms->rule_cap * sizeof(webr_style_rule_t));
        ms->rules = NULL;
    }
    webr_arena_destroy(&ms->arena);
    webr_budget_free(b, ms, sizeof(webr_minstyle_t));
}

static void minstyle_reset_doc_rules(webr_minstyle_t *ms) {
    if (ms->external_rule_count == 0) {
        webr_map_clear(&ms->by_id);
        webr_map_clear(&ms->by_class);
        webr_map_clear(&ms->by_tag);
        webr_arena_reset(&ms->arena);
        ms->universal.first = NULL;
        ms->universal.last  = NULL;
        ms->rule_count      = 0;
        ms->next_order      = 0;
    } else {
        for (uint32_t i = 0; i < ms->rule_count; i++) {
            if (ms->rules[i].is_doc_style) {
                ms->rules[i].inactive = 1u;
            }
        }
    }
}

webr_status_t webr_style_add_stylesheet(webr_document_t *doc, const char *css, size_t len) {
    if (!doc || !doc->minstyle) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (len == 0) {
        return WEBR_OK;
    }
    if (!css) {
        return WEBR_ERR_INVALID_ARG;
    }

    size_t capped = (len > WEBR_STYLE_MAX_SHEET_BYTES) ? WEBR_STYLE_MAX_SHEET_BYTES : len;
    webr_status_t st = parse_css_block_list(doc->minstyle, css, capped, false, 0);
    doc->style_epoch++;
    return st;
}

webr_status_t webr_style_collect_doc_styles(webr_document_t *doc) {
    if (!doc || !doc->lxb_doc || !doc->minstyle) {
        return WEBR_ERR_INVALID_ARG;
    }

    minstyle_reset_doc_rules(doc->minstyle);

    lxb_dom_node_t *root = lxb_dom_interface_node(doc->lxb_doc);
    lxb_dom_node_t *cur  = root;

    while (cur) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT && cur->local_name == LXB_TAG_STYLE) {
            size_t      css_len = 0;
            lxb_char_t *css_txt = lxb_dom_node_text_content(cur, &css_len);
            if (css_txt) {
                webr_status_t st = WEBR_OK;
                if (css_len > 0) {
                    size_t capped = (css_len > WEBR_STYLE_MAX_SHEET_BYTES)
                                  ? WEBR_STYLE_MAX_SHEET_BYTES : css_len;
                    st = parse_css_block_list(doc->minstyle, (const char *)css_txt,
                                              capped, true, 0);
                }
                (void)lxb_dom_document_destroy_text(cur->owner_document, css_txt);
                if (st != WEBR_OK) {
                    doc->style_epoch++;
                    return st;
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

    doc->style_epoch++;
    return WEBR_OK;
}

uint16_t webr_style_eval_slot(webr_document_t *doc, webr_node_slot_t *slot) {
    if (!doc || !slot || !slot->lxb_node) {
        return WEBR_DISPLAY_NONE | WEBR_STYLE_SUBTREE_PRUNED;
    }

    if ((slot->flags & WEBR_NF_STYLE_VALID) != 0 && slot->style_epoch == doc->style_epoch) {
        return slot->cached_style;
    }

    /* Collect uncached ancestor chain iteratively to avoid recursion stack overflow */
    webr_node_slot_t  *stack_buf[64];
    webr_node_slot_t **chain     = stack_buf;
    size_t             chain_len = 0;
    size_t             chain_cap = 64u;
    bool               heap_used = false;

    uint16_t          base_parent_style = WEBR_DISPLAY_BLOCK;
    webr_node_slot_t *cur               = slot;

    while (cur) {
        if ((cur->flags & WEBR_NF_STYLE_VALID) != 0 && cur->style_epoch == doc->style_epoch) {
            base_parent_style = cur->cached_style;
            break;
        }

        if (chain_len == chain_cap) {
            size_t             new_cap = chain_cap * 2u;
            webr_node_slot_t **next    = (webr_node_slot_t **)malloc(
                new_cap * sizeof(webr_node_slot_t *));
            if (!next) {
                break;
            }
            memcpy(next, chain, chain_len * sizeof(webr_node_slot_t *));
            if (heap_used) {
                free(chain);
            }
            chain     = next;
            chain_cap = new_cap;
            heap_used = true;
        }
        chain[chain_len++] = cur;

        lxb_dom_node_t *pnode = cur->lxb_node ? cur->lxb_node->parent : NULL;
        cur                   = pnode ? webr_doc_slot_for_lxb(doc, pnode) : NULL;
    }

    uint16_t pstyle = base_parent_style;
    for (size_t idx = chain_len; idx > 0; idx--) {
        webr_node_slot_t *s = chain[idx - 1u];
        pstyle              = compute_node_style(doc, s, pstyle);
        s->cached_style     = pstyle;
        s->style_epoch      = doc->style_epoch;
        s->flags           |= WEBR_NF_STYLE_VALID;
    }

    if (heap_used) {
        free(chain);
    }
    return slot->cached_style;
}

bool webr_style_is_subtree_pruned(webr_document_t *doc, webr_node_slot_t *slot) {
    return (webr_style_eval_slot(doc, slot) & WEBR_STYLE_SUBTREE_PRUNED) != 0;
}

bool webr_style_is_visible(webr_document_t *doc, webr_node_slot_t *slot) {
    uint16_t s = webr_style_eval_slot(doc, slot);
    if ((s & WEBR_STYLE_SUBTREE_PRUNED) != 0) {
        return false;
    }
    if (WEBR_STYLE_VIS(s) != WEBR_VIS_VISIBLE) {
        return false;
    }
    if ((s & WEBR_STYLE_OPACITY_ZERO) != 0) {
        return false;
    }
    return true;
}

bool webr_style_is_pointer_none(webr_document_t *doc, webr_node_slot_t *slot) {
    return (webr_style_eval_slot(doc, slot) & WEBR_STYLE_POINTER_NONE) != 0;
}

bool webr_style_is_cursor_pointer(webr_document_t *doc, webr_node_slot_t *slot) {
    return (webr_style_eval_slot(doc, slot) & WEBR_STYLE_CURSOR_POINTER) != 0;
}
