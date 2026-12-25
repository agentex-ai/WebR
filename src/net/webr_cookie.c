#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE
#endif

#include "net/webr_net.h"
#include "base/webr_platform.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yyjson.h>

/* ==========================================================================
 * Constants & Types (RFC 6265bis, RFC-0004 §2.1)
 * ========================================================================== */

#define WEBR_COOKIE_MAX_PER_DOMAIN 150u
#define WEBR_COOKIE_MAX_TOTAL      4096u
#define WEBR_COOKIE_MAX_BYTES      4096u

typedef enum webr_samesite {
    WEBR_SS_LAX    = 0,
    WEBR_SS_STRICT = 1,
    WEBR_SS_NONE   = 2
} webr_samesite_t;

typedef struct webr_cookie {
    char               *name;
    size_t              name_len;
    char               *value;
    size_t              value_len;
    char               *domain;
    size_t              domain_len;
    char               *path;
    size_t              path_len;
    int64_t             expiry_sec;
    uint64_t            creation_seq;
    uint64_t            last_access_seq;
    bool                persistent;
    bool                host_only;
    bool                secure;
    bool                http_only;
    webr_samesite_t     same_site;
    struct webr_cookie *prev;
    struct webr_cookie *next;
} webr_cookie_t;

struct webr_cookie_jar {
    webr_budget_t *budget;
    webr_cookie_t *head;
    webr_cookie_t *tail;
    size_t         count;
    uint64_t       creation_seq;
    uint64_t       access_seq;
};

/* Compact multi-label Public Suffix List */
static const char *const k_multi_label_psl[] = {
    "co.uk", "org.uk", "ac.uk", "gov.uk", "me.uk", "net.uk",
    "com.cn", "net.cn", "org.cn", "gov.cn", "edu.cn", "ac.cn",
    "co.jp", "ne.jp", "or.jp", "go.jp", "ac.jp", "ed.jp",
    "com.au", "net.au", "org.au", "gov.au", "edu.au",
    "com.br", "net.br", "org.br", "gov.br",
    "com.hk", "com.tw", "com.sg", "co.kr", "co.in", "co.nz", "co.za",
    "github.io", "gitlab.io", "vercel.app", "pages.dev", "workers.dev",
    "netlify.app", "herokuapp.com", "appspot.com", "azurewebsites.net",
    "cloudfront.net", "s3.amazonaws.com", "fly.dev", "web.app", "firebaseapp.com"
};

/* ==========================================================================
 * Helpers: String, IP Literal, Domain & Path Matching
 * ========================================================================== */

static bool is_wsp(char c) {
    return c == ' ' || c == '\t';
}

static void trim_wsp(const char **p, size_t *len) {
    const char *s = *p;
    size_t      n = *len;
    while (n > 0 && is_wsp(s[0])) {
        s++;
        n--;
    }
    while (n > 0 && is_wsp(s[n - 1u])) {
        n--;
    }
    *p   = s;
    *len = n;
}

static bool ascii_ieq_n(const char *a, size_t a_len, const char *b) {
    size_t b_len = strlen(b);
    if (a_len != b_len) {
        return false;
    }
    for (size_t i = 0; i < a_len; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') {
            ca = (unsigned char)(ca + ('a' - 'A'));
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (unsigned char)(cb + ('a' - 'A'));
        }
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

static bool has_ctl_chars(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c < 0x20u && c != 0x09u) || c == 0x7Fu) {
            return true;
        }
    }
    return false;
}

static bool is_ip_literal(const char *host) {
    if (!host || host[0] == '\0') {
        return false;
    }
    struct in_addr  v4;
    struct in6_addr v6;
    return inet_pton(AF_INET, host, &v4) == 1 || inet_pton(AF_INET6, host, &v6) == 1;
}

static char *budget_strndup(webr_budget_t *budget, const char *s, size_t len) {
    char *copy = (char *)webr_budget_malloc(budget, len + 1u);
    if (!copy) {
        return NULL;
    }
    if (len > 0) {
        memcpy(copy, s, len);
    }
    copy[len] = '\0';
    return copy;
}

static bool cookie_domain_matches(const char *req_host, const char *cookie_domain, bool host_only) {
    if (!req_host || !cookie_domain) {
        return false;
    }
    if (strcmp(req_host, cookie_domain) == 0) {
        return true;
    }
    if (host_only || is_ip_literal(req_host)) {
        return false;
    }
    size_t hlen = strlen(req_host);
    size_t dlen = strlen(cookie_domain);
    if (hlen <= dlen) {
        return false;
    }
    return req_host[hlen - dlen - 1u] == '.' &&
           memcmp(req_host + hlen - dlen, cookie_domain, dlen) == 0;
}

static bool cookie_path_matches(const char *req_path, const char *cookie_path) {
    if (!req_path || !cookie_path) {
        return false;
    }
    size_t rlen = strlen(req_path);
    size_t clen = strlen(cookie_path);
    if (rlen == clen && memcmp(req_path, cookie_path, clen) == 0) {
        return true;
    }
    if (rlen > clen && memcmp(req_path, cookie_path, clen) == 0) {
        if (clen > 0 && cookie_path[clen - 1u] == '/') {
            return true;
        }
        if (req_path[clen] == '/') {
            return true;
        }
    }
    return false;
}

static void compute_default_path(const char *req_path, char *out, size_t out_cap) {
    if (!req_path || req_path[0] != '/') {
        out[0] = '/';
        out[1] = '\0';
        return;
    }
    const char *last_slash = strrchr(req_path, '/');
    if (!last_slash || last_slash == req_path) {
        out[0] = '/';
        out[1] = '\0';
        return;
    }
    size_t len = (size_t)(last_slash - req_path);
    if (len >= out_cap) {
        len = out_cap - 1u;
    }
    memcpy(out, req_path, len);
    out[len] = '\0';
}

/* ==========================================================================
 * Helpers: RFC 6265 §5.1.1 HTTP Date Parser (IMF-fixdate / RFC850 / asctime)
 * ========================================================================== */

static bool is_date_delim(unsigned char c) {
    return c == 0x09u ||
           (c >= 0x20u && c <= 0x2Fu) ||
           (c >= 0x3Bu && c <= 0x40u) ||
           (c >= 0x5Bu && c <= 0x60u) ||
           (c >= 0x7Bu && c <= 0x7Eu);
}

static bool parse_uint_range(const char *s, size_t len, int *out_val) {
    if (len == 0 || len > 4u) {
        return false;
    }
    int v = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        v = v * 10 + (s[i] - '0');
    }
    *out_val = v;
    return true;
}

static bool parse_time_token(const char *s, size_t len, int *h, int *m, int *sec) {
    /* H[H]:M[M]:S[S] optionally followed by non-digit */
    size_t i = 0;
    int    parts[3];
    for (int p = 0; p < 3; p++) {
        size_t start = i;
        while (i < len && s[i] >= '0' && s[i] <= '9') {
            i++;
        }
        size_t dlen = i - start;
        if (dlen < 1u || dlen > 2u || !parse_uint_range(s + start, dlen, &parts[p])) {
            return false;
        }
        if (p < 2) {
            if (i >= len || s[i] != ':') {
                return false;
            }
            i++;
        }
    }
    if (i < len && s[i] >= '0' && s[i] <= '9') {
        return false;
    }
    *h   = parts[0];
    *m   = parts[1];
    *sec = parts[2];
    return true;
}

static int parse_month_token(const char *s, size_t len) {
    static const char *const k_months[12] = {
        "jan", "feb", "mar", "apr", "may", "jun",
        "jul", "aug", "sep", "oct", "nov", "dec"
    };
    if (len < 3u) {
        return -1;
    }
    for (int i = 0; i < 12; i++) {
        if (ascii_ieq_n(s, 3u, k_months[i])) {
            return i;
        }
    }
    return -1;
}

static bool is_leap_year(int y) {
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

static int days_in_month(int y, int m0) {
    static const int k_days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m0 == 1 && is_leap_year(y)) {
        return 29;
    }
    return k_days[m0];
}

/* Civil UTC date -> days since 1970-01-01 (Howard Hinnant algorithm) */
static int64_t days_from_civil(int64_t y, unsigned m1, unsigned d1) {
    y -= (m1 <= 2u) ? 1 : 0;
    const int64_t  era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153u * (m1 > 2u ? (m1 - 3u) : (m1 + 9u)) + 2u) / 5u + d1 - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static bool parse_cookie_date(const char *s, size_t len, int64_t *out_sec) {
    bool found_time  = false;
    bool found_day   = false;
    bool found_month = false;
    bool found_year  = false;

    int hour = 0, minute = 0, second = 0;
    int mday = 0, month = 0, year = 0;

    size_t i = 0;
    while (i < len) {
        while (i < len && is_date_delim((unsigned char)s[i])) {
            i++;
        }
        size_t start = i;
        while (i < len && !is_date_delim((unsigned char)s[i])) {
            i++;
        }
        size_t tlen = i - start;
        if (tlen == 0) {
            continue;
        }
        const char *tok = s + start;

        if (!found_time && parse_time_token(tok, tlen, &hour, &minute, &second)) {
            found_time = true;
            continue;
        }

        if (!found_day && (tlen >= 1u && tok[0] >= '0' && tok[0] <= '9')) {
            size_t d = 0;
            while (d < tlen && tok[d] >= '0' && tok[d] <= '9') {
                d++;
            }
            if ((d == 1u || d == 2u) && (d == tlen || tok[d] < '0' || tok[d] > '9')) {
                if (parse_uint_range(tok, d, &mday)) {
                    found_day = true;
                    continue;
                }
            }
        }

        if (!found_month) {
            int m = parse_month_token(tok, tlen);
            if (m >= 0) {
                month       = m;
                found_month = true;
                continue;
            }
        }

        if (!found_year && (tlen >= 2u && tok[0] >= '0' && tok[0] <= '9')) {
            size_t d = 0;
            while (d < tlen && tok[d] >= '0' && tok[d] <= '9') {
                d++;
            }
            if ((d == 2u || d == 4u) && parse_uint_range(tok, d, &year)) {
                found_year = true;
                continue;
            }
        }
    }

    if (!found_time || !found_day || !found_month || !found_year) {
        return false;
    }
    if (year >= 70 && year <= 99) {
        year += 1900;
    } else if (year >= 0 && year <= 69) {
        year += 2000;
    }
    if (year < 1601 || hour > 23 || minute > 59 || second > 59) {
        return false;
    }
    if (mday < 1 || mday > days_in_month(year, month)) {
        return false;
    }

    int64_t days = days_from_civil((int64_t)year, (unsigned)(month + 1), (unsigned)mday);
    *out_sec     = days * 86400LL + (int64_t)hour * 3600LL + (int64_t)minute * 60LL + (int64_t)second;
    return true;
}

static bool parse_max_age(const char *s, size_t len, int64_t *out_val) {
    if (len == 0) {
        return false;
    }
    size_t i   = 0;
    bool   neg = false;
    if (s[0] == '-') {
        neg = true;
        i   = 1u;
        if (len == 1u) {
            return false;
        }
    }
    int64_t acc = 0;
    for (; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        int d = s[i] - '0';
        if (acc > (INT64_MAX - d) / 10) {
            acc = INT64_MAX;
        } else {
            acc = acc * 10 + d;
        }
    }
    *out_val = neg ? -acc : acc;
    return true;
}

/* ==========================================================================
 * Helpers: Cookie Storage, Linked List & Eviction
 * ========================================================================== */

static void cookie_free(webr_cookie_jar_t *jar, webr_cookie_t *c) {
    if (!c) {
        return;
    }
    if (c->name) {
        webr_budget_free(jar->budget, c->name, c->name_len + 1u);
    }
    if (c->value) {
        webr_budget_free(jar->budget, c->value, c->value_len + 1u);
    }
    if (c->domain) {
        webr_budget_free(jar->budget, c->domain, c->domain_len + 1u);
    }
    if (c->path) {
        webr_budget_free(jar->budget, c->path, c->path_len + 1u);
    }
    webr_budget_free(jar->budget, c, sizeof(webr_cookie_t));
}

static void cookie_unlink_and_free(webr_cookie_jar_t *jar, webr_cookie_t *c) {
    if (c->prev) {
        c->prev->next = c->next;
    } else {
        jar->head = c->next;
    }
    if (c->next) {
        c->next->prev = c->prev;
    } else {
        jar->tail = c->prev;
    }
    jar->count--;
    cookie_free(jar, c);
}

static void cookie_append(webr_cookie_jar_t *jar, webr_cookie_t *c) {
    c->prev = jar->tail;
    c->next = NULL;
    if (jar->tail) {
        jar->tail->next = c;
    } else {
        jar->head = c;
    }
    jar->tail = c;
    jar->count++;
}

static bool cookie_is_expired(const webr_cookie_t *c, int64_t now_sec) {
    return c->persistent && c->expiry_sec <= now_sec;
}

static void jar_purge_expired(webr_cookie_jar_t *jar, int64_t now_sec) {
    webr_cookie_t *c = jar->head;
    while (c) {
        webr_cookie_t *next = c->next;
        if (cookie_is_expired(c, now_sec)) {
            cookie_unlink_and_free(jar, c);
        }
        c = next;
    }
}

static webr_cookie_t *jar_find_exact(const webr_cookie_jar_t *jar,
                                     const char *name, size_t name_len,
                                     const char *domain, size_t domain_len,
                                     const char *path, size_t path_len) {
    for (webr_cookie_t *c = jar->head; c != NULL; c = c->next) {
        if (c->name_len == name_len &&
            c->domain_len == domain_len &&
            c->path_len == path_len &&
            memcmp(c->name, name, name_len) == 0 &&
            memcmp(c->domain, domain, domain_len) == 0 &&
            memcmp(c->path, path, path_len) == 0) {
            return c;
        }
    }
    return NULL;
}

static size_t jar_count_domain(const webr_cookie_jar_t *jar, const char *domain, size_t domain_len) {
    size_t n = 0;
    for (webr_cookie_t *c = jar->head; c != NULL; c = c->next) {
        if (c->domain_len == domain_len && memcmp(c->domain, domain, domain_len) == 0) {
            n++;
        }
    }
    return n;
}

/* Eviction priority: expired -> non-secure (LRU) -> secure (LRU) */
static bool jar_evict_one(webr_cookie_jar_t *jar, const char *only_domain, size_t domain_len, int64_t now_sec) {
    webr_cookie_t *victim_expired   = NULL;
    webr_cookie_t *victim_nonsecure = NULL;
    webr_cookie_t *victim_secure    = NULL;

    for (webr_cookie_t *c = jar->head; c != NULL; c = c->next) {
        if (only_domain) {
            if (c->domain_len != domain_len || memcmp(c->domain, only_domain, domain_len) != 0) {
                continue;
            }
        }
        if (cookie_is_expired(c, now_sec)) {
            victim_expired = c;
            break;
        }
        if (!c->secure) {
            if (!victim_nonsecure || c->last_access_seq < victim_nonsecure->last_access_seq) {
                victim_nonsecure = c;
            }
        } else {
            if (!victim_secure || c->last_access_seq < victim_secure->last_access_seq) {
                victim_secure = c;
            }
        }
    }

    webr_cookie_t *victim = victim_expired ? victim_expired
                          : (victim_nonsecure ? victim_nonsecure : victim_secure);
    if (!victim) {
        return false;
    }
    cookie_unlink_and_free(jar, victim);
    return true;
}

static bool jar_enforce_caps(webr_cookie_jar_t *jar, const char *domain, size_t domain_len, int64_t now_sec) {
    size_t dom_cnt = jar_count_domain(jar, domain, domain_len);
    if (dom_cnt >= WEBR_COOKIE_MAX_PER_DOMAIN) {
        jar_purge_expired(jar, now_sec);
        dom_cnt = jar_count_domain(jar, domain, domain_len);
        while (dom_cnt >= WEBR_COOKIE_MAX_PER_DOMAIN) {
            if (!jar_evict_one(jar, domain, domain_len, now_sec)) {
                return false;
            }
            dom_cnt--;
        }
    }
    if (jar->count >= WEBR_COOKIE_MAX_TOTAL) {
        jar_purge_expired(jar, now_sec);
        while (jar->count >= WEBR_COOKIE_MAX_TOTAL) {
            if (!jar_evict_one(jar, NULL, 0, now_sec)) {
                return false;
            }
        }
    }
    return true;
}

static bool jar_store_cookie(webr_cookie_jar_t *jar,
                             const char *name, size_t name_len,
                             const char *value, size_t value_len,
                             const char *domain, size_t domain_len,
                             const char *path, size_t path_len,
                             int64_t expiry_sec, bool persistent,
                             bool host_only, bool secure, bool http_only,
                             webr_samesite_t same_site, bool from_js, int64_t now_sec) {
    if (name_len == 0 || name_len + value_len > WEBR_COOKIE_MAX_BYTES) {
        return false;
    }

    webr_cookie_t *existing = jar_find_exact(jar, name, name_len, domain, domain_len, path, path_len);
    if (existing) {
        if (from_js && existing->http_only) {
            return false;
        }
        if (persistent && expiry_sec <= now_sec) {
            cookie_unlink_and_free(jar, existing);
            return true;
        }
        char *new_val = budget_strndup(jar->budget, value, value_len);
        if (!new_val) {
            return false;
        }
        webr_budget_free(jar->budget, existing->value, existing->value_len + 1u);
        existing->value           = new_val;
        existing->value_len       = value_len;
        existing->expiry_sec      = expiry_sec;
        existing->persistent      = persistent;
        existing->host_only       = host_only;
        existing->secure          = secure;
        existing->http_only       = http_only;
        existing->same_site       = same_site;
        existing->last_access_seq = ++jar->access_seq;
        return true;
    }

    if (persistent && expiry_sec <= now_sec) {
        /* Already expired cookie with no existing entry: nothing to store */
        return true;
    }

    if (!jar_enforce_caps(jar, domain, domain_len, now_sec)) {
        return false;
    }

    webr_cookie_t *c = (webr_cookie_t *)webr_budget_calloc(jar->budget, 1u, sizeof(webr_cookie_t));
    if (!c) {
        return false;
    }
    c->name       = budget_strndup(jar->budget, name, name_len);
    c->name_len   = name_len;
    c->value      = budget_strndup(jar->budget, value, value_len);
    c->value_len  = value_len;
    c->domain     = budget_strndup(jar->budget, domain, domain_len);
    c->domain_len = domain_len;
    c->path       = budget_strndup(jar->budget, path, path_len);
    c->path_len   = path_len;

    if (!c->name || !c->value || !c->domain || !c->path) {
        cookie_free(jar, c);
        return false;
    }

    c->expiry_sec      = expiry_sec;
    c->persistent      = persistent;
    c->host_only       = host_only;
    c->secure          = secure;
    c->http_only       = http_only;
    c->same_site       = same_site;
    c->creation_seq    = ++jar->creation_seq;
    c->last_access_seq = ++jar->access_seq;

    cookie_append(jar, c);
    return true;
}

static int compare_matched_cookies(const void *pa, const void *pb) {
    const webr_cookie_t *a = *(const webr_cookie_t *const *)pa;
    const webr_cookie_t *b = *(const webr_cookie_t *const *)pb;
    /* Longer path first (RFC 6265 §5.4 step 2) */
    if (a->path_len != b->path_len) {
        return (a->path_len > b->path_len) ? -1 : 1;
    }
    /* Earlier creation time first */
    if (a->creation_seq != b->creation_seq) {
        return (a->creation_seq < b->creation_seq) ? -1 : 1;
    }
    return 0;
}

static const char *samesite_to_str(webr_samesite_t ss) {
    switch (ss) {
    case WEBR_SS_STRICT: return "Strict";
    case WEBR_SS_NONE:   return "None";
    case WEBR_SS_LAX:
    default:             return "Lax";
    }
}

static webr_samesite_t str_to_samesite(const char *s, size_t len) {
    if (ascii_ieq_n(s, len, "strict")) {
        return WEBR_SS_STRICT;
    }
    if (ascii_ieq_n(s, len, "none")) {
        return WEBR_SS_NONE;
    }
    return WEBR_SS_LAX;
}

/* ==========================================================================
 * Public API
 * ========================================================================== */

webr_cookie_jar_t *webr_cookie_jar_create(webr_budget_t *budget) {
    webr_cookie_jar_t *jar = (webr_cookie_jar_t *)webr_budget_calloc(
        budget, 1u, sizeof(webr_cookie_jar_t));
    if (!jar) {
        return NULL;
    }
    jar->budget = budget;
    return jar;
}

void webr_cookie_jar_destroy(webr_cookie_jar_t *jar) {
    if (!jar) {
        return;
    }
    webr_cookie_t *c = jar->head;
    while (c) {
        webr_cookie_t *next = c->next;
        cookie_free(jar, c);
        c = next;
    }
    webr_budget_free(jar->budget, jar, sizeof(webr_cookie_jar_t));
}

size_t webr_cookie_jar_count(const webr_cookie_jar_t *jar) {
    return jar ? jar->count : 0u;
}

bool webr_cookie_is_public_suffix(const char *domain) {
    if (!domain || domain[0] == '\0') {
        return true;
    }
    while (*domain == '.') {
        domain++;
    }
    size_t len = strlen(domain);
    while (len > 0 && domain[len - 1u] == '.') {
        len--;
    }
    if (len == 0 || len >= 256u) {
        return true;
    }

    char lower[256];
    for (size_t i = 0; i < len; i++) {
        char ch = domain[i];
        lower[i] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + ('a' - 'A')) : ch;
    }
    lower[len] = '\0';

    /* IP literals are not public suffixes (handled separately as host-only) */
    if (is_ip_literal(lower)) {
        return false;
    }

    /* Any single-label domain (all TLDs like com, org, net, cn, io, etc.) */
    if (strchr(lower, '.') == NULL) {
        return true;
    }

    size_t n_psl = sizeof(k_multi_label_psl) / sizeof(k_multi_label_psl[0]);
    for (size_t i = 0; i < n_psl; i++) {
        if (strcmp(lower, k_multi_label_psl[i]) == 0) {
            return true;
        }
    }
    return false;
}

bool webr_cookie_jar_set(webr_cookie_jar_t *jar, const char *req_url,
                         const char *set_cookie, size_t len, bool from_js) {
    if (!jar || !req_url || !set_cookie || len == 0) {
        return false;
    }

    webr_parsed_url_t u;
    if (!webr_url_parse(req_url, NULL, &u)) {
        return false;
    }
    bool is_https = (strcmp(u.scheme, "https") == 0);
    bool is_http  = (strcmp(u.scheme, "http") == 0);
    if ((!is_http && !is_https) || u.host[0] == '\0') {
        webr_url_free(&u);
        return false;
    }

    /* Split first segment (name=value) from attributes */
    const char *semi      = (const char *)memchr(set_cookie, ';', len);
    const char *nv_ptr    = set_cookie;
    size_t      nv_len    = semi ? (size_t)(semi - set_cookie) : len;
    const char *eq        = (const char *)memchr(nv_ptr, '=', nv_len);
    if (!eq) {
        webr_url_free(&u);
        return false;
    }

    const char *name_ptr  = nv_ptr;
    size_t      name_len  = (size_t)(eq - nv_ptr);
    const char *val_ptr   = eq + 1u;
    size_t      val_len   = nv_len - name_len - 1u;

    trim_wsp(&name_ptr, &name_len);
    trim_wsp(&val_ptr, &val_len);

    if (name_len == 0 || name_len + val_len > WEBR_COOKIE_MAX_BYTES ||
        has_ctl_chars(name_ptr, name_len) || has_ctl_chars(val_ptr, val_len)) {
        webr_url_free(&u);
        return false;
    }

    /* Parse attributes */
    int64_t         now_sec      = webr_wall_sec();
    bool            has_max_age  = false;
    int64_t         max_age_sec  = 0;
    bool            has_expires  = false;
    int64_t         expires_sec  = 0;
    bool            has_domain   = false;
    char            attr_dom[256];
    attr_dom[0]                  = '\0';
    bool            has_path     = false;
    char            attr_path[1024];
    attr_path[0]                 = '\0';
    bool            secure       = false;
    bool            http_only    = false;
    webr_samesite_t same_site    = WEBR_SS_LAX;

    const char *p   = semi ? (semi + 1u) : (set_cookie + len);
    const char *end = set_cookie + len;

    while (p < end) {
        const char *next_semi = (const char *)memchr(p, ';', (size_t)(end - p));
        const char *av_ptr    = p;
        size_t      av_len    = next_semi ? (size_t)(next_semi - p) : (size_t)(end - p);
        p                     = next_semi ? (next_semi + 1u) : end;

        const char *aeq    = (const char *)memchr(av_ptr, '=', av_len);
        const char *aname  = av_ptr;
        size_t      an_len = aeq ? (size_t)(aeq - av_ptr) : av_len;
        const char *aval   = aeq ? (aeq + 1u) : "";
        size_t      av_vlen = aeq ? (av_len - an_len - 1u) : 0u;

        trim_wsp(&aname, &an_len);
        trim_wsp(&aval, &av_vlen);
        if (an_len == 0) {
            continue;
        }

        if (ascii_ieq_n(aname, an_len, "Expires")) {
            int64_t parsed_sec = 0;
            if (parse_cookie_date(aval, av_vlen, &parsed_sec)) {
                has_expires = true;
                expires_sec = parsed_sec;
            }
        } else if (ascii_ieq_n(aname, an_len, "Max-Age")) {
            int64_t ma = 0;
            if (parse_max_age(aval, av_vlen, &ma)) {
                has_max_age = true;
                max_age_sec = ma;
            }
        } else if (ascii_ieq_n(aname, an_len, "Domain")) {
            if (av_vlen > 0 && aval[0] == '.') {
                aval++;
                av_vlen--;
            }
            if (av_vlen > 0 && av_vlen < sizeof(attr_dom)) {
                for (size_t i = 0; i < av_vlen; i++) {
                    char ch     = aval[i];
                    attr_dom[i] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + ('a' - 'A')) : ch;
                }
                attr_dom[av_vlen] = '\0';
                has_domain        = true;
            }
        } else if (ascii_ieq_n(aname, an_len, "Path")) {
            if (av_vlen > 0 && aval[0] == '/' && av_vlen < sizeof(attr_path)) {
                memcpy(attr_path, aval, av_vlen);
                attr_path[av_vlen] = '\0';
                has_path           = true;
            }
        } else if (ascii_ieq_n(aname, an_len, "Secure")) {
            secure = true;
        } else if (ascii_ieq_n(aname, an_len, "HttpOnly")) {
            if (!from_js) {
                http_only = true;
            }
        } else if (ascii_ieq_n(aname, an_len, "SameSite")) {
            same_site = str_to_samesite(aval, av_vlen);
        }
    }

    /* Validate Secure / SameSite=None / __Secure- / __Host- */
    if (secure && !is_https) {
        webr_url_free(&u);
        return false;
    }
    if (same_site == WEBR_SS_NONE && !secure) {
        webr_url_free(&u);
        return false;
    }

    bool has_secure_prefix = (name_len >= 9u && memcmp(name_ptr, "__Secure-", 9u) == 0);
    bool has_host_prefix   = (name_len >= 7u && memcmp(name_ptr, "__Host-", 7u) == 0);

    if (has_secure_prefix && (!secure || !is_https)) {
        webr_url_free(&u);
        return false;
    }
    if (has_host_prefix) {
        if (!secure || !is_https || has_domain || !has_path || strcmp(attr_path, "/") != 0) {
            webr_url_free(&u);
            return false;
        }
    }

    /* Domain validation & PSL check (RFC 6265 §5.3 step 5 & 6) */
    char final_dom[256];
    bool host_only = true;

    if (has_domain) {
        if (webr_cookie_is_public_suffix(attr_dom)) {
            if (strcmp(attr_dom, u.host) == 0) {
                /* Request host is itself a public suffix (e.g. localhost): treat as host-only */
                (void)snprintf(final_dom, sizeof(final_dom), "%s", u.host);
                host_only = true;
            } else {
                webr_url_free(&u);
                return false;
            }
        } else if (is_ip_literal(u.host)) {
            if (strcmp(attr_dom, u.host) != 0) {
                webr_url_free(&u);
                return false;
            }
            (void)snprintf(final_dom, sizeof(final_dom), "%s", u.host);
            host_only = true;
        } else {
            if (!cookie_domain_matches(u.host, attr_dom, false)) {
                webr_url_free(&u);
                return false;
            }
            (void)snprintf(final_dom, sizeof(final_dom), "%s", attr_dom);
            host_only = false;
        }
    } else {
        (void)snprintf(final_dom, sizeof(final_dom), "%s", u.host);
        host_only = true;
    }

    /* Path */
    char final_path[1024];
    if (has_path) {
        (void)snprintf(final_path, sizeof(final_path), "%s", attr_path);
    } else {
        compute_default_path(u.path, final_path, sizeof(final_path));
    }

    /* Expiry: Max-Age takes precedence over Expires */
    bool    persistent = false;
    int64_t expiry_sec = 0;
    if (has_max_age) {
        persistent = true;
        if (max_age_sec <= 0) {
            expiry_sec = 0;
        } else if (max_age_sec > INT64_MAX - now_sec) {
            expiry_sec = INT64_MAX;
        } else {
            expiry_sec = now_sec + max_age_sec;
        }
    } else if (has_expires) {
        persistent = true;
        expiry_sec = expires_sec;
    }

    bool ok = jar_store_cookie(jar,
                               name_ptr, name_len,
                               val_ptr, val_len,
                               final_dom, strlen(final_dom),
                               final_path, strlen(final_path),
                               expiry_sec, persistent,
                               host_only, secure, http_only,
                               same_site, from_js, now_sec);
    webr_url_free(&u);
    return ok;
}

bool webr_cookie_jar_build_header(webr_cookie_jar_t *jar, const char *req_url,
                                  bool for_js, bool is_same_site, bool is_top_level_nav,
                                  webr_sbuf_t *out_header) {
    if (!jar || !req_url || !out_header) {
        return false;
    }
    webr_sbuf_clear(out_header);

    webr_parsed_url_t u;
    if (!webr_url_parse(req_url, NULL, &u)) {
        return false;
    }
    bool is_https = (strcmp(u.scheme, "https") == 0);
    bool is_http  = (strcmp(u.scheme, "http") == 0);
    if ((!is_http && !is_https) || u.host[0] == '\0') {
        webr_url_free(&u);
        return false;
    }

    int64_t now_sec = webr_wall_sec();
    jar_purge_expired(jar, now_sec);

    if (jar->count == 0) {
        webr_url_free(&u);
        return true;
    }

    webr_cookie_t **matches = (webr_cookie_t **)malloc(jar->count * sizeof(webr_cookie_t *));
    if (!matches) {
        webr_url_free(&u);
        return false;
    }
    size_t match_cnt = 0;

    for (webr_cookie_t *c = jar->head; c != NULL; c = c->next) {
        if (!cookie_domain_matches(u.host, c->domain, c->host_only)) {
            continue;
        }
        if (!cookie_path_matches(u.path, c->path)) {
            continue;
        }
        if (c->secure && !is_https) {
            continue;
        }
        if (for_js && c->http_only) {
            continue;
        }
        if (!for_js && !is_same_site) {
            if (c->same_site == WEBR_SS_STRICT) {
                continue;
            }
            if (c->same_site == WEBR_SS_LAX && !is_top_level_nav) {
                continue;
            }
        }
        matches[match_cnt++] = c;
    }

    if (match_cnt > 1u) {
        qsort(matches, match_cnt, sizeof(webr_cookie_t *), compare_matched_cookies);
    }

    bool     ok        = true;
    uint64_t touch_seq = ++jar->access_seq;
    for (size_t i = 0; i < match_cnt; i++) {
        webr_cookie_t *c = matches[i];
        c->last_access_seq = touch_seq;
        if (i > 0 && !webr_sbuf_append(out_header, "; ", 2u)) {
            ok = false;
            break;
        }
        if (!webr_sbuf_append(out_header, c->name, c->name_len) ||
            !webr_sbuf_append_char(out_header, '=') ||
            !webr_sbuf_append(out_header, c->value, c->value_len)) {
            ok = false;
            break;
        }
    }

    free(matches);
    webr_url_free(&u);
    return ok;
}

webr_status_t webr_cookie_jar_export_json(webr_cookie_jar_t *jar, bool include_secrets, webr_buf_t *out_json) {
    if (!jar || !out_json) {
        return WEBR_ERR_INVALID_ARG;
    }
    out_json->data = NULL;
    out_json->len  = 0;

    int64_t now_sec = webr_wall_sec();
    jar_purge_expired(jar, now_sec);

    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) {
        return WEBR_ERR_OOM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(doc);
    yyjson_mut_val *arr  = yyjson_mut_arr(doc);
    yyjson_mut_doc_set_root(doc, root);

    for (webr_cookie_t *c = jar->head; c != NULL; c = c->next) {
        yyjson_mut_val *obj = yyjson_mut_obj(doc);
        yyjson_mut_obj_add_strn(doc, obj, "name", c->name, c->name_len);
        if (include_secrets) {
            yyjson_mut_obj_add_strn(doc, obj, "value", c->value, c->value_len);
        } else {
            yyjson_mut_obj_add_str(doc, obj, "value", "[REDACTED]");
            yyjson_mut_obj_add_bool(doc, obj, "redacted", true);
        }
        yyjson_mut_obj_add_strn(doc, obj, "domain", c->domain, c->domain_len);
        yyjson_mut_obj_add_strn(doc, obj, "path", c->path, c->path_len);
        yyjson_mut_obj_add_bool(doc, obj, "persistent", c->persistent);
        if (c->persistent) {
            yyjson_mut_obj_add_sint(doc, obj, "expires", c->expiry_sec);
        }
        yyjson_mut_obj_add_bool(doc, obj, "host_only", c->host_only);
        yyjson_mut_obj_add_bool(doc, obj, "secure", c->secure);
        yyjson_mut_obj_add_bool(doc, obj, "http_only", c->http_only);
        yyjson_mut_obj_add_str(doc, obj, "same_site", samesite_to_str(c->same_site));
        yyjson_mut_arr_add_val(arr, obj);
    }

    yyjson_mut_obj_add_val(doc, root, "cookies", arr);

    size_t out_len = 0;
    char  *str     = yyjson_mut_write(doc, 0, &out_len);
    yyjson_mut_doc_free(doc);
    if (!str) {
        return WEBR_ERR_OOM;
    }

    out_json->data = str;
    out_json->len  = out_len;
    return WEBR_OK;
}

webr_status_t webr_cookie_jar_import_json(webr_cookie_jar_t *jar, const char *json, size_t len) {
    if (!jar || !json || len == 0) {
        return WEBR_ERR_INVALID_ARG;
    }

    yyjson_doc *doc = yyjson_read(json, len, 0);
    if (!doc) {
        return WEBR_ERR_INVALID_ARG;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    yyjson_val *arr  = NULL;
    if (yyjson_is_arr(root)) {
        arr = root;
    } else if (yyjson_is_obj(root)) {
        arr = yyjson_obj_get(root, "cookies");
    }
    if (!arr || !yyjson_is_arr(arr)) {
        yyjson_doc_free(doc);
        return WEBR_ERR_INVALID_ARG;
    }

    int64_t      now_sec = webr_wall_sec();
    size_t       idx     = 0;
    size_t       max_idx = 0;
    yyjson_val  *item    = NULL;

    yyjson_arr_foreach(arr, idx, max_idx, item) {
        if (!yyjson_is_obj(item)) {
            continue;
        }
        yyjson_val *v_redacted = yyjson_obj_get(item, "redacted");
        if (v_redacted && yyjson_get_bool(v_redacted)) {
            continue;
        }
        yyjson_val *v_name   = yyjson_obj_get(item, "name");
        yyjson_val *v_value  = yyjson_obj_get(item, "value");
        yyjson_val *v_domain = yyjson_obj_get(item, "domain");
        yyjson_val *v_path   = yyjson_obj_get(item, "path");

        if (!yyjson_is_str(v_name) || !yyjson_is_str(v_value) || !yyjson_is_str(v_domain)) {
            continue;
        }

        const char *name   = yyjson_get_str(v_name);
        size_t      nlen   = yyjson_get_len(v_name);
        const char *value  = yyjson_get_str(v_value);
        size_t      vlen   = yyjson_get_len(v_value);
        const char *domain = yyjson_get_str(v_domain);
        size_t      dlen   = yyjson_get_len(v_domain);
        const char *path   = yyjson_is_str(v_path) ? yyjson_get_str(v_path) : "/";
        size_t      plen   = yyjson_is_str(v_path) ? yyjson_get_len(v_path) : 1u;

        if (nlen == 0 || dlen == 0 || dlen >= 256u || plen == 0 || path[0] != '/') {
            continue;
        }

        char dom_lower[256];
        size_t dstart = (domain[0] == '.') ? 1u : 0u;
        size_t out_dlen = dlen - dstart;
        if (out_dlen == 0) {
            continue;
        }
        for (size_t i = 0; i < out_dlen; i++) {
            char ch      = domain[dstart + i];
            dom_lower[i] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + ('a' - 'A')) : ch;
        }
        dom_lower[out_dlen] = '\0';

        yyjson_val *v_host_only  = yyjson_obj_get(item, "host_only");
        yyjson_val *v_secure     = yyjson_obj_get(item, "secure");
        yyjson_val *v_http_only  = yyjson_obj_get(item, "http_only");
        yyjson_val *v_persistent = yyjson_obj_get(item, "persistent");
        yyjson_val *v_expires    = yyjson_obj_get(item, "expires");
        yyjson_val *v_samesite   = yyjson_obj_get(item, "same_site");

        bool host_only = yyjson_is_bool(v_host_only) ? yyjson_get_bool(v_host_only) : true;
        bool secure    = yyjson_is_bool(v_secure) ? yyjson_get_bool(v_secure) : false;
        bool http_only = yyjson_is_bool(v_http_only) ? yyjson_get_bool(v_http_only) : false;

        if (!host_only && webr_cookie_is_public_suffix(dom_lower)) {
            continue;
        }

        bool    persistent = false;
        int64_t expiry_sec = 0;
        if (yyjson_is_int(v_expires)) {
            expiry_sec = yyjson_get_sint(v_expires);
            persistent = yyjson_is_bool(v_persistent) ? yyjson_get_bool(v_persistent) : true;
        } else if (yyjson_is_bool(v_persistent)) {
            persistent = yyjson_get_bool(v_persistent);
        }

        webr_samesite_t same_site = WEBR_SS_LAX;
        if (yyjson_is_str(v_samesite)) {
            same_site = str_to_samesite(yyjson_get_str(v_samesite), yyjson_get_len(v_samesite));
        }

        (void)jar_store_cookie(jar,
                               name, nlen,
                               value, vlen,
                               dom_lower, out_dlen,
                               path, plen,
                               expiry_sec, persistent,
                               host_only, secure, http_only,
                               same_site, false, now_sec);
    }

    yyjson_doc_free(doc);
    return WEBR_OK;
}
