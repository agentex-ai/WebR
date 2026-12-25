#include "js/webr_js_internal.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==========================================================================
 * WebR Tier-1 ESM Loader, Document Script Scheduler & Tier 0->1 Heuristics
 * ========================================================================== */

#define WEBR_ESM_MAX_DEPTH    16u
#define WEBR_ESM_MAX_MODULES  64u

static char *ldr_strndup(const char *s, size_t len) {
    char *p;
    if (!s) return NULL;
    p = (char *)malloc(len + 1u);
    if (!p) return NULL;
    if (len > 0u) memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

static char *ldr_strdup(const char *s) {
    return s ? ldr_strndup(s, strlen(s)) : NULL;
}

/* Case-insensitive substring search */
static bool ldr_contains_ci(const char *hay, size_t hay_len, const char *needle) {
    size_t nlen, i, j;
    if (!hay || !needle) return false;
    nlen = strlen(needle);
    if (nlen == 0u || nlen > hay_len) return false;
    for (i = 0; i + nlen <= hay_len; i++) {
        for (j = 0; j < nlen; j++) {
            unsigned char a = (unsigned char)hay[i + j];
            unsigned char b = (unsigned char)needle[j];
            if (tolower(a) != tolower(b)) break;
        }
        if (j == nlen) return true;
    }
    return false;
}

/* ==========================================================================
 * 1. Import Map & ESM Resolution (JS_SetModuleLoaderFunc)
 * ========================================================================== */
typedef struct webr_im_entry {
    char *specifier;
    char *target;
} webr_im_entry_t;

typedef struct webr_im_scope {
    char            *prefix;
    webr_im_entry_t *entries;
    size_t           count;
    size_t           cap;
} webr_im_scope_t;

struct webr_js_import_map {
    webr_im_entry_t *imports;
    size_t           import_count;
    size_t           import_cap;
    webr_im_scope_t *scopes;
    size_t           scope_count;
    size_t           scope_cap;
};

static void im_add_entry(webr_im_entry_t **arr, size_t *count, size_t *cap,
                         const char *spec, const char *target) {
    size_t i;
    for (i = 0; i < *count; i++) {
        if (strcmp((*arr)[i].specifier, spec) == 0) {
            free((*arr)[i].target);
            (*arr)[i].target = ldr_strdup(target);
            return;
        }
    }
    if (*count == *cap) {
        size_t nc = *cap ? *cap * 2u : 8u;
        webr_im_entry_t *nb = (webr_im_entry_t *)realloc(*arr, nc * sizeof(*nb));
        if (!nb) return;
        *arr = nb;
        *cap = nc;
    }
    (*arr)[*count].specifier = ldr_strdup(spec);
    (*arr)[*count].target = ldr_strdup(target);
    (*count)++;
}

static bool im_match_entries(const webr_im_entry_t *entries, size_t count,
                             const char *spec, webr_sbuf_t *out) {
    size_t i;
    size_t best_len = 0;
    const webr_im_entry_t *best = NULL;

    for (i = 0; i < count; i++) {
        const char *k = entries[i].specifier;
        size_t klen = strlen(k);
        if (strcmp(k, spec) == 0) {
            webr_sbuf_clear(out);
            webr_sbuf_append_str(out, entries[i].target);
            return true;
        }
        if (klen > 0u && k[klen - 1u] == '/' &&
            strncmp(spec, k, klen) == 0 && klen > best_len) {
            best = &entries[i];
            best_len = klen;
        }
    }
    if (best) {
        webr_sbuf_clear(out);
        webr_sbuf_append_str(out, best->target);
        webr_sbuf_append_str(out, spec + best_len);
        return true;
    }
    return false;
}

static void im_free(webr_js_import_map_t *im) {
    size_t i, j;
    if (!im) return;
    for (i = 0; i < im->import_count; i++) {
        free(im->imports[i].specifier);
        free(im->imports[i].target);
    }
    free(im->imports);
    for (i = 0; i < im->scope_count; i++) {
        free(im->scopes[i].prefix);
        for (j = 0; j < im->scopes[i].count; j++) {
            free(im->scopes[i].entries[j].specifier);
            free(im->scopes[i].entries[j].target);
        }
        free(im->scopes[i].entries);
    }
    free(im->scopes);
    free(im);
}

static void im_parse_map_obj(JSContext *ctx, JSValueConst obj, const char *base_url,
                             webr_im_entry_t **arr, size_t *count, size_t *cap) {
    JSPropertyEnum *tab = NULL;
    uint32_t n = 0, i;
    if (!JS_IsObject(obj)) return;
    if (JS_GetOwnPropertyNames(ctx, &tab, &n, obj,
                               JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) != 0) {
        return;
    }
    for (i = 0; i < n; i++) {
        const char *spec = JS_AtomToCString(ctx, tab[i].atom);
        JSValue tv = JS_GetProperty(ctx, obj, tab[i].atom);
        if (spec && JS_IsString(tv)) {
            const char *raw_t = JS_ToCString(ctx, tv);
            if (raw_t) {
                webr_parsed_url_t pu;
                memset(&pu, 0, sizeof(pu));
                if (webr_url_parse(raw_t, base_url, &pu)) {
                    im_add_entry(arr, count, cap, spec, pu.href);
                    webr_url_free(&pu);
                } else {
                    im_add_entry(arr, count, cap, spec, raw_t);
                }
                JS_FreeCString(ctx, raw_t);
            }
        }
        JS_FreeCString(ctx, spec);
        JS_FreeValue(ctx, tv);
    }
    JS_FreePropertyEnum(ctx, tab, n);
}

static void webr_loader_parse_importmap(webr_js_ctx_t *jctx, const char *json,
                                        size_t len, const char *base_url) {
    JSContext *ctx = jctx->ctx;
    JSValue root, imports_v, scopes_v;

    if (!json || len == 0u) return;
    root = JS_ParseJSON(ctx, json, len, "<importmap>");
    if (JS_IsException(root)) {
        webr_js_record_exception(jctx, "importmap");
        return;
    }
    if (!JS_IsObject(root)) {
        JS_FreeValue(ctx, root);
        return;
    }
    if (!jctx->import_map) {
        jctx->import_map = (webr_js_import_map_t *)calloc(1, sizeof(*jctx->import_map));
        if (!jctx->import_map) { JS_FreeValue(ctx, root); return; }
    }

    imports_v = JS_GetPropertyStr(ctx, root, "imports");
    if (JS_IsObject(imports_v)) {
        im_parse_map_obj(ctx, imports_v, base_url,
                         &jctx->import_map->imports,
                         &jctx->import_map->import_count,
                         &jctx->import_map->import_cap);
    }
    JS_FreeValue(ctx, imports_v);

    scopes_v = JS_GetPropertyStr(ctx, root, "scopes");
    if (JS_IsObject(scopes_v)) {
        JSPropertyEnum *tab = NULL;
        uint32_t n = 0, i;
        if (JS_GetOwnPropertyNames(ctx, &tab, &n, scopes_v,
                                   JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
            for (i = 0; i < n; i++) {
                const char *sk = JS_AtomToCString(ctx, tab[i].atom);
                JSValue smap = JS_GetProperty(ctx, scopes_v, tab[i].atom);
                if (sk && JS_IsObject(smap)) {
                    webr_parsed_url_t spu;
                    const char *resolved_scope = sk;
                    webr_im_scope_t *sc;
                    memset(&spu, 0, sizeof(spu));
                    if (webr_url_parse(sk, base_url, &spu)) resolved_scope = spu.href;

                    if (jctx->import_map->scope_count == jctx->import_map->scope_cap) {
                        size_t nc = jctx->import_map->scope_cap ? jctx->import_map->scope_cap * 2u : 4u;
                        webr_im_scope_t *nb = (webr_im_scope_t *)realloc(
                            jctx->import_map->scopes, nc * sizeof(*nb));
                        if (!nb) {
                            webr_url_free(&spu);
                            JS_FreeCString(ctx, sk);
                            JS_FreeValue(ctx, smap);
                            break;
                        }
                        jctx->import_map->scopes = nb;
                        jctx->import_map->scope_cap = nc;
                    }
                    sc = &jctx->import_map->scopes[jctx->import_map->scope_count++];
                    memset(sc, 0, sizeof(*sc));
                    sc->prefix = ldr_strdup(resolved_scope);
                    im_parse_map_obj(ctx, smap, base_url, &sc->entries, &sc->count, &sc->cap);
                    webr_url_free(&spu);
                }
                JS_FreeCString(ctx, sk);
                JS_FreeValue(ctx, smap);
            }
            JS_FreePropertyEnum(ctx, tab, n);
        }
    }
    JS_FreeValue(ctx, scopes_v);
    JS_FreeValue(ctx, root);
}

static bool webr_loader_resolve_spec(webr_js_ctx_t *jctx, const char *base_name,
                                     const char *spec, webr_sbuf_t *out) {
    const char *eff_base = (base_name && (strncmp(base_name, "http://", 7) == 0 ||
                                          strncmp(base_name, "https://", 8) == 0))
                           ? base_name
                           : jctx->current_url;
    webr_parsed_url_t pu;

    if (!spec || !spec[0]) return false;

    /* 1. Import map scopes (longest matching scope prefix) */
    if (jctx->import_map) {
        if (eff_base && jctx->import_map->scope_count > 0u) {
            size_t i, best_slen = 0;
            const webr_im_scope_t *best_sc = NULL;
            for (i = 0; i < jctx->import_map->scope_count; i++) {
                size_t slen = strlen(jctx->import_map->scopes[i].prefix);
                if (strncmp(eff_base, jctx->import_map->scopes[i].prefix, slen) == 0 &&
                    slen > best_slen) {
                    best_slen = slen;
                    best_sc = &jctx->import_map->scopes[i];
                }
            }
            if (best_sc && im_match_entries(best_sc->entries, best_sc->count, spec, out)) {
                return true;
            }
        }
        /* 2. Top-level import map */
        if (im_match_entries(jctx->import_map->imports, jctx->import_map->import_count, spec, out)) {
            return true;
        }
    }

    /* 3. Explicit cache hit (e.g. virtual module name) */
    {
        void *cached = NULL;
        if (webr_map_get_cstr(&jctx->module_cache, spec, &cached)) {
            webr_sbuf_clear(out);
            webr_sbuf_append_str(out, spec);
            return true;
        }
    }

    /* 4. Relative or absolute URL */
    if (spec[0] == '/' || (spec[0] == '.' && (spec[1] == '/' || spec[1] == '.')) ||
        strncmp(spec, "http://", 7) == 0 || strncmp(spec, "https://", 8) == 0) {
        memset(&pu, 0, sizeof(pu));
        if (webr_url_parse(spec, eff_base, &pu)) {
            webr_sbuf_clear(out);
            webr_sbuf_append_str(out, pu.href);
            webr_url_free(&pu);
            return true;
        }
        webr_url_free(&pu);
    }
    return false;
}

static bool webr_loader_fetch_script(webr_js_ctx_t *jctx, const char *url,
                                     char **out_code, size_t *out_len) {
    webr_http_req_t req;
    webr_http_resp_t resp;
    webr_status_t st;

    *out_code = NULL;
    *out_len = 0;
    if (!jctx->env.net || !url) return false;

    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    req.method = "GET";
    req.url = url;
    req.max_resp_bytes = WEBR_NET_MAX_JS_BYTES;
    req.timeout_ms = jctx->env.exec_timeout_ms ? jctx->env.exec_timeout_ms : 5000u;
    req.follow_redirects = true;
    req.is_top_level_nav = false;
    req.send_cookies = true;

    st = webr_net_fetch_sync(jctx->env.net, &req, NULL, NULL, NULL, &resp);
    if (st == WEBR_OK && resp.status_code >= 200 && resp.status_code < 300 && resp.body) {
        *out_code = ldr_strndup(resp.body, resp.body_len);
        *out_len = resp.body_len;
        webr_http_resp_free(&resp);
        return (*out_code != NULL);
    }
    webr_http_resp_free(&resp);
    return false;
}

static void webr_loader_cache_put(webr_js_ctx_t *jctx, const char *url, const char *src, size_t len) {
    void *old = NULL;
    char *copy;
    if (!url || !src) return;
    copy = ldr_strndup(src, len);
    if (!copy) return;
    if (webr_map_set_cstr(&jctx->module_cache, url, copy, &old)) {
        free(old);
    } else {
        free(copy);
    }
}

static char *webr_module_normalize(JSContext *ctx, const char *module_base_name,
                                   const char *module_name, void *opaque) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)opaque;
    webr_sbuf_t resolved;
    char *out;

    webr_sbuf_init(&resolved, NULL);
    if (!webr_loader_resolve_spec(jctx, module_base_name, module_name, &resolved)) {
        webr_sbuf_free(&resolved);
        JS_ThrowReferenceError(ctx, "Unable to resolve module specifier '%s'", module_name);
        return NULL;
    }
    out = js_strdup(ctx, resolved.data ? resolved.data : "");
    webr_sbuf_free(&resolved);
    return out;
}

static JSModuleDef *webr_module_loader(JSContext *ctx, const char *module_name, void *opaque) {
    webr_js_ctx_t *jctx = (webr_js_ctx_t *)opaque;
    void *val = NULL;
    const char *src = NULL;
    JSValue func_val, meta;
    JSModuleDef *m;

    if (webr_map_get_cstr(&jctx->module_cache, module_name, &val)) {
        src = (const char *)val;
    } else if (webr_map_count(&jctx->module_cache) < WEBR_ESM_MAX_MODULES &&
               (strncmp(module_name, "http://", 7) == 0 || strncmp(module_name, "https://", 8) == 0)) {
        char *fetched = NULL;
        size_t flen = 0;
        if (webr_loader_fetch_script(jctx, module_name, &fetched, &flen)) {
            webr_loader_cache_put(jctx, module_name, fetched, flen);
            free(fetched);
            if (webr_map_get_cstr(&jctx->module_cache, module_name, &val)) {
                src = (const char *)val;
            }
        }
    }

    if (!src) {
        JS_ThrowReferenceError(ctx, "Could not load ES module '%s'", module_name);
        return NULL;
    }

    func_val = JS_Eval(ctx, src, strlen(src), module_name,
                       JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(func_val)) return NULL;

    m = (JSModuleDef *)JS_VALUE_GET_PTR(func_val);
    meta = JS_GetImportMeta(ctx, m);
    if (!JS_IsException(meta)) {
        JS_DefinePropertyValueStr(ctx, meta, "url", JS_NewString(ctx, module_name), JS_PROP_C_W_E);
        JS_FreeValue(ctx, meta);
    }
    JS_FreeValue(ctx, func_val);
    return m;
}

bool webr_js_init_loader(webr_js_ctx_t *jctx) {
    if (!jctx || !jctx->rt) return false;
    if (!jctx->module_cache.entries && jctx->module_cache.cap == 0u) {
        webr_map_init(&jctx->module_cache, &jctx->js_budget);
    }
    JS_SetModuleLoaderFunc(jctx->rt, webr_module_normalize, webr_module_loader, jctx);
    return true;
}

void webr_js_cleanup_loader(webr_js_ctx_t *jctx) {
    webr_map_iter_t it;
    webr_str_view_t k;
    void *v;
    if (!jctx) return;
    if (jctx->rt) {
        JS_SetModuleLoaderFunc(jctx->rt, NULL, NULL, NULL);
    }
    webr_map_iter_init(&it, &jctx->module_cache);
    while (webr_map_iter_next(&it, &k, &v)) {
        free(v);
    }
    webr_map_destroy(&jctx->module_cache);
    im_free(jctx->import_map);
    jctx->import_map = NULL;
}

/* ==========================================================================
 * 2. Static ESM Import Dependency Pre-Fetcher (cap depth 16, 64 modules)
 * ========================================================================== */
static bool is_ident_char(unsigned char c) {
    return isalnum(c) || c == '_' || c == '$';
}

static size_t skip_ws_and_comments(const char *s, size_t len, size_t i) {
    while (i < len) {
        if (isspace((unsigned char)s[i])) {
            i++;
        } else if (i + 1u < len && s[i] == '/' && s[i + 1u] == '/') {
            i += 2u;
            while (i < len && s[i] != '\n') i++;
        } else if (i + 1u < len && s[i] == '/' && s[i + 1u] == '*') {
            i += 2u;
            while (i + 1u < len && !(s[i] == '*' && s[i + 1u] == '/')) i++;
            if (i + 1u < len) i += 2u;
        } else {
            break;
        }
    }
    return i;
}

static size_t scan_quoted_spec(const char *s, size_t len, size_t i,
                               char **out_spec) {
    char q;
    size_t start;
    *out_spec = NULL;
    if (i >= len || (s[i] != '"' && s[i] != '\'')) return i;
    q = s[i++];
    start = i;
    while (i < len && s[i] != q) {
        if (s[i] == '\\' && i + 1u < len) i += 2u;
        else i++;
    }
    if (i < len && s[i] == q) {
        *out_spec = ldr_strndup(s + start, i - start);
        i++;
    }
    return i;
}

static void webr_prefetch_module_deps(webr_js_ctx_t *jctx, const char *base_url,
                                      const char *src, size_t len, uint32_t depth) {
    size_t i = 0;
    if (!src || len == 0u || depth >= WEBR_ESM_MAX_DEPTH) return;
    if (webr_map_count(&jctx->module_cache) >= WEBR_ESM_MAX_MODULES) return;

    while (i < len) {
        i = skip_ws_and_comments(src, len, i);
        if (i >= len) break;

        /* Skip string literals & template literals outside import/export */
        if (src[i] == '"' || src[i] == '\'' || src[i] == '`') {
            char q = src[i++];
            while (i < len && src[i] != q) {
                if (src[i] == '\\' && i + 1u < len) i += 2u;
                else i++;
            }
            if (i < len) i++;
            continue;
        }

        /* Check keyword boundary for 'import' or 'export' */
        bool prev_ok = (i == 0u || !is_ident_char((unsigned char)src[i - 1u]));
        bool is_imp = prev_ok && (i + 6u <= len) && memcmp(src + i, "import", 6) == 0 &&
                      (i + 6u == len || !is_ident_char((unsigned char)src[i + 6u]));
        bool is_exp = prev_ok && (i + 6u <= len) && memcmp(src + i, "export", 6) == 0 &&
                      (i + 6u == len || !is_ident_char((unsigned char)src[i + 6u]));

        if (is_imp || is_exp) {
            size_t j = skip_ws_and_comments(src, len, i + 6u);
            char *spec = NULL;

            if (is_imp && j < len && (src[j] == '"' || src[j] == '\'')) {
                /* Bare side-effect import "spec" */
                j = scan_quoted_spec(src, len, j, &spec);
            } else if (is_imp && j < len && (src[j] == '(' || src[j] == '.')) {
                /* Dynamic import(...) or import.meta — skip */
                i += 6u;
                continue;
            } else {
                /* Scan forward up to ';' or newline-terminated clause for 'from "spec"' */
                size_t k = j;
                int brace_depth = 0;
                while (k < len) {
                    k = skip_ws_and_comments(src, len, k);
                    if (k >= len) break;
                    if (src[k] == '{') { brace_depth++; k++; continue; }
                    if (src[k] == '}') { if (brace_depth > 0) brace_depth--; k++; continue; }
                    if (brace_depth == 0 && src[k] == ';') { k++; break; }
                    if (brace_depth == 0 && k + 4u <= len && memcmp(src + k, "from", 4) == 0 &&
                        (k == 0u || !is_ident_char((unsigned char)src[k - 1u])) &&
                        (k + 4u == len || !is_ident_char((unsigned char)src[k + 4u]))) {
                        size_t qpos = skip_ws_and_comments(src, len, k + 4u);
                        if (qpos < len && (src[qpos] == '"' || src[qpos] == '\'')) {
                            k = scan_quoted_spec(src, len, qpos, &spec);
                        }
                        break;
                    }
                    if (src[k] == '"' || src[k] == '\'' || src[k] == '`') {
                        char q = src[k++];
                        while (k < len && src[k] != q) {
                            if (src[k] == '\\' && k + 1u < len) k += 2u;
                            else k++;
                        }
                        if (k < len) k++;
                        continue;
                    }
                    k++;
                }
                j = k;
            }

            if (spec) {
                webr_sbuf_t abs_url;
                webr_sbuf_init(&abs_url, NULL);
                if (webr_loader_resolve_spec(jctx, base_url, spec, &abs_url) && abs_url.len > 0u) {
                    void *existing = NULL;
                    if (!webr_map_get_cstr(&jctx->module_cache, abs_url.data, &existing) &&
                        webr_map_count(&jctx->module_cache) < WEBR_ESM_MAX_MODULES) {
                        char *dep_src = NULL;
                        size_t dep_len = 0;
                        if (webr_loader_fetch_script(jctx, abs_url.data, &dep_src, &dep_len)) {
                            webr_loader_cache_put(jctx, abs_url.data, dep_src, dep_len);
                            webr_prefetch_module_deps(jctx, abs_url.data, dep_src, dep_len, depth + 1u);
                            free(dep_src);
                        }
                    }
                }
                webr_sbuf_free(&abs_url);
                free(spec);
            }
            i = j;
            continue;
        }
        i++;
    }
}

/* ==========================================================================
 * 3. Document Script Collection & Execution (webr_js_run_document_scripts)
 * ========================================================================== */
typedef enum webr_script_kind {
    WEBR_SCRIPT_SKIP = 0,
    WEBR_SCRIPT_IMPORTMAP,
    WEBR_SCRIPT_CLASSIC_SYNC,
    WEBR_SCRIPT_CLASSIC_DEFER,
    WEBR_SCRIPT_MODULE
} webr_script_kind_t;

typedef struct webr_script_item {
    lxb_dom_node_t    *node;
    webr_script_kind_t kind;
    char              *src_url; /* resolved URL or NULL for inline */
} webr_script_item_t;

static bool is_classic_js_mime(const char *t, size_t len) {
    static const char *const k_js_mimes[] = {
        "text/javascript",
        "application/javascript",
        "text/ecmascript",
        "application/ecmascript",
        "text/x-javascript",
        "application/x-javascript",
        "text/jscript",
        "text/livescript",
        "text/javascript1.0",
        "text/javascript1.1",
        "text/javascript1.2",
        "text/javascript1.3",
        "text/javascript1.4",
        "text/javascript1.5"
    };
    size_t i;
    /* Trim whitespace and ignore parameters like "; charset=utf-8" */
    while (len > 0u && isspace((unsigned char)*t)) { t++; len--; }
    for (i = 0; i < len; i++) {
        if (t[i] == ';') { len = i; break; }
    }
    while (len > 0u && isspace((unsigned char)t[len - 1u])) len--;
    if (len == 0u) return true;

    for (i = 0; i < sizeof(k_js_mimes) / sizeof(k_js_mimes[0]); i++) {
        if (strlen(k_js_mimes[i]) == len && strncasecmp(t, k_js_mimes[i], len) == 0) {
            return true;
        }
    }
    return false;
}

static webr_script_kind_t classify_script_el(lxb_dom_element_t *el, bool *out_has_src) {
    webr_str_view_t type_v = webr_dom_get_attr(el, "type");
    webr_str_view_t src_v = webr_dom_get_attr(el, "src");
    bool has_src = (src_v.ptr != NULL && src_v.len > 0u);
    if (out_has_src) *out_has_src = has_src;

    if (webr_dom_has_attr(el, "nomodule")) return WEBR_SCRIPT_SKIP;

    if (type_v.ptr && type_v.len > 0u) {
        const char *tp = type_v.ptr;
        size_t tlen = type_v.len;
        while (tlen > 0u && isspace((unsigned char)*tp)) { tp++; tlen--; }
        while (tlen > 0u && isspace((unsigned char)tp[tlen - 1u])) tlen--;
        if (tlen == 9u && strncasecmp(tp, "importmap", 9) == 0) {
            return has_src ? WEBR_SCRIPT_SKIP : WEBR_SCRIPT_IMPORTMAP;
        }
        if (tlen == 6u && strncasecmp(tp, "module", 6) == 0) {
            return WEBR_SCRIPT_MODULE;
        }
        if (!is_classic_js_mime(tp, tlen)) {
            return WEBR_SCRIPT_SKIP;
        }
    }
    if (has_src && webr_dom_has_attr(el, "defer")) return WEBR_SCRIPT_CLASSIC_DEFER;
    return WEBR_SCRIPT_CLASSIC_SYNC;
}

static void collect_scripts_walk(lxb_dom_node_t *root, const char *base_url,
                                 webr_script_item_t **arr, size_t *count, size_t *cap) {
    lxb_dom_node_t *cur;
    for (cur = root->first_child; cur; cur = cur->next) {
        if (cur->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;
        lxb_dom_element_t *el = lxb_dom_interface_element(cur);
        lxb_tag_id_t tag = lxb_dom_element_tag_id(el);
        if (tag == LXB_TAG_TEMPLATE) continue;

        if (tag == LXB_TAG_SCRIPT) {
            bool has_src = false;
            webr_script_kind_t kind = classify_script_el(el, &has_src);
            if (kind != WEBR_SCRIPT_SKIP) {
                char *resolved = NULL;
                if (has_src) {
                    webr_str_view_t sv = webr_dom_get_attr(el, "src");
                    char *raw = ldr_strndup(sv.ptr, sv.len);
                    webr_parsed_url_t pu;
                    memset(&pu, 0, sizeof(pu));
                    if (raw && webr_url_parse(raw, base_url, &pu)) {
                        resolved = ldr_strdup(pu.href);
                        webr_url_free(&pu);
                    } else {
                        resolved = ldr_strdup(raw);
                    }
                    free(raw);
                }
                if (*count == *cap) {
                    size_t nc = *cap ? *cap * 2u : 16u;
                    webr_script_item_t *nb = (webr_script_item_t *)realloc(*arr, nc * sizeof(*nb));
                    if (!nb) { free(resolved); return; }
                    *arr = nb;
                    *cap = nc;
                }
                (*arr)[*count].node = cur;
                (*arr)[*count].kind = kind;
                (*arr)[*count].src_url = resolved;
                (*count)++;
            }
        } else {
            collect_scripts_walk(cur, base_url, arr, count, cap);
        }
    }
}

static void set_doc_ready_state(webr_js_ctx_t *jctx, const char *state) {
    if (!JS_IsObject(jctx->document_obj)) return;
    JS_DefinePropertyValueStr(jctx->ctx, jctx->document_obj, "readyState",
                              JS_NewString(jctx->ctx, state),
                              JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
}

static void set_doc_current_script(webr_js_ctx_t *jctx, lxb_dom_node_t *node) {
    JSValue val;
    if (!JS_IsObject(jctx->document_obj)) return;
    val = node ? webr_js_wrap_node(jctx, node) : JS_NULL;
    JS_DefinePropertyValueStr(jctx->ctx, jctx->document_obj, "currentScript",
                              val, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
}

static void eval_one_script(webr_js_ctx_t *jctx, const webr_script_item_t *it) {
    JSContext *ctx = jctx->ctx;
    char *code = NULL;
    size_t code_len = 0;
    const char *filename;
    bool is_mod = (it->kind == WEBR_SCRIPT_MODULE);

    if (it->src_url) {
        if (!webr_loader_fetch_script(jctx, it->src_url, &code, &code_len)) {
            return;
        }
        filename = it->src_url;
    } else {
        size_t tlen = 0;
        lxb_char_t *tc = lxb_dom_node_text_content(it->node, &tlen);
        if (!tc || tlen == 0u) {
            if (tc) lxb_dom_document_destroy_text(it->node->owner_document, tc);
            return;
        }
        code = ldr_strndup((const char *)tc, tlen);
        code_len = tlen;
        lxb_dom_document_destroy_text(it->node->owner_document, tc);
        filename = jctx->current_url ? jctx->current_url : "<inline>";
    }

    if (!code) return;

    if (is_mod) {
        JSValue func_val;
        if (it->src_url) {
            webr_loader_cache_put(jctx, it->src_url, code, code_len);
        }
        webr_prefetch_module_deps(jctx, filename, code, code_len, 0u);
        set_doc_current_script(jctx, NULL);
        func_val = JS_Eval(ctx, code, code_len, filename,
                           JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        if (JS_IsException(func_val)) {
            webr_js_record_exception(jctx, filename);
        } else {
            JSModuleDef *m = (JSModuleDef *)JS_VALUE_GET_PTR(func_val);
            JSValue meta = JS_GetImportMeta(ctx, m);
            JSValue r;
            if (!JS_IsException(meta)) {
                JS_DefinePropertyValueStr(ctx, meta, "url", JS_NewString(ctx, filename), JS_PROP_C_W_E);
                JS_FreeValue(ctx, meta);
            }
            r = JS_EvalFunction(ctx, func_val);
            webr_js_drain_microtasks(jctx);
            if (JS_IsException(r)) {
                webr_js_record_exception(jctx, filename);
            } else if (JS_PromiseState(ctx, r) == JS_PROMISE_REJECTED) {
                JSValue rej = JS_PromiseResult(ctx, r);
                JS_Throw(ctx, rej);
                webr_js_record_exception(jctx, filename);
            }
            JS_FreeValue(ctx, r);
        }
    } else {
        set_doc_current_script(jctx, it->node);
        JSValue r = JS_Eval(ctx, code, code_len, filename, JS_EVAL_TYPE_GLOBAL);
        set_doc_current_script(jctx, NULL);
        if (JS_IsException(r)) {
            webr_js_record_exception(jctx, filename);
        }
        JS_FreeValue(ctx, r);
    }

    free(code);
    webr_js_drain_microtasks(jctx);
}

webr_status_t webr_js_run_document_scripts(webr_js_ctx_t *jctx, uint32_t timeout_ms) {
    webr_script_item_t *scripts = NULL;
    size_t count = 0, cap = 0, i;
    uint32_t eff_timeout;
    uint64_t start_ms;
    lxb_dom_node_t *doc_node;

    if (!jctx || !jctx->env.doc || !jctx->env.doc->lxb_doc) return WEBR_ERR_INVALID_ARG;

    eff_timeout = timeout_ms ? timeout_ms : (jctx->env.exec_timeout_ms ? jctx->env.exec_timeout_ms : 5000u);
    start_ms = webr_now_ms();
    webr_js_set_deadline(jctx, eff_timeout);

    doc_node = lxb_dom_interface_node(jctx->env.doc->lxb_doc);
    collect_scripts_walk(doc_node, jctx->current_url, &scripts, &count, &cap);

    /* Pass 1: Parse <script type="importmap"> first */
    for (i = 0; i < count; i++) {
        if (scripts[i].kind != WEBR_SCRIPT_IMPORTMAP) continue;
        size_t tlen = 0;
        lxb_char_t *tc = lxb_dom_node_text_content(scripts[i].node, &tlen);
        if (tc && tlen > 0u) {
            webr_loader_parse_importmap(jctx, (const char *)tc, tlen, jctx->current_url);
        }
        if (tc) lxb_dom_document_destroy_text(scripts[i].node->owner_document, tc);
    }

    /* Pass 2: Execute synchronous classic scripts */
    for (i = 0; i < count; i++) {
        if (scripts[i].kind != WEBR_SCRIPT_CLASSIC_SYNC) continue;
        if (jctx->timed_out || jctx->nav_intent.pending) break;
        eval_one_script(jctx, &scripts[i]);
    }

    /* Pass 3: Execute deferred classic scripts & ES module scripts in document order */
    for (i = 0; i < count; i++) {
        if (scripts[i].kind != WEBR_SCRIPT_CLASSIC_DEFER &&
            scripts[i].kind != WEBR_SCRIPT_MODULE) {
            continue;
        }
        if (jctx->timed_out || jctx->nav_intent.pending) break;
        eval_one_script(jctx, &scripts[i]);
    }

    for (i = 0; i < count; i++) free(scripts[i].src_url);
    free(scripts);

    /* Pass 4: readyState interactive -> DOMContentLoaded -> complete -> load */
    if (!jctx->timed_out && !jctx->nav_intent.pending) {
        JSValue ev;

        set_doc_ready_state(jctx, "interactive");
        ev = webr_js_new_event(jctx, "readystatechange", false, false, false, true);
        if (!JS_IsException(ev)) {
            webr_js_dispatch_event_on_node(jctx, doc_node, ev, NULL);
            JS_FreeValue(jctx->ctx, ev);
        }

        ev = webr_js_new_event(jctx, "DOMContentLoaded", true, true, false, true);
        if (!JS_IsException(ev)) {
            webr_js_dispatch_event_on_node(jctx, doc_node, ev, NULL);
            JS_FreeValue(jctx->ctx, ev);
        }
        webr_js_drain_microtasks(jctx);

        if (!jctx->timed_out && !jctx->nav_intent.pending) {
            set_doc_ready_state(jctx, "complete");
            ev = webr_js_new_event(jctx, "readystatechange", false, false, false, true);
            if (!JS_IsException(ev)) {
                webr_js_dispatch_event_on_node(jctx, doc_node, ev, NULL);
                JS_FreeValue(jctx->ctx, ev);
            }

            ev = webr_js_new_event(jctx, "load", false, false, false, true);
            if (!JS_IsException(ev)) {
                webr_js_dispatch_event_on_window(jctx, ev, NULL);
                JS_FreeValue(jctx->ctx, ev);
            }
            webr_js_drain_microtasks(jctx);
        }
    }

    if (jctx->timed_out) return WEBR_ERR_TIMEOUT;

    {
        uint64_t elapsed = webr_now_ms() - start_ms;
        uint32_t rem = (elapsed < eff_timeout) ? (uint32_t)(eff_timeout - elapsed) : 100u;
        return webr_js_settle(jctx, 60u, rem);
    }
}

/* ==========================================================================
 * 4. Tier 0 -> Tier 1 Heuristics (RFC-0001 §5.1)
 * ========================================================================== */
typedef struct webr_tier_scan {
    webr_document_t *doc;
    bool             has_exec_script;
    bool             has_spa_mount;
    bool             has_noscript_js;
    bool             has_inline_redirect;
    size_t           visible_text_chars;
} webr_tier_scan_t;

static bool is_spa_mount_element(lxb_dom_element_t *el) {
    webr_str_view_t idv = webr_dom_get_attr(el, "id");
    if (idv.ptr && idv.len > 0u) {
        if ((idv.len == 4u && strncasecmp(idv.ptr, "root", 4) == 0) ||
            (idv.len == 3u && strncasecmp(idv.ptr, "app", 3) == 0) ||
            (idv.len == 6u && strncasecmp(idv.ptr, "__next", 6) == 0) ||
            (idv.len == 6u && strncasecmp(idv.ptr, "__nuxt", 6) == 0)) {
            return true;
        }
    }
    if (webr_dom_has_attr(el, "data-reactroot") ||
        webr_dom_has_attr(el, "data-v-app") ||
        webr_dom_has_attr(el, "ng-version")) {
        return true;
    }
    return false;
}

static void tier_scan_walk(webr_tier_scan_t *st, lxb_dom_node_t *node, bool in_body, bool pruned) {
    lxb_dom_node_t *cur;
    for (cur = node->first_child; cur; cur = cur->next) {
        if (cur->type == LXB_DOM_NODE_TYPE_TEXT) {
            if (in_body && !pruned && st->visible_text_chars < 128u) {
                lxb_dom_character_data_t *cd = lxb_dom_interface_character_data(cur);
                size_t i;
                for (i = 0; i < cd->data.length && st->visible_text_chars < 128u; i++) {
                    if (!isspace((unsigned char)cd->data.data[i])) {
                        st->visible_text_chars++;
                    }
                }
            }
            continue;
        }
        if (cur->type != LXB_DOM_NODE_TYPE_ELEMENT) continue;

        lxb_dom_element_t *el = lxb_dom_interface_element(cur);
        lxb_tag_id_t tag = lxb_dom_element_tag_id(el);

        if (tag == LXB_TAG_TEMPLATE || tag == LXB_TAG_STYLE) continue;

        if (tag == LXB_TAG_SCRIPT) {
            bool has_src = false;
            webr_script_kind_t sk = classify_script_el(el, &has_src);
            if (sk == WEBR_SCRIPT_CLASSIC_SYNC || sk == WEBR_SCRIPT_CLASSIC_DEFER ||
                sk == WEBR_SCRIPT_MODULE) {
                st->has_exec_script = true;
                if (!has_src && !st->has_inline_redirect) {
                    size_t tlen = 0;
                    lxb_char_t *tc = lxb_dom_node_text_content(cur, &tlen);
                    if (tc && tlen > 0u) {
                        const char *cs = (const char *)tc;
                        if (ldr_contains_ci(cs, tlen, "location.replace") ||
                            ldr_contains_ci(cs, tlen, "location.href") ||
                            ldr_contains_ci(cs, tlen, "location.assign")) {
                            st->has_inline_redirect = true;
                        }
                    }
                    if (tc) lxb_dom_document_destroy_text(cur->owner_document, tc);
                }
            }
            continue;
        }

        if (tag == LXB_TAG_NOSCRIPT) {
            if (!st->has_noscript_js) {
                size_t tlen = 0;
                lxb_char_t *tc = lxb_dom_node_text_content(cur, &tlen);
                if (tc && tlen > 0u) {
                    const char *cs = (const char *)tc;
                    if (ldr_contains_ci(cs, tlen, "javascript") ||
                        ldr_contains_ci(cs, tlen, "enable js")) {
                        st->has_noscript_js = true;
                    }
                }
                if (tc) lxb_dom_document_destroy_text(cur->owner_document, tc);
            }
            continue;
        }

        if (is_spa_mount_element(el)) st->has_spa_mount = true;

        {
            bool child_in_body = in_body || (tag == LXB_TAG_BODY);
            bool child_pruned = pruned;
            if (!child_pruned && child_in_body) {
                webr_node_slot_t *slot = webr_doc_slot_for_lxb(st->doc, cur);
                if (slot && webr_style_is_subtree_pruned(st->doc, slot)) {
                    child_pruned = true;
                }
            }
            tier_scan_walk(st, cur, child_in_body, child_pruned);
        }
    }
}

bool webr_tier_should_boot_js(webr_document_t *doc, webr_tier_policy_t policy) {
    webr_tier_scan_t st;
    if (!doc || !doc->lxb_doc) return false;
    if (policy == WEBR_TIER_ZERO_ONLY) return false;
    if (policy == WEBR_TIER_FORCE_JS) return true;

    memset(&st, 0, sizeof(st));
    st.doc = doc;
    tier_scan_walk(&st, lxb_dom_interface_node(doc->lxb_doc), false, false);

    if (!st.has_exec_script) return false;
    if (st.has_inline_redirect) return true;
    if (st.visible_text_chars < 120u && (st.has_spa_mount || st.has_noscript_js)) {
        return true;
    }
    return false;
}

static bool is_inside_pure_html_form(lxb_dom_node_t *node) {
    lxb_dom_node_t *p;
    for (p = node->parent; p; p = p->parent) {
        if (p->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            lxb_dom_element_t *pel = lxb_dom_interface_element(p);
            if (lxb_dom_element_tag_id(pel) == LXB_TAG_FORM) {
                webr_str_view_t act = webr_dom_get_attr(pel, "action");
                if (webr_dom_has_attr(pel, "onsubmit")) return false;
                if (act.ptr && act.len > 0u) {
                    if (act.len >= 11u && strncasecmp(act.ptr, "javascript:", 11) == 0) {
                        return false;
                    }
                    return true;
                }
                return false;
            }
        }
    }
    return false;
}

bool webr_tier_node_needs_js(webr_document_t *doc, webr_node_slot_t *slot) {
    lxb_dom_element_t *el;
    lxb_tag_id_t tag;
    webr_str_view_t role_v;

    if (!doc || !slot || !slot->lxb_node) return false;
    if (slot->lxb_node->type != LXB_DOM_NODE_TYPE_ELEMENT) return false;

    el = lxb_dom_interface_element(slot->lxb_node);
    tag = lxb_dom_element_tag_id(el);

    /* 1. Explicit JS listener or inline event handler */
    if ((slot->flags & WEBR_NF_HAS_CLICK_LISTENER) != 0u ||
        webr_dom_has_attr(el, "onclick") ||
        webr_dom_has_attr(el, "onmousedown") ||
        webr_dom_has_attr(el, "onkeydown")) {
        return true;
    }

    /* 2. Plain <a href="..."> without javascript: URL stays Tier 0 */
    if (tag == LXB_TAG_A) {
        webr_str_view_t href = webr_dom_get_attr(el, "href");
        if (href.ptr && href.len > 0u) {
            const char *hp = href.ptr;
            size_t hlen = href.len;
            while (hlen > 0u && isspace((unsigned char)*hp)) { hp++; hlen--; }
            if (hlen >= 11u && strncasecmp(hp, "javascript:", 11) == 0) {
                return true;
            }
            role_v = webr_dom_get_attr(el, "role");
            if (role_v.ptr && role_v.len == 6u && strncasecmp(role_v.ptr, "button", 6) == 0 &&
                hlen == 1u && hp[0] == '#') {
                return true;
            }
            return false;
        }
    }

    /* 3. <button> outside pure HTML <form action="..."> or explicit type="button" */
    if (tag == LXB_TAG_BUTTON) {
        webr_str_view_t btype = webr_dom_get_attr(el, "type");
        if (btype.ptr && btype.len == 6u && strncasecmp(btype.ptr, "button", 6) == 0) {
            return true;
        }
        return !is_inside_pure_html_form(slot->lxb_node);
    }

    /* 4. Explicit interactive ARIA roles (role="button", tab, menuitem, switch) */
    role_v = webr_dom_get_attr(el, "role");
    if (role_v.ptr && role_v.len > 0u) {
        if ((role_v.len == 6u && strncasecmp(role_v.ptr, "button", 6) == 0) ||
            (role_v.len == 3u && strncasecmp(role_v.ptr, "tab", 3) == 0) ||
            (role_v.len == 8u && strncasecmp(role_v.ptr, "menuitem", 8) == 0) ||
            (role_v.len == 6u && strncasecmp(role_v.ptr, "switch", 6) == 0)) {
            return !is_inside_pure_html_form(slot->lxb_node);
        }
    }

    /* 5. Native form/HTML controls stay Tier 0 */
    if (tag == LXB_TAG_INPUT || tag == LXB_TAG_SELECT || tag == LXB_TAG_TEXTAREA ||
        tag == LXB_TAG_OPTION || tag == LXB_TAG_LABEL || tag == LXB_TAG_SUMMARY ||
        tag == LXB_TAG_DETAILS) {
        return false;
    }

    /* 6. Generic interactive element (cursor:pointer or tabindex on non-native tag) */
    if (webr_style_is_cursor_pointer(doc, slot) || webr_dom_has_attr(el, "tabindex")) {
        return !is_inside_pure_html_form(slot->lxb_node);
    }

    return false;
}
