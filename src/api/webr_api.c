#include "webr/webr.h"
#include "base/webr_base.h"
#include "loop/webr_loop.h"
#include "net/webr_net.h"
#include "dom/webr_dom.h"
#include "semantic/webr_semantic.h"
#include "js/webr_js.h"
#include "action/webr_action.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yyjson.h>

/* ==========================================================================
 * Constants & Defaults (RFC-0001 §4, RFC-0004 §3.2)
 * ========================================================================== */

#define WEBR_VERSION_STR              "0.1.0"
#define WEBR_DEFAULT_USER_AGENT       "WebR/0.1 (AI Agent Web Runtime)"
#define WEBR_DEFAULT_JS_MEM_LIMIT     ((size_t)32u * 1024u * 1024u)
#define WEBR_DEFAULT_DOC_MEM_LIMIT    ((size_t)24u * 1024u * 1024u)
#define WEBR_DEFAULT_SESSION_LIMIT    ((size_t)8u * 1024u * 1024u)
#define WEBR_DEFAULT_STORAGE_ORIGIN   ((size_t)5u * 1024u * 1024u)
#define WEBR_DEFAULT_JS_STACK_SIZE    ((size_t)512u * 1024u)
#define WEBR_DEFAULT_TIMEOUT_MS       15000u
#define WEBR_DEFAULT_MAX_SNAP_NODES   512u
#define WEBR_DEFAULT_MAX_SNAP_TEXT    16000u
#define WEBR_MAX_FEED_BYTES           ((size_t)4u * 1024u * 1024u)
#define WEBR_MAX_EXT_STYLESHEETS      8u
#define WEBR_EXT_CSS_TIMEOUT_CAP_MS   3000u
#define WEBR_MAX_JS_REDIRECTS         5u
#define WEBR_DEFAULT_VIEWPORT_WIDTH   1280u
#define WEBR_DEFAULT_VIEWPORT_HEIGHT  800u

/* ==========================================================================
 * Internal Handle Structs
 * ========================================================================== */

struct webr_engine {
    char             *user_agent;
    char             *ca_bundle_path;
    char             *proxy_url;
    bool              block_private_ips;
    size_t            default_js_mem_limit;
    size_t            default_doc_mem_limit;
    uint32_t          default_timeout_ms;
    webr_host_hooks_t host_hooks;
    bool              has_host_hooks;
};

typedef struct webr_identity_grant {
    char                      **origins;
    size_t                      origin_count;
    webr_http_header_t         *headers;
    size_t                      header_count;
    bool                        redact_from_js;
    bool                        redact_from_apir;
    struct webr_identity_grant *next;
} webr_identity_grant_t;

struct webr_session {
    webr_engine_t         *engine;
    webr_budget_t          session_budget;
    webr_err_state_t       err;
    webr_loop_t           *loop;
    webr_cookie_jar_t     *cookies;
    webr_storage_t        *local_storage;
    webr_net_client_t     *net;
    webr_identity_grant_t *grants;
};

struct webr_page {
    webr_session_t  *session;
    webr_document_t *doc;
    webr_snapshot_t *last_snap;
    char             last_snap_mode[32];
    char            *url;
    int32_t          http_status;
    uint8_t          tier;
    bool             is_feed;
    char            *feed_xml;
    size_t           feed_xml_len;
    uint16_t         next_doc_seq;

    webr_budget_t    storage_budget;
    webr_storage_t  *session_storage;

    /* Lazy Tier 1 QuickJS-NG host runtime (NULL in Tier 0) */
    webr_js_ctx_t   *js_ctx;
};

/* ==========================================================================
 * Small C11 String & ASCII Helpers
 * ========================================================================== */

static char *api_strndup(const char *s, size_t len) {
    if (!s && len > 0) {
        return NULL;
    }
    char *copy = (char *)malloc(len + 1u);
    if (!copy) {
        return NULL;
    }
    if (len > 0) {
        memcpy(copy, s, len);
    }
    copy[len] = '\0';
    return copy;
}

static char *api_strdup(const char *s) {
    return s ? api_strndup(s, strlen(s)) : NULL;
}

static bool api_is_ws(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

static bool api_ascii_ieq(const char *a, size_t a_len, const char *b) {
    size_t b_len = strlen(b);
    if (a_len != b_len) {
        return false;
    }
    for (size_t i = 0; i < a_len; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return false;
        }
    }
    return true;
}

static bool api_ascii_icontains(const char *hay, size_t hay_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) {
        return true;
    }
    if (!hay || hay_len < nlen) {
        return false;
    }
    size_t limit = hay_len - nlen;
    for (size_t i = 0; i <= limit; i++) {
        bool match = true;
        for (size_t j = 0; j < nlen; j++) {
            if (tolower((unsigned char)hay[i + j]) != tolower((unsigned char)needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

static bool api_rel_has_token(webr_str_view_t rel, const char *token) {
    if (!rel.ptr || rel.len == 0) {
        return false;
    }
    size_t pos = 0;
    while (pos < rel.len) {
        while (pos < rel.len && api_is_ws((unsigned char)rel.ptr[pos])) {
            pos++;
        }
        size_t start = pos;
        while (pos < rel.len && !api_is_ws((unsigned char)rel.ptr[pos])) {
            pos++;
        }
        if (pos > start && api_ascii_ieq(rel.ptr + start, pos - start, token)) {
            return true;
        }
    }
    return false;
}

static char *api_canonicalize_url(const char *raw_url) {
    const char *input = (raw_url && raw_url[0] != '\0') ? raw_url : "about:blank";
    webr_parsed_url_t parsed;
    memset(&parsed, 0, sizeof(parsed));

    char *out = NULL;
    if (webr_url_parse(input, NULL, &parsed) && parsed.href && parsed.href[0] != '\0') {
        out = api_strdup(parsed.href);
    } else {
        out = api_strdup(input);
    }
    webr_url_free(&parsed);
    return out;
}

static void grant_free(webr_identity_grant_t *g) {
    if (!g) {
        return;
    }
    for (size_t i = 0; i < g->origin_count; i++) {
        free(g->origins[i]);
    }
    free(g->origins);
    for (size_t i = 0; i < g->header_count; i++) {
        free(g->headers[i].name);
        free(g->headers[i].value);
    }
    free(g->headers);
    free(g);
}

static const char *esc_reason_str(webr_escalation_reason_t reason) {
    switch (reason) {
        case WEBR_ESC_CHALLENGE:   return "WEBR_ESC_CHALLENGE";
        case WEBR_ESC_CANVAS_UI:   return "WEBR_ESC_CANVAS_UI";
        case WEBR_ESC_AUTH_POPUP:  return "WEBR_ESC_AUTH_POPUP";
        case WEBR_ESC_MISSING_API: return "WEBR_ESC_MISSING_API";
        case WEBR_ESC_JS_CRASH:    return "WEBR_ESC_JS_CRASH";
        case WEBR_ESC_NONE:
        default:                   return "WEBR_ESC_NONE";
    }
}

static void session_emit_telemetry(webr_session_t *sess, const char *event_name,
                                   const char *payload_json, size_t payload_len) {
    if (!sess || !sess->engine || !sess->engine->has_host_hooks ||
        !sess->engine->host_hooks.on_telemetry || !event_name) {
        return;
    }
    sess->engine->host_hooks.on_telemetry(
        sess->engine->host_hooks.user_data,
        event_name,
        payload_json ? payload_json : "{}",
        payload_json ? payload_len : 2u);
}

static void session_emit_nav_telemetry(webr_session_t *sess, const char *url,
                                       int32_t http_status, uint8_t tier,
                                       webr_status_t st) {
    if (!sess || !sess->engine || !sess->engine->has_host_hooks ||
        !sess->engine->host_hooks.on_telemetry) {
        return;
    }
    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!jdoc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(jdoc);
    yyjson_mut_doc_set_root(jdoc, root);
    yyjson_mut_obj_add_strcpy(jdoc, root, "url", url ? url : "");
    yyjson_mut_obj_add_sint(jdoc, root, "http_status", (int64_t)http_status);
    yyjson_mut_obj_add_uint(jdoc, root, "tier", (uint64_t)tier);
    yyjson_mut_obj_add_sint(jdoc, root, "status", (int64_t)st);
    size_t jlen = 0;
    char  *jstr = yyjson_mut_write(jdoc, 0, &jlen);
    yyjson_mut_doc_free(jdoc);
    if (jstr) {
        session_emit_telemetry(sess, "navigation", jstr, jlen);
        free(jstr);
    }
}

static void session_emit_esc_telemetry(webr_session_t *sess, const char *url,
                                       webr_escalation_reason_t reason,
                                       int32_t http_status, const char *detail) {
    if (!sess || !sess->engine || !sess->engine->has_host_hooks ||
        !sess->engine->host_hooks.on_telemetry) {
        return;
    }
    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!jdoc) {
        return;
    }
    yyjson_mut_val *root = yyjson_mut_obj(jdoc);
    yyjson_mut_doc_set_root(jdoc, root);
    yyjson_mut_obj_add_strcpy(jdoc, root, "url", url ? url : "");
    yyjson_mut_obj_add_str(jdoc, root, "reason", esc_reason_str(reason));
    yyjson_mut_obj_add_sint(jdoc, root, "http_status", (int64_t)http_status);
    yyjson_mut_obj_add_strcpy(jdoc, root, "detail", detail ? detail : "");
    size_t jlen = 0;
    char  *jstr = yyjson_mut_write(jdoc, 0, &jlen);
    yyjson_mut_doc_free(jdoc);
    if (jstr) {
        session_emit_telemetry(sess, "escalation", jstr, jlen);
        free(jstr);
    }
}

static bool header_list_contains(const webr_http_header_t *list, size_t count, const char *name) {
    if (!list || !name) {
        return false;
    }
    size_t nlen = strlen(name);
    for (size_t i = 0; i < count; i++) {
        if (list[i].name && api_ascii_ieq(list[i].name, strlen(list[i].name), name) &&
            nlen == strlen(list[i].name)) {
            return true;
        }
    }
    return false;
}

static bool grant_matches_origin(const webr_identity_grant_t *g, const char *origin) {
    if (!g || !origin || origin[0] == '\0') {
        return false;
    }
    for (size_t i = 0; i < g->origin_count; i++) {
        if (g->origins[i] && strcmp(g->origins[i], origin) == 0) {
            return true;
        }
    }
    return false;
}

/* Builds a borrowed header array merging base headers with matching origin-scoped grant headers.
 * Caller only free()s *out_headers (strings are borrowed from base / session->grants). */
static webr_status_t session_merge_grant_headers(const webr_session_t *sess, const char *url,
                                                 const webr_http_header_t *base, size_t base_count,
                                                 webr_http_header_t **out_headers, size_t *out_count) {
    *out_headers = NULL;
    *out_count   = 0;
    if (!sess || !sess->grants || !url || url[0] == '\0') {
        return WEBR_OK;
    }

    webr_sbuf_t origin;
    webr_sbuf_init(&origin, NULL);
    if (!webr_url_extract_origin(url, &origin) || !origin.data || origin.len == 0) {
        webr_sbuf_free(&origin);
        return WEBR_OK;
    }

    size_t extra_cap = 0;
    for (const webr_identity_grant_t *g = sess->grants; g; g = g->next) {
        if (grant_matches_origin(g, origin.data)) {
            extra_cap += g->header_count;
        }
    }
    if (extra_cap == 0) {
        webr_sbuf_free(&origin);
        return WEBR_OK;
    }

    webr_http_header_t *merged = (webr_http_header_t *)malloc((base_count + extra_cap) * sizeof(*merged));
    if (!merged) {
        webr_sbuf_free(&origin);
        return WEBR_ERR_OOM;
    }

    size_t n = 0;
    for (size_t i = 0; i < base_count; i++) {
        merged[n++] = base[i];
    }
    for (const webr_identity_grant_t *g = sess->grants; g; g = g->next) {
        if (!grant_matches_origin(g, origin.data)) {
            continue;
        }
        for (size_t i = 0; i < g->header_count; i++) {
            if (!header_list_contains(merged, n, g->headers[i].name)) {
                merged[n++] = g->headers[i];
            }
        }
    }

    webr_sbuf_free(&origin);
    *out_headers = merged;
    *out_count   = n;
    return WEBR_OK;
}

static const char *match_challenge_marker(const char *s, size_t len) {
    static const char *const k_markers[] = {
        "cf-turnstile",
        "challenges.cloudflare.com",
        "g-recaptcha",
        "hcaptcha.com",
        "altcha-widget"
    };
    if (!s || len == 0) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(k_markers) / sizeof(k_markers[0]); i++) {
        if (api_ascii_icontains(s, len, k_markers[i])) {
            return k_markers[i];
        }
    }
    return NULL;
}

static const char *doc_detect_challenge(const webr_document_t *doc) {
    if (!doc || !doc->lxb_doc) {
        return NULL;
    }
    lxb_dom_node_t *cur = lxb_dom_interface_node(doc->lxb_doc);
    while (cur) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_dom_element_t *el = lxb_dom_interface_element(cur);
            size_t tag_len = 0;
            const lxb_char_t *tag_name = lxb_dom_element_qualified_name(el, &tag_len);
            if (tag_name && tag_len > 0) {
                const char *m = match_challenge_marker((const char *)tag_name, tag_len);
                if (m) {
                    return m;
                }
            }
            static const char *const k_attrs[] = { "id", "class", "src", "action", "data-sitekey" };
            for (size_t i = 0; i < sizeof(k_attrs) / sizeof(k_attrs[0]); i++) {
                webr_str_view_t av = webr_dom_get_attr(el, k_attrs[i]);
                if (av.ptr && av.len > 0) {
                    const char *m = match_challenge_marker(av.ptr, av.len);
                    if (m) {
                        return m;
                    }
                }
            }
        } else if (cur->type == LXB_DOM_NODE_TYPE_TEXT) {
            size_t tlen = 0;
            const lxb_char_t *tptr = lxb_dom_node_text_content(cur, &tlen);
            if (tptr && tlen > 0) {
                const char *m = match_challenge_marker((const char *)tptr, tlen);
                if (m) {
                    return m;
                }
            }
        }

        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur && !cur->next) {
                cur = cur->parent;
            }
            if (cur) {
                cur = cur->next;
            }
        }
    }
    return NULL;
}

static bool doc_detect_canvas_ui(const webr_document_t *doc) {
    if (!doc || !doc->lxb_doc) {
        return false;
    }
    bool   has_canvas    = false;
    size_t visible_chars = 0;
    lxb_dom_node_t *cur  = lxb_dom_interface_node(doc->lxb_doc);
    while (cur) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_tag_id_t tag = lxb_dom_node_tag_id(cur);
            if (tag == LXB_TAG_SCRIPT || tag == LXB_TAG_STYLE ||
                tag == LXB_TAG_NOSCRIPT || tag == LXB_TAG_TEMPLATE || tag == LXB_TAG_HEAD) {
                while (cur && !cur->next) {
                    cur = cur->parent;
                }
                if (cur) {
                    cur = cur->next;
                }
                continue;
            }
            if (tag == LXB_TAG_CANVAS) {
                has_canvas = true;
            }
        } else if (cur->type == LXB_DOM_NODE_TYPE_TEXT && visible_chars < 64u) {
            size_t tlen = 0;
            const lxb_char_t *tptr = lxb_dom_node_text_content(cur, &tlen);
            for (size_t i = 0; i < tlen && visible_chars < 64u; i++) {
                if (!api_is_ws((unsigned char)tptr[i])) {
                    visible_chars++;
                }
            }
        }

        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur && !cur->next) {
                cur = cur->parent;
            }
            if (cur) {
                cur = cur->next;
            }
        }
    }
    return has_canvas && visible_chars < 64u;
}

/* ==========================================================================
 * Lazy Tier-1 QuickJS-NG Host Runtime Lifecycle
 * ========================================================================== */

static void page_on_url_changed(void *page_ud, const char *new_url) {
    webr_page_t *page = (webr_page_t *)page_ud;
    if (!page || !new_url || new_url[0] == '\0') {
        return;
    }
    char *copy = api_strdup(new_url);
    if (!copy) {
        return;
    }
    free(page->url);
    page->url = copy;
}

static void page_destroy_js(webr_page_t *page) {
    if (!page) {
        return;
    }
    if (page->js_ctx) {
        webr_js_destroy(page->js_ctx);
        page->js_ctx = NULL;
    }
}

static webr_status_t ensure_js_booted(webr_page_t *page) {
    if (!page) {
        return WEBR_ERR_INVALID_ARG;
    }
    if (page->js_ctx) {
        page->tier = 1u;
        return WEBR_OK;
    }
    if (!page->doc) {
        webr_status_t bst = webr_page_load_html(page, "", 0u,
                                                page->url ? page->url : "about:blank");
        if (bst != WEBR_OK) {
            return bst;
        }
    }

    webr_session_t *sess = page->session;
    webr_engine_t  *eng  = sess->engine;

    webr_js_host_env_t env;
    memset(&env, 0, sizeof(env));
    env.doc               = page->doc;
    env.loop              = sess->loop;
    env.net               = sess->net;
    env.cookies           = sess->cookies;
    env.local_storage     = sess->local_storage;
    env.session_storage   = page->session_storage;
    env.host_hooks        = eng->has_host_hooks ? &eng->host_hooks : NULL;
    env.user_agent        = eng->user_agent;
    env.page_url          = page->url ? page->url : "about:blank";
    env.mem_limit_bytes   = (eng->default_js_mem_limit > 0)
                                ? eng->default_js_mem_limit
                                : WEBR_DEFAULT_JS_MEM_LIMIT;
    env.stack_limit_bytes = WEBR_DEFAULT_JS_STACK_SIZE;
    env.exec_timeout_ms   = (eng->default_timeout_ms > 0)
                                ? eng->default_timeout_ms
                                : WEBR_DEFAULT_TIMEOUT_MS;
    env.viewport_width    = WEBR_DEFAULT_VIEWPORT_WIDTH;
    env.viewport_height   = WEBR_DEFAULT_VIEWPORT_HEIGHT;
    env.page_ud           = page;
    env.on_url_changed    = page_on_url_changed;

    page->js_ctx = webr_js_create(&env, &sess->err);
    if (!page->js_ctx) {
        webr_status_t cur_code = webr_err_get(&sess->err)->code;
        if (cur_code == WEBR_OK) {
            webr_err_set(&sess->err, WEBR_ERR_OOM, "failed to create Tier-1 JS runtime");
            cur_code = WEBR_ERR_OOM;
        }
        return cur_code;
    }
    page->tier = 1u;
    return WEBR_OK;
}

/* ==========================================================================
 * Page Content Reset & Feed / Stylesheet Helpers
 * ========================================================================== */

static uint16_t page_alloc_doc_seq(webr_page_t *page) {
    if (++page->next_doc_seq == 0) {
        page->next_doc_seq = 1u;
    }
    return page->next_doc_seq;
}

static void page_reset_content(webr_page_t *page) {
    if (!page) {
        return;
    }
    /* RFC-0002 §4.1: always tear down JSRuntime before freeing DOM & snapshots */
    page_destroy_js(page);

    if (page->last_snap) {
        webr_snapshot_destroy(page->last_snap);
        page->last_snap = NULL;
    }
    page->last_snap_mode[0] = '\0';

    if (page->doc) {
        webr_doc_destroy(page->doc);
        page->doc = NULL;
    }

    free(page->url);
    page->url = NULL;

    free(page->feed_xml);
    page->feed_xml     = NULL;
    page->feed_xml_len = 0;
    page->is_feed      = false;
    page->http_status  = 0;
    page->tier         = 0;
}

static bool ct_is_xml_feed(const char *ct) {
    if (!ct || ct[0] == '\0') {
        return false;
    }
    const char *semi = strchr(ct, ';');
    size_t      len  = semi ? (size_t)(semi - ct) : strlen(ct);
    const char *p    = ct;
    while (len > 0 && api_is_ws((unsigned char)*p)) {
        p++;
        len--;
    }
    while (len > 0 && api_is_ws((unsigned char)p[len - 1u])) {
        len--;
    }
    return api_ascii_icontains(p, len, "rss+xml") ||
           api_ascii_icontains(p, len, "atom+xml") ||
           api_ascii_icontains(p, len, "rdf+xml") ||
           api_ascii_ieq(p, len, "text/xml") ||
           api_ascii_ieq(p, len, "application/xml");
}

static bool xml_has_feed_root(const char *buf, size_t len) {
    if (!buf || len == 0) {
        return false;
    }
    size_t pos = 0;
    if (len >= 3u && (unsigned char)buf[0] == 0xEFu &&
        (unsigned char)buf[1] == 0xBBu && (unsigned char)buf[2] == 0xBFu) {
        pos = 3u;
    }

    while (pos < len) {
        while (pos < len && api_is_ws((unsigned char)buf[pos])) {
            pos++;
        }
        if (pos >= len || buf[pos] != '<') {
            return false;
        }
        if (pos + 2u <= len && buf[pos + 1u] == '?') {
            pos += 2u;
            while (pos + 2u <= len && memcmp(buf + pos, "?>", 2u) != 0) {
                pos++;
            }
            pos = (pos + 2u <= len) ? (pos + 2u) : len;
            continue;
        }
        if (pos + 4u <= len && memcmp(buf + pos, "<!--", 4u) == 0) {
            pos += 4u;
            while (pos + 3u <= len && memcmp(buf + pos, "-->", 3u) != 0) {
                pos++;
            }
            pos = (pos + 3u <= len) ? (pos + 3u) : len;
            continue;
        }
        if (pos + 2u <= len && buf[pos + 1u] == '!') {
            pos += 2u;
            while (pos < len && buf[pos] != '>') {
                pos++;
            }
            if (pos < len) {
                pos++;
            }
            continue;
        }

        /* First root element open tag */
        pos++; /* skip '<' */
        while (pos < len && api_is_ws((unsigned char)buf[pos])) {
            pos++;
        }
        size_t start = pos;
        while (pos < len && !api_is_ws((unsigned char)buf[pos]) &&
               buf[pos] != '>' && buf[pos] != '/') {
            pos++;
        }
        size_t      tlen = pos - start;
        const char *tag  = buf + start;
        /* Strip optional XML namespace prefix (e.g. rdf:RDF -> RDF) */
        for (size_t i = 0; i < tlen; i++) {
            if (tag[i] == ':') {
                tag  += i + 1u;
                tlen -= i + 1u;
                break;
            }
        }
        return api_ascii_ieq(tag, tlen, "rss") ||
               api_ascii_ieq(tag, tlen, "feed") ||
               api_ascii_ieq(tag, tlen, "urlset") ||
               api_ascii_ieq(tag, tlen, "sitemapindex") ||
               api_ascii_ieq(tag, tlen, "rdf");
    }
    return false;
}

static webr_status_t page_load_external_stylesheets(webr_page_t *page, webr_document_t *doc,
                                                    const char *base_url, uint64_t nav_deadline_ms) {
    if (!page || !doc || !doc->lxb_doc || !base_url || base_url[0] == '\0') {
        return WEBR_OK;
    }

    char  *fetched_urls[WEBR_MAX_EXT_STYLESHEETS];
    size_t fetched_count = 0;

    lxb_dom_node_t *cur = lxb_dom_interface_node(doc->lxb_doc);
    while (cur && fetched_count < WEBR_MAX_EXT_STYLESHEETS) {
        if (cur->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_tag_id_t tag = lxb_dom_node_tag_id(cur);
            if (tag == LXB_TAG_TEMPLATE) {
                while (cur && !cur->next) {
                    cur = cur->parent;
                }
                if (cur) {
                    cur = cur->next;
                }
                continue;
            }

            if (tag == LXB_TAG_LINK) {
                lxb_dom_element_t *el   = lxb_dom_interface_element(cur);
                webr_str_view_t    rel  = webr_dom_get_attr(el, "rel");
                webr_str_view_t    href = webr_dom_get_attr(el, "href");
                webr_str_view_t    med  = webr_dom_get_attr(el, "media");

                bool skip_media = (med.ptr && med.len > 0 &&
                                   api_ascii_ieq(med.ptr, med.len, "print"));

                if (!skip_media && href.ptr && href.len > 0 &&
                    api_rel_has_token(rel, "stylesheet") &&
                    !api_rel_has_token(rel, "alternate")) {
                    size_t hs = 0;
                    size_t he = href.len;
                    while (hs < he && api_is_ws((unsigned char)href.ptr[hs])) {
                        hs++;
                    }
                    while (he > hs && api_is_ws((unsigned char)href.ptr[he - 1u])) {
                        he--;
                    }
                    if (he > hs) {
                        char *raw_href = api_strndup(href.ptr + hs, he - hs);
                        if (raw_href) {
                            webr_parsed_url_t css_u;
                            memset(&css_u, 0, sizeof(css_u));
                            bool parsed_ok = webr_url_parse(raw_href, base_url, &css_u);
                            free(raw_href);

                            if (parsed_ok && css_u.href &&
                                (strcmp(css_u.scheme, "http") == 0 ||
                                 strcmp(css_u.scheme, "https") == 0) &&
                                webr_url_same_origin(base_url, css_u.href)) {
                                bool dup = false;
                                for (size_t i = 0; i < fetched_count; i++) {
                                    if (strcmp(fetched_urls[i], css_u.href) == 0) {
                                        dup = true;
                                        break;
                                    }
                                }

                                if (!dup) {
                                    uint64_t now_ms = webr_now_ms();
                                    uint32_t css_to = WEBR_EXT_CSS_TIMEOUT_CAP_MS;
                                    if (nav_deadline_ms > 0) {
                                        if (now_ms >= nav_deadline_ms) {
                                            webr_url_free(&css_u);
                                            break;
                                        }
                                        uint64_t rem = nav_deadline_ms - now_ms;
                                        if (rem < css_to) {
                                            css_to = (uint32_t)rem;
                                        }
                                    }

                                    char *url_copy = api_strdup(css_u.href);
                                    if (url_copy) {
                                        fetched_urls[fetched_count++] = url_copy;

                                        webr_http_req_t css_req;
                                        memset(&css_req, 0, sizeof(css_req));
                                        css_req.method           = "GET";
                                        css_req.url              = url_copy;
                                        css_req.max_resp_bytes   = WEBR_NET_MAX_CSS_BYTES;
                                        css_req.timeout_ms       = css_to;
                                        css_req.follow_redirects = true;
                                        css_req.is_top_level_nav = false;
                                        css_req.send_cookies     = true;

                                        webr_http_resp_t css_resp;
                                        memset(&css_resp, 0, sizeof(css_resp));
                                        webr_status_t cst = webr_net_fetch_sync(
                                            page->session->net, &css_req, NULL, NULL, NULL, &css_resp);

                                        if (cst == WEBR_ERR_CANCELLED &&
                                            webr_loop_is_cancelled(page->session->loop)) {
                                            webr_http_resp_free(&css_resp);
                                            webr_url_free(&css_u);
                                            for (size_t i = 0; i < fetched_count; i++) {
                                                free(fetched_urls[i]);
                                            }
                                            return WEBR_ERR_CANCELLED;
                                        }

                                        if (cst == WEBR_OK &&
                                            css_resp.status_code >= 200 &&
                                            css_resp.status_code < 300 &&
                                            css_resp.body && css_resp.body_len > 0 &&
                                            css_resp.final_url &&
                                            webr_url_same_origin(base_url, css_resp.final_url)) {
                                            (void)webr_style_add_stylesheet(doc, css_resp.body,
                                                                            css_resp.body_len);
                                        } else {
                                            /* External stylesheet failures are non-fatal */
                                            webr_err_clear(&page->session->err);
                                        }
                                        webr_http_resp_free(&css_resp);
                                    }
                                }
                            }
                            webr_url_free(&css_u);
                        }
                    }
                }
            }
        }

        if (cur->first_child) {
            cur = cur->first_child;
        } else {
            while (cur && !cur->next) {
                cur = cur->parent;
            }
            if (cur) {
                cur = cur->next;
            }
        }
    }

    for (size_t i = 0; i < fetched_count; i++) {
        free(fetched_urls[i]);
    }
    return WEBR_OK;
}

typedef struct nav_stream_ctx {
    uint16_t         doc_seq;
    size_t           doc_mem_limit;
    webr_document_t *doc;
    bool             parse_started;
    bool             buffering_xml;
    webr_sbuf_t      xml_buf;
    webr_status_t    stream_err;
} nav_stream_ctx_t;

static bool nav_on_headers_cb(const webr_http_resp_t *resp_meta, void *ud) {
    nav_stream_ctx_t *ctx = (nav_stream_ctx_t *)ud;
    if (!resp_meta || !ctx) {
        return false;
    }

    if (ct_is_xml_feed(resp_meta->content_type)) {
        ctx->buffering_xml = true;
        return true;
    }

    ctx->buffering_xml = false;
    ctx->doc           = webr_doc_create(ctx->doc_seq, ctx->doc_mem_limit, resp_meta->final_url);
    if (!ctx->doc) {
        ctx->stream_err = WEBR_ERR_OOM;
        return false;
    }

    webr_status_t st = webr_doc_parse_begin(ctx->doc, resp_meta->charset);
    if (st != WEBR_OK) {
        ctx->stream_err = st;
        return false;
    }

    ctx->parse_started = true;
    return true;
}

static bool nav_on_chunk_cb(const char *data, size_t len, void *ud) {
    nav_stream_ctx_t *ctx = (nav_stream_ctx_t *)ud;
    if (!ctx) {
        return false;
    }

    if (ctx->buffering_xml) {
        if (len > WEBR_MAX_FEED_BYTES || ctx->xml_buf.len > WEBR_MAX_FEED_BYTES - len) {
            ctx->stream_err = WEBR_ERR_RESOURCE_LIMIT;
            return false;
        }
        if (!webr_sbuf_append(&ctx->xml_buf, data, len)) {
            ctx->stream_err = WEBR_ERR_OOM;
            return false;
        }
        return true;
    }

    if (!ctx->parse_started) {
        ctx->doc = webr_doc_create(ctx->doc_seq, ctx->doc_mem_limit, NULL);
        if (!ctx->doc) {
            ctx->stream_err = WEBR_ERR_OOM;
            return false;
        }
        webr_status_t st = webr_doc_parse_begin(ctx->doc, NULL);
        if (st != WEBR_OK) {
            ctx->stream_err = st;
            return false;
        }
        ctx->parse_started = true;
    }

    webr_status_t st = webr_doc_parse_chunk(ctx->doc, data, len);
    if (st != WEBR_OK) {
        ctx->stream_err = st;
        return false;
    }
    return true;
}

static webr_status_t webr_page_exec_http_once(webr_page_t *page, const webr_http_req_t *http_req,
                                              const webr_nav_opts_t *eff_opts,
                                              uint64_t deadline_ms) {
    webr_http_req_t req = *http_req;
    if (req.timeout_ms == 0) {
        req.timeout_ms = (eff_opts->timeout_ms > 0)
                             ? eff_opts->timeout_ms
                             : page->session->engine->default_timeout_ms;
    }
    if (req.max_resp_bytes == 0) {
        req.max_resp_bytes = WEBR_NET_MAX_HTML_BYTES;
    }

    nav_stream_ctx_t sctx;
    memset(&sctx, 0, sizeof(sctx));
    sctx.doc_seq       = page_alloc_doc_seq(page);
    sctx.doc_mem_limit = page->session->engine->default_doc_mem_limit;
    sctx.stream_err    = WEBR_OK;
    webr_sbuf_init(&sctx.xml_buf, NULL);

    webr_http_resp_t resp;
    memset(&resp, 0, sizeof(resp));

    webr_status_t st = webr_net_fetch_sync(page->session->net, &req,
                                           nav_on_headers_cb, nav_on_chunk_cb,
                                           &sctx, &resp);
    if (st != WEBR_OK) {
        webr_status_t ret_st = (sctx.stream_err != WEBR_OK) ? sctx.stream_err : st;
        if (sctx.stream_err != WEBR_OK) {
            webr_err_set(&page->session->err, sctx.stream_err,
                         "failed while streaming HTTP response into document");
        }
        webr_doc_destroy(sctx.doc);
        webr_sbuf_free(&sctx.xml_buf);
        webr_http_resp_free(&resp);
        return ret_st;
    }

    char *final_url = api_strdup((resp.final_url && resp.final_url[0] != '\0')
                                     ? resp.final_url
                                     : req.url);
    if (!final_url) {
        webr_doc_destroy(sctx.doc);
        webr_sbuf_free(&sctx.xml_buf);
        webr_http_resp_free(&resp);
        webr_err_set(&page->session->err, WEBR_ERR_OOM, "failed to copy final URL");
        return WEBR_ERR_OOM;
    }

    /* Case 1: XML Feed / RSS / Atom / Sitemap */
    if (sctx.buffering_xml && sctx.xml_buf.len > 0 &&
        xml_has_feed_root(sctx.xml_buf.data, sctx.xml_buf.len)) {
        webr_buf_t feed_buf = { NULL, 0 };
        if (!webr_sbuf_detach(&sctx.xml_buf, &feed_buf)) {
            free(final_url);
            webr_sbuf_free(&sctx.xml_buf);
            webr_http_resp_free(&resp);
            webr_err_set(&page->session->err, WEBR_ERR_OOM, "failed to detach feed buffer");
            return WEBR_ERR_OOM;
        }
        int32_t status_code = resp.status_code;
        webr_http_resp_free(&resp);

        page_reset_content(page);
        page->url          = final_url;
        page->http_status  = status_code;
        page->tier         = 0;
        page->is_feed      = true;
        page->feed_xml     = feed_buf.data;
        page->feed_xml_len = feed_buf.len;
        return WEBR_OK;
    }

    /* Case 2: Generic XML (e.g. XHTML) buffered as XML -> parse as HTML */
    if (sctx.buffering_xml) {
        sctx.doc = webr_doc_create(sctx.doc_seq, sctx.doc_mem_limit, final_url);
        if (!sctx.doc) {
            free(final_url);
            webr_sbuf_free(&sctx.xml_buf);
            webr_http_resp_free(&resp);
            webr_err_set(&page->session->err, WEBR_ERR_OOM, "failed to create document");
            return WEBR_ERR_OOM;
        }
        st = webr_doc_parse_buffer(sctx.doc,
                                   sctx.xml_buf.data ? sctx.xml_buf.data : "",
                                   sctx.xml_buf.len, resp.charset);
        webr_sbuf_free(&sctx.xml_buf);
        if (st != WEBR_OK) {
            free(final_url);
            webr_doc_destroy(sctx.doc);
            webr_http_resp_free(&resp);
            webr_err_set(&page->session->err, st, "failed to parse XML document as HTML");
            return st;
        }
    } else {
        /* Case 3: Streaming HTML response */
        webr_sbuf_free(&sctx.xml_buf);
        if (!sctx.doc) {
            sctx.doc = webr_doc_create(sctx.doc_seq, sctx.doc_mem_limit, final_url);
            if (!sctx.doc) {
                free(final_url);
                webr_http_resp_free(&resp);
                webr_err_set(&page->session->err, WEBR_ERR_OOM, "failed to create document");
                return WEBR_ERR_OOM;
            }
            st = webr_doc_parse_buffer(sctx.doc, "", 0, resp.charset);
        } else {
            st = webr_doc_parse_end(sctx.doc);
        }
        if (st != WEBR_OK) {
            free(final_url);
            webr_doc_destroy(sctx.doc);
            webr_http_resp_free(&resp);
            webr_err_set(&page->session->err, st, "failed to finalize HTML parse");
            return st;
        }
    }

    int32_t status_code = resp.status_code;
    webr_http_resp_free(&resp);

    /* Load up to 8 same-origin external stylesheets when enabled */
    if (eff_opts->load_stylesheets) {
        webr_status_t css_st = page_load_external_stylesheets(page, sctx.doc, final_url, deadline_ms);
        if (css_st == WEBR_ERR_CANCELLED) {
            free(final_url);
            webr_doc_destroy(sctx.doc);
            webr_err_set(&page->session->err, WEBR_ERR_CANCELLED, "navigation cancelled during stylesheet load");
            return WEBR_ERR_CANCELLED;
        }
    }

    /* Commit new document atomically (zero cross-navigation leaks) */
    page_reset_content(page);
    page->doc         = sctx.doc;
    page->url         = final_url;
    page->http_status = status_code;
    page->tier        = 0;
    page->is_feed     = false;
    webr_err_clear(&page->session->err);
    return WEBR_OK;
}

static webr_status_t webr_page_exec_http(webr_page_t *page, const webr_http_req_t *http_req,
                                         const webr_nav_opts_t *nav_opts) {
    if (!page || !http_req || !http_req->url) {
        return WEBR_ERR_INVALID_ARG;
    }

    webr_nav_opts_t eff_opts;
    if (nav_opts) {
        eff_opts = *nav_opts;
    } else {
        webr_nav_opts_init(&eff_opts);
        eff_opts.timeout_ms = page->session->engine->default_timeout_ms;
    }

    webr_err_clear(&page->session->err);

    if (webr_loop_is_cancelled(page->session->loop)) {
        webr_err_set(&page->session->err, WEBR_ERR_CANCELLED, "session cancelled");
        return WEBR_ERR_CANCELLED;
    }

    uint32_t timeout_ms = (http_req->timeout_ms > 0)
                              ? http_req->timeout_ms
                              : ((eff_opts.timeout_ms > 0)
                                     ? eff_opts.timeout_ms
                                     : page->session->engine->default_timeout_ms);
    uint64_t deadline_ms = (timeout_ms > 0) ? (webr_now_ms() + (uint64_t)timeout_ms) : 0;

    webr_http_req_t  cur_req      = *http_req;
    char            *owned_url    = NULL;
    char            *owned_method = NULL;
    char            *owned_ctype  = NULL;
    char            *owned_body   = NULL;
    webr_status_t    final_st     = WEBR_OK;

    for (uint32_t js_redir = 0; js_redir <= WEBR_MAX_JS_REDIRECTS; js_redir++) {
        if (deadline_ms > 0) {
            uint64_t now_ms = webr_now_ms();
            if (now_ms >= deadline_ms) {
                webr_err_set(&page->session->err, WEBR_ERR_TIMEOUT, "navigation timed out");
                final_st = WEBR_ERR_TIMEOUT;
                break;
            }
            uint64_t rem = deadline_ms - now_ms;
            cur_req.timeout_ms = (rem > UINT32_MAX) ? UINT32_MAX : (uint32_t)rem;
        } else {
            cur_req.timeout_ms = timeout_ms;
        }

        webr_http_header_t *merged_hdrs = NULL;
        size_t              merged_cnt  = 0;
        webr_status_t mst = session_merge_grant_headers(page->session, cur_req.url,
                                                        cur_req.headers, cur_req.header_count,
                                                        &merged_hdrs, &merged_cnt);
        if (mst != WEBR_OK) {
            webr_err_set(&page->session->err, mst, "failed to merge identity grant headers");
            final_st = mst;
            break;
        }
        webr_http_req_t send_req = cur_req;
        if (merged_hdrs) {
            send_req.headers      = merged_hdrs;
            send_req.header_count = merged_cnt;
        }

        final_st = webr_page_exec_http_once(page, &send_req, &eff_opts, deadline_ms);
        free(merged_hdrs);

        if (final_st != WEBR_OK || page->is_feed || !page->doc) {
            break;
        }

        /* Strictly detection-only: HTTP 403/429/503 challenge markers -> Tier-2 escalation */
        if (page->http_status == 403 || page->http_status == 429 || page->http_status == 503) {
            const char *marker = doc_detect_challenge(page->doc);
            if (marker != NULL) {
                char detail_buf[128];
                (void)snprintf(detail_buf, sizeof(detail_buf),
                               "{\"marker\":\"%s\",\"http_status\":%d}",
                               marker, (int)page->http_status);
                webr_err_set_ex(&page->session->err, WEBR_STATUS_ESCALATION_REQUIRED,
                                WEBR_ESC_CHALLENGE, page->http_status,
                                "challenge detected (Tier-2 browser escalation required)",
                                detail_buf);
                session_emit_esc_telemetry(page->session, page->url, WEBR_ESC_CHALLENGE,
                                           page->http_status, detail_buf);
                final_st = WEBR_STATUS_ESCALATION_REQUIRED;
                break;
            }
        }

        /* Tier 0 -> Tier 1 heuristic check (RFC-0001 §5.1) */
        if (!webr_tier_should_boot_js(page->doc, eff_opts.tier_policy)) {
            if (doc_detect_canvas_ui(page->doc)) {
                const char *detail = "{\"reason\":\"canvas_ui\"}";
                webr_err_set_ex(&page->session->err, WEBR_STATUS_ESCALATION_REQUIRED,
                                WEBR_ESC_CANVAS_UI, page->http_status,
                                "canvas-heavy UI detected (Tier-2 browser escalation required)",
                                detail);
                session_emit_esc_telemetry(page->session, page->url, WEBR_ESC_CANVAS_UI,
                                           page->http_status, detail);
                final_st = WEBR_STATUS_ESCALATION_REQUIRED;
            }
            break;
        }

        webr_status_t jst = ensure_js_booted(page);
        if (jst != WEBR_OK) {
            final_st = jst;
            break;
        }

        uint32_t script_to = timeout_ms;
        if (deadline_ms > 0) {
            uint64_t now_ms = webr_now_ms();
            script_to = (now_ms < deadline_ms) ? (uint32_t)(deadline_ms - now_ms) : 1u;
        }

        webr_status_t rst = webr_js_run_document_scripts(page->js_ctx, script_to);

        /* Check escalation reason first (challenge / canvas UI / auth popup / missing API / JS crash) */
        const char              *esc_detail = NULL;
        webr_escalation_reason_t esc_reason = webr_js_escalation_reason(page->js_ctx, &esc_detail);
        if (esc_reason != WEBR_ESC_NONE) {
            webr_err_set_ex(&page->session->err, WEBR_STATUS_ESCALATION_REQUIRED,
                            esc_reason, page->http_status,
                            "Tier-2 browser escalation required", esc_detail);
            session_emit_esc_telemetry(page->session, page->url, esc_reason,
                                       page->http_status, esc_detail);
            final_st = WEBR_STATUS_ESCALATION_REQUIRED;
            break;
        }

        /* Check pending JS navigation intent (e.g., location.replace / location.href) */
        webr_js_nav_intent_t intent;
        memset(&intent, 0, sizeof(intent));
        if (webr_js_take_nav_intent(page->js_ctx, &intent) && intent.pending &&
            intent.url && intent.url[0] != '\0') {
            if (js_redir == WEBR_MAX_JS_REDIRECTS) {
                webr_js_nav_intent_free(&intent);
                webr_err_set(&page->session->err, WEBR_ERR_RESOURCE_LIMIT,
                             "exceeded maximum JS redirect limit");
                final_st = WEBR_ERR_RESOURCE_LIMIT;
                break;
            }

            webr_parsed_url_t resolved;
            memset(&resolved, 0, sizeof(resolved));
            const char *base = page->url ? page->url : cur_req.url;
            if (!webr_url_parse(intent.url, base, &resolved) ||
                !resolved.href || !webr_url_is_allowed_scheme(resolved.scheme)) {
                webr_url_free(&resolved);
                webr_js_nav_intent_free(&intent);
                final_st = (rst != WEBR_OK) ? rst : WEBR_OK;
                break;
            }

            free(owned_url);
            free(owned_method);
            free(owned_ctype);
            free(owned_body);
            owned_url    = api_strdup(resolved.href);
            owned_method = api_strdup((intent.method && intent.method[0] != '\0')
                                          ? intent.method : "GET");
            owned_ctype  = (intent.content_type && intent.content_type[0] != '\0')
                               ? api_strdup(intent.content_type) : NULL;
            owned_body   = (intent.body && intent.body_len > 0)
                               ? api_strndup(intent.body, intent.body_len) : NULL;
            size_t body_len = (owned_body != NULL) ? intent.body_len : 0u;

            webr_url_free(&resolved);
            webr_js_nav_intent_free(&intent);

            if (!owned_url || !owned_method) {
                webr_err_set(&page->session->err, WEBR_ERR_OOM,
                             "failed to allocate JS redirect request");
                final_st = WEBR_ERR_OOM;
                break;
            }

            memset(&cur_req, 0, sizeof(cur_req));
            cur_req.method           = owned_method;
            cur_req.url              = owned_url;
            cur_req.content_type     = owned_ctype;
            cur_req.body             = owned_body;
            cur_req.body_len         = body_len;
            cur_req.max_resp_bytes   = WEBR_NET_MAX_HTML_BYTES;
            cur_req.follow_redirects = true;
            cur_req.is_top_level_nav = true;
            cur_req.send_cookies     = true;
            continue;
        }
        webr_js_nav_intent_free(&intent);

        if (rst == WEBR_ERR_CANCELLED || rst == WEBR_ERR_TIMEOUT || rst == WEBR_ERR_OOM) {
            final_st = rst;
        } else {
            /* Non-fatal script exceptions are recorded in diagnostics; page stays usable */
            if (rst != WEBR_OK) {
                webr_err_clear(&page->session->err);
            }
            if (doc_detect_canvas_ui(page->doc)) {
                const char *detail = "{\"reason\":\"canvas_ui\"}";
                webr_err_set_ex(&page->session->err, WEBR_STATUS_ESCALATION_REQUIRED,
                                WEBR_ESC_CANVAS_UI, page->http_status,
                                "canvas-heavy UI detected (Tier-2 browser escalation required)",
                                detail);
                session_emit_esc_telemetry(page->session, page->url, WEBR_ESC_CANVAS_UI,
                                           page->http_status, detail);
                final_st = WEBR_STATUS_ESCALATION_REQUIRED;
            } else {
                final_st = WEBR_OK;
            }
        }
        break;
    }

    session_emit_nav_telemetry(page->session, page->url ? page->url : cur_req.url,
                               page->http_status, page->tier, final_st);

    free(owned_url);
    free(owned_method);
    free(owned_ctype);
    free(owned_body);
    return final_st;
}

/* ==========================================================================
 * 0. Version & Config Initialization Helpers
 * ========================================================================== */

WEBR_API const char *webr_version_string(void) {
    return WEBR_VERSION_STR;
}

WEBR_API void webr_engine_config_init(webr_engine_config_t *cfg) {
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size           = (uint32_t)sizeof(*cfg);
    cfg->abi_version           = WEBR_ABI_VERSION;
    cfg->user_agent            = WEBR_DEFAULT_USER_AGENT;
    cfg->block_private_ips     = true;
    cfg->default_js_mem_limit  = WEBR_DEFAULT_JS_MEM_LIMIT;
    cfg->default_doc_mem_limit = WEBR_DEFAULT_DOC_MEM_LIMIT;
    cfg->default_timeout_ms    = WEBR_DEFAULT_TIMEOUT_MS;
}

WEBR_API void webr_nav_opts_init(webr_nav_opts_t *opts) {
    if (!opts) {
        return;
    }
    memset(opts, 0, sizeof(*opts));
    opts->struct_size      = (uint32_t)sizeof(*opts);
    opts->tier_policy      = WEBR_TIER_AUTO;
    opts->wait_until       = "domcontentloaded";
    opts->timeout_ms       = WEBR_DEFAULT_TIMEOUT_MS;
    opts->load_stylesheets = true;
}

WEBR_API void webr_snapshot_opts_init(webr_snapshot_opts_t *opts) {
    if (!opts) {
        return;
    }
    memset(opts, 0, sizeof(*opts));
    opts->struct_size             = (uint32_t)sizeof(*opts);
    opts->mode                    = "full";
    opts->since_epoch             = 0;
    opts->scope_ref               = NULL;
    opts->max_nodes               = WEBR_DEFAULT_MAX_SNAP_NODES;
    opts->max_text_chars          = WEBR_DEFAULT_MAX_SNAP_TEXT;
    opts->include_forms           = true;
    opts->include_structured_data = true;
    opts->include_tools           = true;
}

/* ==========================================================================
 * 1. Engine & Session Lifecycle
 * ========================================================================== */

WEBR_API webr_status_t webr_engine_create(const webr_engine_config_t *cfg, webr_engine_t **out_engine) {
    if (!out_engine) {
        return WEBR_ERR_INVALID_ARG;
    }
    *out_engine = NULL;

    webr_engine_config_t effective;
    if (cfg) {
        if (cfg->struct_size != (uint32_t)sizeof(webr_engine_config_t)) {
            return WEBR_ERR_INVALID_ARG;
        }
        if (cfg->abi_version != 0 && cfg->abi_version != WEBR_ABI_VERSION) {
            return WEBR_ERR_INVALID_ARG;
        }
        if (cfg->host_hooks && cfg->host_hooks->struct_size != (uint32_t)sizeof(webr_host_hooks_t)) {
            return WEBR_ERR_INVALID_ARG;
        }
        effective = *cfg;
    } else {
        webr_engine_config_init(&effective);
    }

    webr_engine_t *eng = (webr_engine_t *)calloc(1u, sizeof(*eng));
    if (!eng) {
        return WEBR_ERR_OOM;
    }

    const char *ua = (effective.user_agent && effective.user_agent[0] != '\0')
                         ? effective.user_agent
                         : WEBR_DEFAULT_USER_AGENT;
    eng->user_agent = api_strdup(ua);
    if (!eng->user_agent) {
        webr_engine_destroy(eng);
        return WEBR_ERR_OOM;
    }
    if (effective.ca_bundle_path) {
        eng->ca_bundle_path = api_strdup(effective.ca_bundle_path);
        if (!eng->ca_bundle_path) {
            webr_engine_destroy(eng);
            return WEBR_ERR_OOM;
        }
    }
    if (effective.proxy_url) {
        eng->proxy_url = api_strdup(effective.proxy_url);
        if (!eng->proxy_url) {
            webr_engine_destroy(eng);
            return WEBR_ERR_OOM;
        }
    }

    eng->block_private_ips     = effective.block_private_ips;
    eng->default_js_mem_limit  = (effective.default_js_mem_limit > 0)
                                     ? effective.default_js_mem_limit
                                     : WEBR_DEFAULT_JS_MEM_LIMIT;
    eng->default_doc_mem_limit = (effective.default_doc_mem_limit > 0)
                                     ? effective.default_doc_mem_limit
                                     : WEBR_DEFAULT_DOC_MEM_LIMIT;
    eng->default_timeout_ms    = (effective.default_timeout_ms > 0)
                                     ? effective.default_timeout_ms
                                     : WEBR_DEFAULT_TIMEOUT_MS;
    if (effective.host_hooks) {
        eng->host_hooks     = *effective.host_hooks;
        eng->has_host_hooks = true;
    }

    *out_engine = eng;
    return WEBR_OK;
}

WEBR_API void webr_engine_destroy(webr_engine_t *engine) {
    if (!engine) {
        return;
    }
    free(engine->user_agent);
    free(engine->ca_bundle_path);
    free(engine->proxy_url);
    free(engine);
}

WEBR_API webr_status_t webr_session_create(webr_engine_t *engine, webr_session_t **out_session) {
    if (!engine || !out_session) {
        return WEBR_ERR_INVALID_ARG;
    }
    *out_session = NULL;

    webr_session_t *sess = (webr_session_t *)calloc(1u, sizeof(*sess));
    if (!sess) {
        return WEBR_ERR_OOM;
    }
    sess->engine = engine;
    webr_budget_init(&sess->session_budget, WEBR_DEFAULT_SESSION_LIMIT);
    webr_err_init(&sess->err);

    sess->loop = webr_loop_create(&sess->session_budget);
    if (!sess->loop) {
        webr_session_destroy(sess);
        return WEBR_ERR_OOM;
    }

    sess->cookies = webr_cookie_jar_create(&sess->session_budget);
    if (!sess->cookies) {
        webr_session_destroy(sess);
        return WEBR_ERR_OOM;
    }

    sess->local_storage = webr_storage_create(&sess->session_budget, WEBR_DEFAULT_STORAGE_ORIGIN);
    if (!sess->local_storage) {
        webr_session_destroy(sess);
        return WEBR_ERR_OOM;
    }

    webr_net_config_t net_cfg;
    memset(&net_cfg, 0, sizeof(net_cfg));
    net_cfg.user_agent         = engine->user_agent;
    net_cfg.ca_bundle_path     = engine->ca_bundle_path;
    net_cfg.proxy_url          = engine->proxy_url;
    net_cfg.block_private_ips  = engine->block_private_ips;
    net_cfg.default_timeout_ms = engine->default_timeout_ms;
    net_cfg.host_hooks         = engine->has_host_hooks ? &engine->host_hooks : NULL;

    sess->net = webr_net_client_create(sess->loop, sess->cookies,
                                       &sess->session_budget, &sess->err, &net_cfg);
    if (!sess->net) {
        webr_session_destroy(sess);
        return WEBR_ERR_INTERNAL;
    }

    *out_session = sess;
    return WEBR_OK;
}

WEBR_API void webr_session_destroy(webr_session_t *session) {
    if (!session) {
        return;
    }
    /* Persist session state via AIOS host hook before tearing down storage/cookies */
    if (session->engine && session->engine->has_host_hooks &&
        session->engine->host_hooks.persist_state &&
        session->cookies && session->local_storage) {
        webr_buf_t state_buf = { NULL, 0 };
        if (webr_session_export_state(session, true, &state_buf) == WEBR_OK) {
            (void)session->engine->host_hooks.persist_state(
                session->engine->host_hooks.user_data, "default",
                state_buf.data ? state_buf.data : "{}", state_buf.len);
            webr_buf_free(&state_buf);
        }
    }
    /* Free identity grants */
    while (session->grants) {
        webr_identity_grant_t *next = session->grants->next;
        grant_free(session->grants);
        session->grants = next;
    }
    /* Destroy net client before loop/cookies because net cancels loop timer */
    if (session->net) {
        webr_net_client_destroy(session->net);
        session->net = NULL;
    }
    if (session->local_storage) {
        webr_storage_destroy(session->local_storage);
        session->local_storage = NULL;
    }
    if (session->cookies) {
        webr_cookie_jar_destroy(session->cookies);
        session->cookies = NULL;
    }
    if (session->loop) {
        webr_loop_destroy(session->loop);
        session->loop = NULL;
    }
    webr_err_destroy(&session->err);
    free(session);
}

WEBR_API void webr_session_cancel(webr_session_t *session) {
    if (!session || !session->loop) {
        return;
    }
    webr_loop_cancel(session->loop);
}

WEBR_API webr_status_t webr_session_export_state(webr_session_t *session, bool include_secrets, webr_buf_t *out_json) {
    if (!session || !out_json) {
        return WEBR_ERR_INVALID_ARG;
    }
    out_json->data = NULL;
    out_json->len  = 0;
    webr_err_clear(&session->err);

    webr_buf_t cookie_buf  = { NULL, 0 };
    webr_buf_t storage_buf = { NULL, 0 };

    webr_status_t st = webr_cookie_jar_export_json(session->cookies, include_secrets, &cookie_buf);
    if (st != WEBR_OK) {
        webr_err_set(&session->err, st, "failed to export cookie jar");
        return st;
    }

    st = webr_storage_export_json(session->local_storage, &storage_buf);
    if (st != WEBR_OK) {
        webr_buf_free(&cookie_buf);
        webr_err_set(&session->err, st, "failed to export localStorage");
        return st;
    }

    yyjson_doc *cdoc = yyjson_read(cookie_buf.data, cookie_buf.len, 0);
    yyjson_doc *sdoc = yyjson_read(storage_buf.data, storage_buf.len, 0);
    if (!cdoc || !sdoc) {
        yyjson_doc_free(cdoc);
        yyjson_doc_free(sdoc);
        webr_buf_free(&cookie_buf);
        webr_buf_free(&storage_buf);
        webr_err_set(&session->err, WEBR_ERR_INTERNAL, "failed to compose session state JSON");
        return WEBR_ERR_INTERNAL;
    }

    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!jdoc) {
        yyjson_doc_free(cdoc);
        yyjson_doc_free(sdoc);
        webr_buf_free(&cookie_buf);
        webr_buf_free(&storage_buf);
        webr_err_set(&session->err, WEBR_ERR_OOM, "out of memory building session state JSON");
        return WEBR_ERR_OOM;
    }

    yyjson_mut_val *root = yyjson_mut_obj(jdoc);
    yyjson_mut_doc_set_root(jdoc, root);
    yyjson_mut_obj_add_uint(jdoc, root, "version", 1u);

    yyjson_val     *croot = yyjson_doc_get_root(cdoc);
    yyjson_val     *carr  = croot ? yyjson_obj_get(croot, "cookies") : NULL;
    yyjson_mut_val *cmut  = (carr && yyjson_is_arr(carr))
                                ? yyjson_val_mut_copy(jdoc, carr)
                                : yyjson_mut_arr(jdoc);

    yyjson_val     *sroot = yyjson_doc_get_root(sdoc);
    yyjson_mut_val *smut  = (sroot && yyjson_is_obj(sroot))
                                ? yyjson_val_mut_copy(jdoc, sroot)
                                : yyjson_mut_obj(jdoc);

    if (!cmut || !smut) {
        yyjson_mut_doc_free(jdoc);
        yyjson_doc_free(cdoc);
        yyjson_doc_free(sdoc);
        webr_buf_free(&cookie_buf);
        webr_buf_free(&storage_buf);
        webr_err_set(&session->err, WEBR_ERR_OOM, "out of memory copying session state");
        return WEBR_ERR_OOM;
    }

    yyjson_mut_obj_add_val(jdoc, root, "cookies", cmut);
    yyjson_mut_obj_add_val(jdoc, root, "localStorage", smut);

    size_t jlen = 0;
    char  *jstr = yyjson_mut_write(jdoc, 0, &jlen);

    yyjson_mut_doc_free(jdoc);
    yyjson_doc_free(cdoc);
    yyjson_doc_free(sdoc);
    webr_buf_free(&cookie_buf);
    webr_buf_free(&storage_buf);

    if (!jstr) {
        webr_err_set(&session->err, WEBR_ERR_OOM, "out of memory writing session state JSON");
        return WEBR_ERR_OOM;
    }

    out_json->data = jstr;
    out_json->len  = jlen;
    return WEBR_OK;
}

WEBR_API webr_status_t webr_session_import_state(webr_session_t *session, const char *state_json, size_t len) {
    if (!session || !state_json || len == 0) {
        return WEBR_ERR_INVALID_ARG;
    }
    webr_err_clear(&session->err);

    yyjson_doc *jdoc = yyjson_read(state_json, len, 0);
    if (!jdoc) {
        webr_err_set(&session->err, WEBR_ERR_INVALID_ARG, "invalid session state JSON");
        return WEBR_ERR_INVALID_ARG;
    }

    yyjson_val *root = yyjson_doc_get_root(jdoc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(jdoc);
        webr_err_set(&session->err, WEBR_ERR_INVALID_ARG, "session state root must be a JSON object");
        return WEBR_ERR_INVALID_ARG;
    }

    yyjson_val *ver_v = yyjson_obj_get(root, "version");
    if (ver_v && (!yyjson_is_int(ver_v) || yyjson_get_sint(ver_v) != 1)) {
        yyjson_doc_free(jdoc);
        webr_err_set(&session->err, WEBR_ERR_INVALID_ARG, "unsupported session state version");
        return WEBR_ERR_INVALID_ARG;
    }

    webr_status_t st = WEBR_OK;

    yyjson_val *cookies_v = yyjson_obj_get(root, "cookies");
    if (cookies_v) {
        if (!yyjson_is_arr(cookies_v)) {
            yyjson_doc_free(jdoc);
            webr_err_set(&session->err, WEBR_ERR_INVALID_ARG, "session state 'cookies' must be an array");
            return WEBR_ERR_INVALID_ARG;
        }
        st = webr_cookie_jar_import_json(session->cookies, state_json, len);
        if (st != WEBR_OK) {
            yyjson_doc_free(jdoc);
            webr_err_set(&session->err, st, "failed to import cookies into session");
            return st;
        }
    }

    yyjson_val *ls_v = yyjson_obj_get(root, "localStorage");
    if (ls_v) {
        if (!yyjson_is_obj(ls_v)) {
            yyjson_doc_free(jdoc);
            webr_err_set(&session->err, WEBR_ERR_INVALID_ARG,
                         "session state 'localStorage' must be an object");
            return WEBR_ERR_INVALID_ARG;
        }
        size_t ls_len = 0;
        char  *ls_str = yyjson_val_write(ls_v, 0, &ls_len);
        if (!ls_str) {
            yyjson_doc_free(jdoc);
            webr_err_set(&session->err, WEBR_ERR_OOM, "out of memory serializing localStorage");
            return WEBR_ERR_OOM;
        }
        st = webr_storage_import_json(session->local_storage, ls_str, ls_len);
        free(ls_str);
        if (st != WEBR_OK) {
            yyjson_doc_free(jdoc);
            webr_err_set(&session->err, st, "failed to import localStorage into session");
            return st;
        }
    }

    yyjson_doc_free(jdoc);
    return WEBR_OK;
}

WEBR_API webr_status_t webr_session_add_identity_grant(webr_session_t *session, const char *grant_json, size_t len) {
    if (!session || !grant_json || len == 0) {
        return WEBR_ERR_INVALID_ARG;
    }
    webr_err_clear(&session->err);

    yyjson_doc *jdoc = yyjson_read(grant_json, len, 0);
    if (!jdoc) {
        webr_err_set(&session->err, WEBR_ERR_INVALID_ARG, "invalid identity grant JSON");
        return WEBR_ERR_INVALID_ARG;
    }
    yyjson_val *root = yyjson_doc_get_root(jdoc);
    if (!root || !yyjson_is_obj(root)) {
        yyjson_doc_free(jdoc);
        webr_err_set(&session->err, WEBR_ERR_INVALID_ARG, "identity grant root must be a JSON object");
        return WEBR_ERR_INVALID_ARG;
    }

    webr_identity_grant_t *g = (webr_identity_grant_t *)calloc(1u, sizeof(*g));
    if (!g) {
        yyjson_doc_free(jdoc);
        webr_err_set(&session->err, WEBR_ERR_OOM, "failed to allocate identity grant");
        return WEBR_ERR_OOM;
    }
    g->redact_from_js   = true;
    g->redact_from_apir = true;

    yyjson_val *rj = yyjson_obj_get(root, "redact_from_js");
    if (rj && yyjson_is_bool(rj)) {
        g->redact_from_js = yyjson_get_bool(rj);
    }
    yyjson_val *ra = yyjson_obj_get(root, "redact_from_apir");
    if (ra && yyjson_is_bool(ra)) {
        g->redact_from_apir = yyjson_get_bool(ra);
    }

    /* Parse allowed_origins */
    yyjson_val *origins_v = yyjson_obj_get(root, "allowed_origins");
    if (origins_v) {
        if (!yyjson_is_arr(origins_v)) {
            grant_free(g);
            yyjson_doc_free(jdoc);
            webr_err_set(&session->err, WEBR_ERR_INVALID_ARG, "allowed_origins must be an array");
            return WEBR_ERR_INVALID_ARG;
        }
        size_t omax = yyjson_arr_size(origins_v);
        if (omax > 0) {
            g->origins = (char **)calloc(omax, sizeof(char *));
            if (!g->origins) {
                grant_free(g);
                yyjson_doc_free(jdoc);
                webr_err_set(&session->err, WEBR_ERR_OOM, "out of memory storing allowed_origins");
                return WEBR_ERR_OOM;
            }
            size_t      idx = 0, mx = 0;
            yyjson_val *ov  = NULL;
            yyjson_arr_foreach(origins_v, idx, mx, ov) {
                if (!yyjson_is_str(ov)) {
                    continue;
                }
                const char *ostr = yyjson_get_str(ov);
                webr_sbuf_t canon;
                webr_sbuf_init(&canon, NULL);
                char *copy = NULL;
                if (webr_url_extract_origin(ostr, &canon) && canon.data && canon.len > 0) {
                    copy = api_strndup(canon.data, canon.len);
                } else {
                    copy = api_strdup(ostr);
                }
                webr_sbuf_free(&canon);
                if (!copy) {
                    grant_free(g);
                    yyjson_doc_free(jdoc);
                    webr_err_set(&session->err, WEBR_ERR_OOM, "out of memory copying origin");
                    return WEBR_ERR_OOM;
                }
                g->origins[g->origin_count++] = copy;
            }
        }
    }

    /* Parse origin-scoped headers */
    yyjson_val *hdrs_v = yyjson_obj_get(root, "headers");
    if (hdrs_v) {
        if (!yyjson_is_obj(hdrs_v)) {
            grant_free(g);
            yyjson_doc_free(jdoc);
            webr_err_set(&session->err, WEBR_ERR_INVALID_ARG, "grant headers must be an object");
            return WEBR_ERR_INVALID_ARG;
        }
        size_t hmax = yyjson_obj_size(hdrs_v);
        if (hmax > 0) {
            g->headers = (webr_http_header_t *)calloc(hmax, sizeof(webr_http_header_t));
            if (!g->headers) {
                grant_free(g);
                yyjson_doc_free(jdoc);
                webr_err_set(&session->err, WEBR_ERR_OOM, "out of memory storing grant headers");
                return WEBR_ERR_OOM;
            }
            yyjson_obj_iter it;
            yyjson_obj_iter_init(hdrs_v, &it);
            yyjson_val *k = NULL;
            while ((k = yyjson_obj_iter_next(&it)) != NULL) {
                yyjson_val *v = yyjson_obj_iter_get_val(k);
                if (!yyjson_is_str(v)) {
                    continue;
                }
                char *kn = api_strndup(yyjson_get_str(k), yyjson_get_len(k));
                char *vv = api_strndup(yyjson_get_str(v), yyjson_get_len(v));
                if (!kn || !vv) {
                    free(kn);
                    free(vv);
                    grant_free(g);
                    yyjson_doc_free(jdoc);
                    webr_err_set(&session->err, WEBR_ERR_OOM, "out of memory copying grant header");
                    return WEBR_ERR_OOM;
                }
                g->headers[g->header_count].name  = kn;
                g->headers[g->header_count].value = vv;
                g->header_count++;
            }
        }
    }

    /* Inject managed cookies into session->cookies (forcing HttpOnly when redact_from_js != false) */
    yyjson_val *cookies_v = yyjson_obj_get(root, "cookies");
    if (cookies_v) {
        if (!yyjson_is_arr(cookies_v)) {
            grant_free(g);
            yyjson_doc_free(jdoc);
            webr_err_set(&session->err, WEBR_ERR_INVALID_ARG, "grant cookies must be an array");
            return WEBR_ERR_INVALID_ARG;
        }
        size_t      idx = 0, mx = 0;
        yyjson_val *cv  = NULL;
        yyjson_arr_foreach(cookies_v, idx, mx, cv) {
            if (!yyjson_is_obj(cv)) {
                continue;
            }
            yyjson_val *vn = yyjson_obj_get(cv, "name");
            yyjson_val *vv = yyjson_obj_get(cv, "value");
            if (!yyjson_is_str(vn) || !yyjson_is_str(vv)) {
                continue;
            }
            yyjson_val *vd  = yyjson_obj_get(cv, "domain");
            yyjson_val *vp  = yyjson_obj_get(cv, "path");
            yyjson_val *vs  = yyjson_obj_get(cv, "secure");
            yyjson_val *vho = yyjson_obj_get(cv, "httpOnly");
            yyjson_val *vss = yyjson_obj_get(cv, "sameSite");
            yyjson_val *vma = yyjson_obj_get(cv, "maxAge");

            const char *dom      = (vd && yyjson_is_str(vd)) ? yyjson_get_str(vd) : NULL;
            const char *path     = (vp && yyjson_is_str(vp)) ? yyjson_get_str(vp) : "/";
            bool        secure   = (vs && yyjson_is_bool(vs)) ? yyjson_get_bool(vs) : false;
            bool        httponly = g->redact_from_js ? true
                                                     : ((vho && yyjson_is_bool(vho)) ? yyjson_get_bool(vho) : false);

            /* Select request URL for cookie ingestion (prefer matching allowed_origin) */
            const char *req_url_ptr = NULL;
            char       *synth_url   = NULL;
            if (dom && g->origin_count > 0) {
                for (size_t i = 0; i < g->origin_count; i++) {
                    if (g->origins[i] && api_ascii_icontains(g->origins[i], strlen(g->origins[i]), dom)) {
                        req_url_ptr = g->origins[i];
                        break;
                    }
                }
            }
            if (!req_url_ptr && g->origin_count > 0) {
                req_url_ptr = g->origins[0];
            }
            if (!req_url_ptr && dom && dom[0] != '\0') {
                const char *bare = (dom[0] == '.') ? dom + 1 : dom;
                size_t slen = strlen(bare) + 16u;
                synth_url = (char *)malloc(slen);
                if (synth_url) {
                    (void)snprintf(synth_url, slen, "%s://%s/", secure ? "https" : "http", bare);
                    req_url_ptr = synth_url;
                }
            }

            if (req_url_ptr) {
                webr_sbuf_t sc;
                webr_sbuf_init(&sc, NULL);
                bool ok = webr_sbuf_append(&sc, yyjson_get_str(vn), yyjson_get_len(vn)) &&
                          webr_sbuf_append_char(&sc, '=') &&
                          webr_sbuf_append(&sc, yyjson_get_str(vv), yyjson_get_len(vv));
                if (ok && dom && dom[0] != '\0') {
                    ok = webr_sbuf_append_str(&sc, "; Domain=") &&
                         webr_sbuf_append_str(&sc, dom);
                }
                if (ok) {
                    ok = webr_sbuf_append_str(&sc, "; Path=") &&
                         webr_sbuf_append_str(&sc, path);
                }
                if (ok && secure) {
                    ok = webr_sbuf_append_str(&sc, "; Secure");
                }
                if (ok && httponly) {
                    ok = webr_sbuf_append_str(&sc, "; HttpOnly");
                }
                if (ok && vss && yyjson_is_str(vss)) {
                    ok = webr_sbuf_append_str(&sc, "; SameSite=") &&
                         webr_sbuf_append(&sc, yyjson_get_str(vss), yyjson_get_len(vss));
                }
                if (ok && vma && yyjson_is_int(vma)) {
                    char mabuf[48];
                    (void)snprintf(mabuf, sizeof(mabuf), "; Max-Age=%lld", (long long)yyjson_get_sint(vma));
                    ok = webr_sbuf_append_str(&sc, mabuf);
                }
                if (ok && sc.data && sc.len > 0) {
                    (void)webr_cookie_jar_set(session->cookies, req_url_ptr, sc.data, sc.len, false);
                }
                webr_sbuf_free(&sc);
            }
            free(synth_url);
        }
    }

    yyjson_doc_free(jdoc);

    if (g->origin_count > 0 && g->header_count > 0) {
        g->next         = session->grants;
        session->grants = g;
    } else {
        grant_free(g);
    }
    return WEBR_OK;
}

/* ==========================================================================
 * 2. Page Lifecycle, Navigation & Offline HTML Load
 * ========================================================================== */

WEBR_API webr_status_t webr_page_create(webr_session_t *session, webr_page_t **out_page) {
    if (!session || !out_page) {
        return WEBR_ERR_INVALID_ARG;
    }
    *out_page = NULL;

    webr_page_t *page = (webr_page_t *)calloc(1u, sizeof(*page));
    if (!page) {
        webr_err_set(&session->err, WEBR_ERR_OOM, "failed to allocate page");
        return WEBR_ERR_OOM;
    }
    page->session = session;
    webr_budget_init(&page->storage_budget, WEBR_DEFAULT_STORAGE_ORIGIN);
    page->session_storage = webr_storage_create(&page->storage_budget, WEBR_DEFAULT_STORAGE_ORIGIN);
    if (!page->session_storage) {
        free(page);
        webr_err_set(&session->err, WEBR_ERR_OOM, "failed to allocate page sessionStorage");
        return WEBR_ERR_OOM;
    }

    *out_page = page;
    return WEBR_OK;
}

WEBR_API void webr_page_destroy(webr_page_t *page) {
    if (!page) {
        return;
    }
    page_reset_content(page);
    if (page->session_storage) {
        webr_storage_destroy(page->session_storage);
        page->session_storage = NULL;
    }
    free(page);
}

WEBR_API webr_status_t webr_page_navigate(webr_page_t *page, const char *url, const webr_nav_opts_t *opts) {
    if (!page || !url || url[0] == '\0') {
        return WEBR_ERR_INVALID_ARG;
    }

    webr_nav_opts_t effective;
    if (opts) {
        if (opts->struct_size != (uint32_t)sizeof(webr_nav_opts_t)) {
            webr_err_set(&page->session->err, WEBR_ERR_INVALID_ARG, "invalid webr_nav_opts_t struct_size");
            return WEBR_ERR_INVALID_ARG;
        }
        effective = *opts;
    } else {
        webr_nav_opts_init(&effective);
        effective.timeout_ms = page->session->engine->default_timeout_ms;
    }

    if (strcmp(url, "about:blank") == 0) {
        return webr_page_load_html(page, "", 0u, "about:blank");
    }

    webr_http_req_t req;
    memset(&req, 0, sizeof(req));
    req.method           = "GET";
    req.url              = url;
    req.max_resp_bytes   = WEBR_NET_MAX_HTML_BYTES;
    req.timeout_ms       = (effective.timeout_ms > 0)
                               ? effective.timeout_ms
                               : page->session->engine->default_timeout_ms;
    req.follow_redirects = true;
    req.is_top_level_nav = true;
    req.send_cookies     = true;

    return webr_page_exec_http(page, &req, &effective);
}

WEBR_API webr_status_t webr_page_load_html(webr_page_t *page, const char *html, size_t len, const char *base_url) {
    if (!page || (!html && len > 0)) {
        return WEBR_ERR_INVALID_ARG;
    }
    webr_err_clear(&page->session->err);

    char *canon_url = api_canonicalize_url(base_url);
    if (!canon_url) {
        webr_err_set(&page->session->err, WEBR_ERR_OOM, "failed to allocate canonical URL");
        return WEBR_ERR_OOM;
    }

    /* RFC-0001 §3.2: zero-leak hard reset of prior doc, last_snap, feed & JSRuntime */
    page_reset_content(page);

    uint16_t         seq = page_alloc_doc_seq(page);
    webr_document_t *doc = webr_doc_create(seq, page->session->engine->default_doc_mem_limit, canon_url);
    if (!doc) {
        free(canon_url);
        webr_err_set(&page->session->err, WEBR_ERR_OOM, "failed to create document");
        return WEBR_ERR_OOM;
    }

    webr_status_t st = webr_doc_parse_buffer(doc, html ? html : "", len, NULL);
    if (st != WEBR_OK) {
        webr_doc_destroy(doc);
        free(canon_url);
        webr_err_set(&page->session->err, st, "HTML parse failed");
        return st;
    }

    page->doc         = doc;
    page->url         = canon_url;
    page->http_status = 200;
    page->tier        = 0;
    page->is_feed     = false;
    return WEBR_OK;
}

/* ==========================================================================
 * 3. Dual-Track APIR Snapshot (Track A Zero-Copy + Track B yyjson)
 * ========================================================================== */

WEBR_API webr_status_t webr_page_snapshot(webr_page_t *page, const webr_snapshot_opts_t *opts, webr_snapshot_t **out_snap) {
    if (!page || !out_snap) {
        return WEBR_ERR_INVALID_ARG;
    }
    *out_snap = NULL;
    webr_err_clear(&page->session->err);

    webr_snapshot_opts_t effective;
    if (opts) {
        if (opts->struct_size != (uint32_t)sizeof(webr_snapshot_opts_t)) {
            webr_err_set(&page->session->err, WEBR_ERR_INVALID_ARG,
                         "invalid webr_snapshot_opts_t struct_size");
            return WEBR_ERR_INVALID_ARG;
        }
        effective = *opts;
    } else {
        webr_snapshot_opts_init(&effective);
    }

    if (page->is_feed) {
        webr_snapshot_t *fsnap = NULL;
        webr_status_t    st    = webr_apir_build_feed(page->feed_xml, page->feed_xml_len,
                                                      page->url, page->http_status, &fsnap);
        if (st != WEBR_OK) {
            webr_err_set(&page->session->err, st, "failed to parse feed snapshot");
            return st;
        }
        fsnap->refcount = 1u;
        *out_snap       = fsnap;
        return WEBR_OK;
    }

    if (!page->doc) {
        webr_document_t empty_doc;
        memset(&empty_doc, 0, sizeof(empty_doc));
        empty_doc.base_url = "about:blank";
        webr_snapshot_t *esnap = NULL;
        webr_status_t    st    = webr_apir_build(&empty_doc, "about:blank", 0, 0, &effective, &esnap);
        if (st != WEBR_OK) {
            webr_err_set(&page->session->err, st, "failed to build blank page snapshot");
            return st;
        }
        esnap->refcount = 1u;
        *out_snap       = esnap;
        return WEBR_OK;
    }

    webr_snapshot_t *snap = NULL;
    webr_status_t    st   = webr_apir_build(page->doc, page->url, page->http_status,
                                            page->tier, &effective, &snap);
    if (st != WEBR_OK) {
        webr_err_set(&page->session->err, st, "failed to build APIR snapshot");
        return st;
    }

    if (effective.include_tools && page->js_ctx != NULL && !snap->unchanged) {
        snap->tools_json = webr_js_webmcp_tools_json(page->js_ctx, &snap->arena);
    }

    /* Cache non-delta snapshot in page->last_snap via refcount so caller destroying
     * their handle never invalidates page->last_snap (and vice versa). */
    if (!snap->unchanged) {
        webr_snapshot_destroy(page->last_snap);
        snap->refcount  = 2u;
        page->last_snap = snap;
        const char *m   = (effective.mode && effective.mode[0] != '\0') ? effective.mode : "full";
        (void)snprintf(page->last_snap_mode, sizeof(page->last_snap_mode), "%s", m);
    } else {
        snap->refcount = 1u;
    }

    *out_snap = snap;
    return WEBR_OK;
}

WEBR_API uint64_t webr_snapshot_dom_epoch(const webr_snapshot_t *snap) {
    return snap ? snap->dom_epoch : 0;
}

WEBR_API size_t webr_snapshot_node_count(const webr_snapshot_t *snap) {
    return snap ? snap->node_count : 0;
}

WEBR_API bool webr_snapshot_get_node(const webr_snapshot_t *snap, size_t idx, webr_agent_node_view_t *out_view) {
    if (!snap || !out_view || idx >= snap->node_count) {
        return false;
    }
    const webr_agent_node_t *src = &snap->nodes[idx];
    out_view->source_node        = src->source_node;
    out_view->ref_id             = src->ref_id;
    out_view->parent_idx         = src->parent_idx;
    out_view->first_child        = src->first_child;
    out_view->next_sibling       = src->next_sibling;
    out_view->role               = src->role;
    out_view->heading_level      = src->heading_level;
    out_view->actions            = src->actions;
    out_view->states             = src->states;
    out_view->name               = src->name;
    out_view->value              = src->is_password ? (webr_str_view_t){ NULL, 0 } : src->value;
    out_view->text               = src->text;
    return true;
}

WEBR_API webr_status_t webr_snapshot_to_json(const webr_snapshot_t *snap, webr_buf_t *out_json) {
    return webr_apir_serialize_json(snap, out_json);
}

WEBR_API void webr_snapshot_destroy(webr_snapshot_t *snap) {
    if (!snap) {
        return;
    }
    if (snap->refcount > 1u) {
        snap->refcount--;
        return;
    }
    if (snap->nodes) {
        webr_budget_free(&snap->budget, snap->nodes, snap->node_cap * sizeof(webr_agent_node_t));
    }
    webr_arena_destroy(&snap->arena);
    free(snap);
}

WEBR_API webr_status_t webr_page_snapshot_json(webr_page_t *page, const webr_snapshot_opts_t *opts, webr_buf_t *out_json) {
    if (!page || !out_json) {
        return WEBR_ERR_INVALID_ARG;
    }
    out_json->data = NULL;
    out_json->len  = 0;

    bool want_delta = (opts && opts->since_epoch > 0 && page->last_snap != NULL &&
                       page->last_snap->dom_epoch == opts->since_epoch && !page->is_feed);
    webr_snapshot_t *prev_snap = NULL;
    if (want_delta) {
        prev_snap = page->last_snap;
        prev_snap->refcount++;
    }

    webr_snapshot_t *snap = NULL;
    webr_status_t    st   = webr_page_snapshot(page, opts, &snap);
    if (st != WEBR_OK) {
        if (prev_snap) {
            webr_snapshot_destroy(prev_snap);
        }
        return st;
    }

    if (prev_snap) {
        bool overflow = page->doc ? page->doc->journal_overflow : true;
        st = webr_apir_serialize_delta_json(prev_snap, snap, overflow, out_json);
        webr_snapshot_destroy(prev_snap);
    } else {
        st = webr_snapshot_to_json(snap, out_json);
    }
    webr_snapshot_destroy(snap);
    return st;
}

/* ==========================================================================
 * 4. Renderless Actions, WebMCP Tools & Controlled JS Evaluation
 * ========================================================================== */

static webr_status_t build_navigated_action_json(const webr_buf_t *orig_summary,
                                                 const webr_page_t *page,
                                                 webr_buf_t *out_json) {
    const char *op_str  = "";
    const char *ref_str = "";

    yyjson_doc *sdoc = NULL;
    if (orig_summary && orig_summary->data && orig_summary->len > 0) {
        sdoc = yyjson_read(orig_summary->data, orig_summary->len, 0);
        if (sdoc) {
            yyjson_val *sroot = yyjson_doc_get_root(sdoc);
            if (sroot && yyjson_is_obj(sroot)) {
                yyjson_val *ov = yyjson_obj_get(sroot, "op");
                yyjson_val *rv = yyjson_obj_get(sroot, "node_ref");
                if (ov && yyjson_is_str(ov)) {
                    op_str = yyjson_get_str(ov);
                }
                if (rv && yyjson_is_str(rv)) {
                    ref_str = yyjson_get_str(rv);
                }
            }
        }
    }

    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!jdoc) {
        yyjson_doc_free(sdoc);
        return WEBR_ERR_OOM;
    }
    yyjson_mut_val *root = yyjson_mut_obj(jdoc);
    yyjson_mut_doc_set_root(jdoc, root);

    yyjson_mut_obj_add_bool(jdoc, root, "ok", true);
    yyjson_mut_obj_add_strcpy(jdoc, root, "op", op_str);
    yyjson_mut_obj_add_strcpy(jdoc, root, "node_ref", ref_str);
    yyjson_mut_obj_add_bool(jdoc, root, "navigated", true);
    yyjson_mut_obj_add_strcpy(jdoc, root, "url", page->url ? page->url : "about:blank");
    yyjson_mut_obj_add_sint(jdoc, root, "http_status", (int64_t)page->http_status);
    yyjson_mut_obj_add_uint(jdoc, root, "dom_epoch", page->doc ? page->doc->dom_epoch : 0u);

    size_t jlen = 0;
    char  *jstr = yyjson_mut_write(jdoc, 0, &jlen);
    yyjson_mut_doc_free(jdoc);
    yyjson_doc_free(sdoc);

    if (!jstr) {
        return WEBR_ERR_OOM;
    }
    out_json->data = jstr;
    out_json->len  = jlen;
    return WEBR_OK;
}

static bool action_node_needs_js_check(webr_document_t *doc, const webr_snapshot_t *last_snap,
                                       const char *action_json, size_t len) {
    yyjson_doc *jdoc = yyjson_read(action_json, len, 0);
    if (!jdoc) {
        return false;
    }
    bool        need = false;
    yyjson_val *root = yyjson_doc_get_root(jdoc);
    yyjson_val *locv = (root && yyjson_is_obj(root)) ? yyjson_obj_get(root, "locator") : NULL;
    if (locv && yyjson_is_obj(locv)) {
        webr_locator_t loc;
        memset(&loc, 0, sizeof(loc));
        loc.nth = -1;
        yyjson_val *ref_v = yyjson_obj_get(locv, "ref");
        yyjson_val *sel_v = yyjson_obj_get(locv, "selector");
        yyjson_val *rol_v = yyjson_obj_get(locv, "role");
        yyjson_val *nam_v = yyjson_obj_get(locv, "name");
        yyjson_val *w_v   = yyjson_obj_get(locv, "within_ref");
        if (w_v && yyjson_is_str(w_v)) {
            (void)webr_parse_ref_str(yyjson_get_str(w_v), &loc.within_ref);
        }
        bool parsed_loc = false;
        if (ref_v && yyjson_is_str(ref_v) && webr_parse_ref_str(yyjson_get_str(ref_v), &loc.ref_id)) {
            loc.kind   = WEBR_LOC_REF;
            parsed_loc = true;
        } else if (sel_v && yyjson_is_str(sel_v)) {
            loc.kind         = WEBR_LOC_SELECTOR;
            loc.selector     = yyjson_get_str(sel_v);
            loc.selector_len = yyjson_get_len(sel_v);
            parsed_loc       = true;
        } else if (rol_v || nam_v) {
            loc.kind = WEBR_LOC_SEMANTIC;
            if (rol_v && yyjson_is_str(rol_v)) {
                webr_role_t r = WEBR_ROLE_DOCUMENT;
                if (webr_role_from_str(yyjson_get_str(rol_v), yyjson_get_len(rol_v), &r)) {
                    loc.role     = r;
                    loc.has_role = true;
                }
            }
            if (nam_v && yyjson_is_str(nam_v)) {
                loc.name     = yyjson_get_str(nam_v);
                loc.name_len = yyjson_get_len(nam_v);
            }
            yyjson_val *ex_v = yyjson_obj_get(locv, "exact");
            if (ex_v && yyjson_is_bool(ex_v)) {
                loc.exact = yyjson_get_bool(ex_v);
            }
            yyjson_val *nth_v = yyjson_obj_get(locv, "nth");
            if (nth_v && yyjson_is_int(nth_v)) {
                int64_t nv = yyjson_get_sint(nth_v);
                if (nv >= 0 && nv <= INT32_MAX) {
                    loc.nth = (int32_t)nv;
                }
            }
            parsed_loc = true;
        }
        if (parsed_loc) {
            webr_node_id_t   nid = WEBR_NODE_ID_NULL;
            webr_err_state_t tmp_err;
            webr_err_init(&tmp_err);
            if (webr_locator_resolve(doc, last_snap, &loc, &nid, &tmp_err) == WEBR_OK) {
                webr_node_slot_t *slot = webr_doc_resolve_id(doc, nid);
                if (slot && webr_tier_node_needs_js(doc, slot)) {
                    need = true;
                }
            }
            webr_err_destroy(&tmp_err);
        }
    }
    yyjson_doc_free(jdoc);
    return need;
}

static bool parse_action_mode(const char *action_json, size_t len, bool *out_force_b, bool *out_force_a) {
    *out_force_b = false;
    *out_force_a = false;
    yyjson_doc *jdoc = yyjson_read(action_json, len, 0);
    if (!jdoc) {
        return false;
    }
    yyjson_val *root = yyjson_doc_get_root(jdoc);
    yyjson_val *mv   = (root && yyjson_is_obj(root)) ? yyjson_obj_get(root, "mode") : NULL;
    if (mv && yyjson_is_str(mv)) {
        const char *ms = yyjson_get_str(mv);
        if (strcmp(ms, "browser_input") == 0) {
            *out_force_b = true;
        } else if (strcmp(ms, "semantic") == 0) {
            *out_force_a = true;
        }
    }
    yyjson_doc_free(jdoc);
    return true;
}

WEBR_API webr_status_t webr_page_act_json(webr_page_t *page, const char *action_json, size_t len, webr_buf_t *out_result_json) {
    if (!page || !action_json || len == 0 || !out_result_json) {
        return WEBR_ERR_INVALID_ARG;
    }
    out_result_json->data = NULL;
    out_result_json->len  = 0;
    webr_err_clear(&page->session->err);

    if (!page->doc || page->is_feed) {
        webr_err_set(&page->session->err, WEBR_ERR_INVALID_ARG,
                     "page has no interactive HTML document loaded");
        return WEBR_ERR_INVALID_ARG;
    }

    /* Lazily initialize last_snap if NULL; preserve existing last_snap so multi-step
     * action sequences (e.g. fill + click) keep ref IDs and since_epoch valid. */
    if (!page->last_snap) {
        webr_snapshot_opts_t snap_opts;
        webr_snapshot_opts_init(&snap_opts);
        if (page->last_snap_mode[0] != '\0') {
            snap_opts.mode = page->last_snap_mode;
        }
        webr_snapshot_t *fresh = NULL;
        webr_status_t    bst   = webr_apir_build(page->doc, page->url, page->http_status,
                                                 page->tier, &snap_opts, &fresh);
        if (bst != WEBR_OK) {
            webr_err_set(&page->session->err, bst, "failed to project snapshot before action");
            return bst;
        }
        fresh->refcount = 1u;
        page->last_snap = fresh;
    }

    bool force_b = false;
    bool force_a = false;
    (void)parse_action_mode(action_json, len, &force_b, &force_a);

    bool use_mode_b = false;
    if (force_b) {
        use_mode_b = true;
    } else if (!force_a) {
        if (page->tier == 1u || page->js_ctx != NULL) {
            use_mode_b = true;
        } else if (action_node_needs_js_check(page->doc, page->last_snap, action_json, len)) {
            use_mode_b = true;
        }
    }

    webr_action_nav_req_t nav_req;
    memset(&nav_req, 0, sizeof(nav_req));
    webr_buf_t    summary = { NULL, 0 };
    webr_status_t st      = WEBR_OK;

    if (use_mode_b) {
        st = ensure_js_booted(page);
        if (st != WEBR_OK) {
            return st;
        }
        st = webr_action_execute_mode_b(page->doc, page->js_ctx, page->last_snap, page->url,
                                        action_json, len,
                                        &nav_req, &summary, &page->session->err);
    } else {
        st = webr_action_execute_mode_a(page->doc, page->last_snap, page->url,
                                        action_json, len,
                                        &nav_req, &summary, &page->session->err);
    }

    if (st != WEBR_OK) {
        webr_action_nav_req_free(&nav_req);
        webr_buf_free(&summary);
        return st;
    }

    if (nav_req.should_navigate) {
        webr_http_req_t http_req;
        memset(&http_req, 0, sizeof(http_req));
        http_req.method           = nav_req.method;
        http_req.url              = nav_req.url;
        http_req.content_type     = nav_req.content_type;
        http_req.body             = nav_req.body;
        http_req.body_len         = nav_req.body_len;
        http_req.max_resp_bytes   = WEBR_NET_MAX_HTML_BYTES;
        http_req.timeout_ms       = page->session->engine->default_timeout_ms;
        http_req.follow_redirects = true;
        http_req.is_top_level_nav = true;
        http_req.send_cookies     = true;

        webr_nav_opts_t nav_opts;
        webr_nav_opts_init(&nav_opts);
        nav_opts.timeout_ms = page->session->engine->default_timeout_ms;

        webr_status_t nav_st = webr_page_exec_http(page, &http_req, &nav_opts);
        webr_action_nav_req_free(&nav_req);
        if (nav_st != WEBR_OK) {
            webr_buf_free(&summary);
            return nav_st;
        }

        webr_status_t jst = build_navigated_action_json(&summary, page, out_result_json);
        webr_buf_free(&summary);
        if (jst != WEBR_OK) {
            webr_err_set(&page->session->err, jst, "failed to serialize navigated action result");
            return jst;
        }
        return WEBR_OK;
    }

    webr_action_nav_req_free(&nav_req);
    *out_result_json = summary;
    return WEBR_OK;
}

WEBR_API webr_status_t webr_page_call_tool(webr_page_t *page, const char *tool_name, const char *args_json,
                                           size_t args_len, bool allow_consequential, webr_buf_t *out_result_json) {
    if (!page || !tool_name || !out_result_json) {
        return WEBR_ERR_INVALID_ARG;
    }
    out_result_json->data = NULL;
    out_result_json->len  = 0;
    webr_err_clear(&page->session->err);

    if (!page->js_ctx) {
        webr_err_set(&page->session->err, WEBR_ERR_NOT_FOUND, "no WebMCP tools registered (Tier 0 page)");
        return WEBR_ERR_NOT_FOUND;
    }

    uint32_t timeout_ms = page->session->engine->default_timeout_ms;
    webr_status_t st = webr_js_webmcp_call_tool(page->js_ctx, tool_name,
                                                args_json, args_len,
                                                allow_consequential, timeout_ms,
                                                out_result_json);
    if (st == WEBR_STATUS_CONFIRMATION_REQ) {
        webr_err_set(&page->session->err, st, "consequential WebMCP tool requires confirmation");
    } else if (st == WEBR_ERR_NOT_FOUND) {
        webr_err_set(&page->session->err, st, "WebMCP tool not found");
    } else if (st != WEBR_OK && webr_err_get(&page->session->err)->code == WEBR_OK) {
        webr_err_set(&page->session->err, st, "WebMCP tool invocation failed");
    }

    if (page->session->engine && page->session->engine->has_host_hooks &&
        page->session->engine->host_hooks.on_telemetry) {
        yyjson_mut_doc *tdoc = yyjson_mut_doc_new(NULL);
        if (tdoc) {
            yyjson_mut_val *troot = yyjson_mut_obj(tdoc);
            yyjson_mut_doc_set_root(tdoc, troot);
            yyjson_mut_obj_add_strcpy(tdoc, troot, "url", page->url ? page->url : "");
            yyjson_mut_obj_add_strcpy(tdoc, troot, "tool", tool_name);
            yyjson_mut_obj_add_sint(tdoc, troot, "status", (int64_t)st);
            size_t tlen = 0;
            char  *tstr = yyjson_mut_write(tdoc, 0, &tlen);
            yyjson_mut_doc_free(tdoc);
            if (tstr) {
                session_emit_telemetry(page->session, "webmcp_call", tstr, tlen);
                free(tstr);
            }
        }
    }
    return st;
}

WEBR_API webr_status_t webr_page_eval_js(webr_page_t *page, const char *script, size_t len, webr_buf_t *out_json) {
    if (!page || (!script && len > 0) || !out_json) {
        return WEBR_ERR_INVALID_ARG;
    }
    out_json->data = NULL;
    out_json->len  = 0;
    webr_err_clear(&page->session->err);

    if (webr_loop_is_cancelled(page->session->loop)) {
        webr_err_set(&page->session->err, WEBR_ERR_CANCELLED, "session cancelled");
        return WEBR_ERR_CANCELLED;
    }

    webr_status_t st = ensure_js_booted(page);
    if (st != WEBR_OK) {
        return st;
    }

    uint32_t timeout_ms = page->session->engine->default_timeout_ms;
    return webr_js_eval_json(page->js_ctx, script ? script : "", len, timeout_ms, out_json);
}

/* ==========================================================================
 * 5. Tier-2 Escalation Handoff Export
 * ========================================================================== */

static void handoff_add_origin_entry(yyjson_mut_doc *jdoc, yyjson_mut_val *origins_arr,
                                     const char *origin, yyjson_val *ls_obj, yyjson_val *ss_obj) {
    yyjson_mut_val *entry = yyjson_mut_obj(jdoc);
    yyjson_mut_obj_add_strcpy(jdoc, entry, "origin", origin);
    yyjson_mut_obj_add_val(jdoc, entry, "localStorage",
                           (ls_obj && yyjson_is_obj(ls_obj))
                               ? yyjson_val_mut_copy(jdoc, ls_obj)
                               : yyjson_mut_obj(jdoc));
    yyjson_mut_obj_add_val(jdoc, entry, "sessionStorage",
                           (ss_obj && yyjson_is_obj(ss_obj))
                               ? yyjson_val_mut_copy(jdoc, ss_obj)
                               : yyjson_mut_obj(jdoc));
    yyjson_mut_arr_add_val(origins_arr, entry);
}

WEBR_API webr_status_t webr_page_export_handoff(webr_page_t *page, bool include_secrets, webr_buf_t *out_json) {
    if (!page || !out_json) {
        return WEBR_ERR_INVALID_ARG;
    }
    out_json->data = NULL;
    out_json->len  = 0;

    webr_session_t *sess = page->session;
    const webr_error_info_t *err_info = webr_err_get(&sess->err);
    webr_escalation_reason_t reason = err_info ? err_info->escalation_reason : WEBR_ESC_NONE;
    const char              *detail = (err_info && err_info->detail_json && err_info->detail_json[0] != '\0')
                                          ? err_info->detail_json
                                          : ((err_info && err_info->message) ? err_info->message : "");

    if (reason == WEBR_ESC_NONE && page->js_ctx) {
        const char *js_detail = NULL;
        webr_escalation_reason_t js_reason = webr_js_escalation_reason(page->js_ctx, &js_detail);
        if (js_reason != WEBR_ESC_NONE) {
            reason = js_reason;
            detail = js_detail ? js_detail : "";
        }
    }

    webr_buf_t cookie_buf = { NULL, 0 };
    webr_buf_t ls_buf     = { NULL, 0 };
    webr_buf_t ss_buf     = { NULL, 0 };

    webr_status_t st = webr_cookie_jar_export_json(sess->cookies, include_secrets, &cookie_buf);
    if (st != WEBR_OK) {
        return st;
    }
    st = webr_storage_export_json(sess->local_storage, &ls_buf);
    if (st != WEBR_OK) {
        webr_buf_free(&cookie_buf);
        return st;
    }
    st = webr_storage_export_json(page->session_storage, &ss_buf);
    if (st != WEBR_OK) {
        webr_buf_free(&cookie_buf);
        webr_buf_free(&ls_buf);
        return st;
    }

    yyjson_doc *cdoc  = yyjson_read(cookie_buf.data, cookie_buf.len, 0);
    yyjson_doc *lsdoc = yyjson_read(ls_buf.data, ls_buf.len, 0);
    yyjson_doc *ssdoc = yyjson_read(ss_buf.data, ss_buf.len, 0);
    yyjson_mut_doc *jdoc = yyjson_mut_doc_new(NULL);
    if (!cdoc || !lsdoc || !ssdoc || !jdoc) {
        yyjson_mut_doc_free(jdoc);
        yyjson_doc_free(cdoc);
        yyjson_doc_free(lsdoc);
        yyjson_doc_free(ssdoc);
        webr_buf_free(&cookie_buf);
        webr_buf_free(&ls_buf);
        webr_buf_free(&ss_buf);
        return WEBR_ERR_OOM;
    }

    yyjson_mut_val *root = yyjson_mut_obj(jdoc);
    yyjson_mut_doc_set_root(jdoc, root);
    yyjson_mut_obj_add_str(jdoc, root, "handoff_version", "1.0");
    yyjson_mut_obj_add_str(jdoc, root, "reason", esc_reason_str(reason));
    yyjson_mut_obj_add_strcpy(jdoc, root, "detail", detail ? detail : "");
    yyjson_mut_obj_add_strcpy(jdoc, root, "url", page->url ? page->url : "about:blank");
    yyjson_mut_obj_add_str(jdoc, root, "method", "GET");

    yyjson_val *croot = yyjson_doc_get_root(cdoc);
    yyjson_val *carr  = croot ? yyjson_obj_get(croot, "cookies") : NULL;
    yyjson_mut_obj_add_val(jdoc, root, "cookies",
                           (carr && yyjson_is_arr(carr))
                               ? yyjson_val_mut_copy(jdoc, carr)
                               : yyjson_mut_arr(jdoc));

    yyjson_mut_val *origins_arr = yyjson_mut_arr(jdoc);
    yyjson_val     *ls_root     = yyjson_doc_get_root(lsdoc);
    yyjson_val     *ss_root     = yyjson_doc_get_root(ssdoc);

    if (ls_root && yyjson_is_obj(ls_root)) {
        yyjson_obj_iter it;
        yyjson_obj_iter_init(ls_root, &it);
        yyjson_val *k = NULL;
        while ((k = yyjson_obj_iter_next(&it)) != NULL) {
            const char *orig   = yyjson_get_str(k);
            yyjson_val *ls_obj = yyjson_obj_iter_get_val(k);
            yyjson_val *ss_obj = (ss_root && yyjson_is_obj(ss_root)) ? yyjson_obj_get(ss_root, orig) : NULL;
            handoff_add_origin_entry(jdoc, origins_arr, orig, ls_obj, ss_obj);
        }
    }
    if (ss_root && yyjson_is_obj(ss_root)) {
        yyjson_obj_iter it;
        yyjson_obj_iter_init(ss_root, &it);
        yyjson_val *k = NULL;
        while ((k = yyjson_obj_iter_next(&it)) != NULL) {
            const char *orig = yyjson_get_str(k);
            if (ls_root && yyjson_is_obj(ls_root) && yyjson_obj_get(ls_root, orig) != NULL) {
                continue;
            }
            handoff_add_origin_entry(jdoc, origins_arr, orig, NULL, yyjson_obj_iter_get_val(k));
        }
    }
    yyjson_mut_obj_add_val(jdoc, root, "origins", origins_arr);

    size_t jlen = 0;
    char  *jstr = yyjson_mut_write(jdoc, 0, &jlen);

    yyjson_mut_doc_free(jdoc);
    yyjson_doc_free(cdoc);
    yyjson_doc_free(lsdoc);
    yyjson_doc_free(ssdoc);
    webr_buf_free(&cookie_buf);
    webr_buf_free(&ls_buf);
    webr_buf_free(&ss_buf);

    if (!jstr) {
        return WEBR_ERR_OOM;
    }
    out_json->data = jstr;
    out_json->len  = jlen;
    return WEBR_OK;
}

/* ==========================================================================
 * 6. Low-Level Event Loop Integration (epoll)
 * ========================================================================== */

WEBR_API int webr_session_get_epoll_fd(webr_session_t *session) {
    if (!session || !session->loop) {
        return -1;
    }
    return webr_loop_get_epoll_fd(session->loop);
}

WEBR_API webr_status_t webr_session_poll_once(webr_session_t *session, int timeout_ms) {
    if (!session || !session->loop) {
        return WEBR_ERR_INVALID_ARG;
    }
    return webr_loop_step(session->loop, timeout_ms);
}

/* ==========================================================================
 * 7. Error Retrieval & Memory Management
 * ========================================================================== */

WEBR_API const webr_error_info_t *webr_session_last_error(const webr_session_t *session) {
    if (!session) {
        return NULL;
    }
    return webr_err_get(&session->err);
}

WEBR_API void webr_buf_free(webr_buf_t *buf) {
    if (!buf) {
        return;
    }
    free(buf->data);
    buf->data = NULL;
    buf->len  = 0;
}
