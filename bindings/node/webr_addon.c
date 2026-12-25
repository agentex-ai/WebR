/* ==========================================================================
 * WebR Node.js N-API Native Addon (C11, ABI-stable Node-API v8)
 *
 * Supports two build modes:
 *   1. Default (dynamic): loads libwebr.so / libwebr.dylib / webr.dll at
 *      runtime via dlopen / LoadLibraryA, honoring WEBR_LIB_PATH first.
 *   2. Direct link (-DWEBR_NODE_LINK_DIRECT): links directly against -lwebr.
 *
 * Exposes lifecycle-safe native handles (Engine -> Session -> Page) with
 * parent/child ref-tracking so V8 GC finalizers running in any order never
 * cause use-after-free or double-free.
 * ========================================================================== */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif

#define NAPI_VERSION 8
#include <node_api.h>

#include "webr/webr.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(WEBR_NODE_LINK_DIRECT)
#  if defined(_WIN32)
#    define WIN32_LEAN_AND_MEAN
#    include <windows.h>
#  else
#    include <dlfcn.h>
#  endif
#endif

/* ==========================================================================
 * Dynamic / Direct libwebr Symbol Dispatch Table
 * ========================================================================== */

typedef const char *(*fn_webr_version_string_t)(void);
typedef void (*fn_webr_engine_config_init_t)(webr_engine_config_t *);
typedef void (*fn_webr_nav_opts_init_t)(webr_nav_opts_t *);
typedef void (*fn_webr_snapshot_opts_init_t)(webr_snapshot_opts_t *);

typedef webr_status_t (*fn_webr_engine_create_t)(const webr_engine_config_t *, webr_engine_t **);
typedef void (*fn_webr_engine_destroy_t)(webr_engine_t *);

typedef webr_status_t (*fn_webr_session_create_t)(webr_engine_t *, webr_session_t **);
typedef void (*fn_webr_session_destroy_t)(webr_session_t *);
typedef void (*fn_webr_session_cancel_t)(webr_session_t *);
typedef webr_status_t (*fn_webr_session_export_state_t)(webr_session_t *, bool, webr_buf_t *);
typedef webr_status_t (*fn_webr_session_import_state_t)(webr_session_t *, const char *, size_t);
typedef webr_status_t (*fn_webr_session_add_identity_grant_t)(webr_session_t *, const char *, size_t);
typedef const webr_error_info_t *(*fn_webr_session_last_error_t)(const webr_session_t *);

typedef webr_status_t (*fn_webr_page_create_t)(webr_session_t *, webr_page_t **);
typedef void (*fn_webr_page_destroy_t)(webr_page_t *);
typedef webr_status_t (*fn_webr_page_navigate_t)(webr_page_t *, const char *, const webr_nav_opts_t *);
typedef webr_status_t (*fn_webr_page_load_html_t)(webr_page_t *, const char *, size_t, const char *);
typedef webr_status_t (*fn_webr_page_snapshot_json_t)(webr_page_t *, const webr_snapshot_opts_t *, webr_buf_t *);
typedef webr_status_t (*fn_webr_page_act_json_t)(webr_page_t *, const char *, size_t, webr_buf_t *);
typedef webr_status_t (*fn_webr_page_call_tool_t)(webr_page_t *, const char *, const char *, size_t, bool, webr_buf_t *);
typedef webr_status_t (*fn_webr_page_eval_js_t)(webr_page_t *, const char *, size_t, webr_buf_t *);
typedef webr_status_t (*fn_webr_page_export_handoff_t)(webr_page_t *, bool, webr_buf_t *);
typedef void (*fn_webr_buf_free_t)(webr_buf_t *);

typedef struct webr_api_table {
    bool                                  loaded;
    char                                  loaded_path[512];
#if !defined(WEBR_NODE_LINK_DIRECT)
#  if defined(_WIN32)
    HMODULE                               dl_handle;
#  else
    void                                 *dl_handle;
#  endif
#endif
    fn_webr_version_string_t              version_string;
    fn_webr_engine_config_init_t          engine_config_init;
    fn_webr_nav_opts_init_t               nav_opts_init;
    fn_webr_snapshot_opts_init_t          snapshot_opts_init;
    fn_webr_engine_create_t               engine_create;
    fn_webr_engine_destroy_t              engine_destroy;
    fn_webr_session_create_t              session_create;
    fn_webr_session_destroy_t             session_destroy;
    fn_webr_session_cancel_t              session_cancel;
    fn_webr_session_export_state_t        session_export_state;
    fn_webr_session_import_state_t        session_import_state;
    fn_webr_session_add_identity_grant_t  session_add_identity_grant;
    fn_webr_session_last_error_t          session_last_error;
    fn_webr_page_create_t                 page_create;
    fn_webr_page_destroy_t                page_destroy;
    fn_webr_page_navigate_t               page_navigate;
    fn_webr_page_load_html_t              page_load_html;
    fn_webr_page_snapshot_json_t          page_snapshot_json;
    fn_webr_page_act_json_t               page_act_json;
    fn_webr_page_call_tool_t              page_call_tool;
    fn_webr_page_eval_js_t                page_eval_js;
    fn_webr_page_export_handoff_t         page_export_handoff;
    fn_webr_buf_free_t                    buf_free;
} webr_api_table_t;

#if defined(WEBR_NODE_LINK_DIRECT)
static const webr_api_table_t g_api = {
    true,
    "<linked:webr_static>",
    webr_version_string,
    webr_engine_config_init,
    webr_nav_opts_init,
    webr_snapshot_opts_init,
    webr_engine_create,
    webr_engine_destroy,
    webr_session_create,
    webr_session_destroy,
    webr_session_cancel,
    webr_session_export_state,
    webr_session_import_state,
    webr_session_add_identity_grant,
    webr_session_last_error,
    webr_page_create,
    webr_page_destroy,
    webr_page_navigate,
    webr_page_load_html,
    webr_page_snapshot_json,
    webr_page_act_json,
    webr_page_call_tool,
    webr_page_eval_js,
    webr_page_export_handoff,
    webr_buf_free
};
#else
static webr_api_table_t g_api;
#endif

#if !defined(WEBR_NODE_LINK_DIRECT)
static bool resolve_symbol(void *dl_handle, const char *name, void *out_fn_ptr,
                           char *err_buf, size_t err_cap) {
#  if defined(_WIN32)
    FARPROC sym = GetProcAddress((HMODULE)dl_handle, name);
    if (!sym) {
        (void)snprintf(err_buf, err_cap, "missing required libwebr symbol: %s", name);
        return false;
    }
    memcpy(out_fn_ptr, &sym, sizeof(sym));
    return true;
#  else
    void *sym = dlsym(dl_handle, name);
    if (!sym) {
        const char *dle = dlerror();
        (void)snprintf(err_buf, err_cap, "missing symbol '%s': %s", name, dle ? dle : "unknown");
        return false;
    }
    memcpy(out_fn_ptr, &sym, sizeof(sym));
    return true;
#  endif
}
#endif

static bool ensure_webr_loaded(const char *explicit_path, char *err_buf, size_t err_cap) {
#if defined(WEBR_NODE_LINK_DIRECT)
    (void)explicit_path;
    (void)err_buf;
    (void)err_cap;
    return true;
#else
    if (g_api.loaded) {
        return true;
    }
    const char *env_path = getenv("WEBR_LIB_PATH");
    const char *candidates[16];
    size_t      cand_count = 0;

    if (explicit_path && explicit_path[0] != '\0') {
        candidates[cand_count++] = explicit_path;
    } else if (env_path && env_path[0] != '\0') {
        candidates[cand_count++] = env_path;
    } else {
#  if defined(_WIN32)
        candidates[cand_count++] = "webr.dll";
        candidates[cand_count++] = "libwebr.dll";
        candidates[cand_count++] = "..\\..\\build\\webr.dll";
#  elif defined(__APPLE__)
        candidates[cand_count++] = "./libwebr.dylib";
        candidates[cand_count++] = "../../build/libwebr.dylib";
        candidates[cand_count++] = "../../build-release/libwebr.dylib";
        candidates[cand_count++] = "/usr/local/lib/libwebr.dylib";
        candidates[cand_count++] = "libwebr.dylib";
#  else
        candidates[cand_count++] = "./libwebr.so";
        candidates[cand_count++] = "../../build/libwebr.so";
        candidates[cand_count++] = "../../build-release/libwebr.so";
        candidates[cand_count++] = "../../build-rel/libwebr.so";
        candidates[cand_count++] = "/var/tmp/webr-m3-rel/libwebr.so";
        candidates[cand_count++] = "/usr/local/lib/libwebr.so";
        candidates[cand_count++] = "/usr/lib/libwebr.so";
        candidates[cand_count++] = "libwebr.so";
#  endif
    }

    const char *chosen = NULL;
#  if defined(_WIN32)
    HMODULE handle = NULL;
    for (size_t i = 0; i < cand_count; i++) {
        handle = LoadLibraryA(candidates[i]);
        if (handle) {
            chosen = candidates[i];
            break;
        }
    }
    if (!handle) {
        (void)snprintf(err_buf, err_cap,
                       "unable to load webr shared library; set WEBR_LIB_PATH");
        return false;
    }
    void *dl_ptr = (void *)handle;
#  else
    void       *handle   = NULL;
    const char *last_err = NULL;
    for (size_t i = 0; i < cand_count; i++) {
        handle = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
        if (handle) {
            chosen = candidates[i];
            break;
        }
        last_err = dlerror();
    }
    if (!handle) {
        (void)snprintf(err_buf, err_cap,
                       "unable to dlopen libwebr (set WEBR_LIB_PATH): %s",
                       last_err ? last_err : "not found");
        return false;
    }
    void *dl_ptr = handle;
#  endif

    bool ok =
        resolve_symbol(dl_ptr, "webr_version_string", &g_api.version_string, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_engine_config_init", &g_api.engine_config_init, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_nav_opts_init", &g_api.nav_opts_init, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_snapshot_opts_init", &g_api.snapshot_opts_init, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_engine_create", &g_api.engine_create, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_engine_destroy", &g_api.engine_destroy, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_session_create", &g_api.session_create, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_session_destroy", &g_api.session_destroy, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_session_cancel", &g_api.session_cancel, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_session_export_state", &g_api.session_export_state, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_session_import_state", &g_api.session_import_state, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_session_add_identity_grant", &g_api.session_add_identity_grant, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_session_last_error", &g_api.session_last_error, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_page_create", &g_api.page_create, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_page_destroy", &g_api.page_destroy, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_page_navigate", &g_api.page_navigate, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_page_load_html", &g_api.page_load_html, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_page_snapshot_json", &g_api.page_snapshot_json, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_page_act_json", &g_api.page_act_json, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_page_call_tool", &g_api.page_call_tool, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_page_eval_js", &g_api.page_eval_js, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_page_export_handoff", &g_api.page_export_handoff, err_buf, err_cap) &&
        resolve_symbol(dl_ptr, "webr_buf_free", &g_api.buf_free, err_buf, err_cap);

    if (!ok) {
#  if defined(_WIN32)
        FreeLibrary(handle);
#  else
        dlclose(handle);
#  endif
        memset(&g_api, 0, sizeof(g_api));
        return false;
    }

    g_api.dl_handle = handle;
    (void)snprintf(g_api.loaded_path, sizeof(g_api.loaded_path), "%s", chosen ? chosen : "");
    g_api.loaded = true;
    return true;
#endif
}

/* ==========================================================================
 * Lifecycle-Safe Native Handle Wrappers (Engine -> Session -> Page)
 * ========================================================================== */

#define WEBR_MAGIC_ENGINE  0x5742454Eu /* "WBEN" */
#define WEBR_MAGIC_SESSION 0x57425353u /* "WBSS" */
#define WEBR_MAGIC_PAGE    0x57425047u /* "WBPG" */

typedef struct engine_wrap {
    uint32_t       magic;
    webr_engine_t *ptr;
    size_t         child_count;
    bool           closed;
    bool           js_alive;
} engine_wrap_t;

typedef struct session_wrap {
    uint32_t        magic;
    webr_session_t *ptr;
    engine_wrap_t  *engine;
    size_t          child_count;
    bool            closed;
    bool            js_alive;
} session_wrap_t;

typedef struct page_wrap {
    uint32_t        magic;
    webr_page_t    *ptr;
    session_wrap_t *session;
    bool            closed;
    bool            js_alive;
} page_wrap_t;

static void maybe_teardown_engine(engine_wrap_t *e) {
    if (!e) {
        return;
    }
    if (e->closed && e->child_count == 0 && e->ptr != NULL) {
        g_api.engine_destroy(e->ptr);
        e->ptr = NULL;
    }
    if (!e->js_alive && e->child_count == 0) {
        e->magic = 0;
        free(e);
    }
}

static void maybe_teardown_session(session_wrap_t *s) {
    if (!s) {
        return;
    }
    if (s->closed && s->child_count == 0 && s->ptr != NULL) {
        g_api.session_destroy(s->ptr);
        s->ptr = NULL;
        if (s->engine) {
            engine_wrap_t *parent = s->engine;
            s->engine             = NULL;
            if (parent->child_count > 0) {
                parent->child_count--;
            }
            maybe_teardown_engine(parent);
        }
    }
    if (!s->js_alive && s->child_count == 0) {
        s->magic = 0;
        free(s);
    }
}

static void teardown_page_handle(page_wrap_t *p) {
    if (!p) {
        return;
    }
    p->closed = true;
    if (p->ptr != NULL) {
        g_api.page_destroy(p->ptr);
        p->ptr = NULL;
    }
    if (p->session != NULL) {
        session_wrap_t *parent = p->session;
        p->session             = NULL;
        if (parent->child_count > 0) {
            parent->child_count--;
        }
        maybe_teardown_session(parent);
    }
}

static void engine_finalizer(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    engine_wrap_t *e = (engine_wrap_t *)data;
    if (!e) {
        return;
    }
    e->js_alive = false;
    e->closed   = true;
    maybe_teardown_engine(e);
}

static void session_finalizer(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    session_wrap_t *s = (session_wrap_t *)data;
    if (!s) {
        return;
    }
    s->js_alive = false;
    s->closed   = true;
    maybe_teardown_session(s);
}

static void page_finalizer(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    page_wrap_t *p = (page_wrap_t *)data;
    if (!p) {
        return;
    }
    p->js_alive = false;
    teardown_page_handle(p);
    p->magic = 0;
    free(p);
}

/* ==========================================================================
 * N-API Error & Value Conversion Helpers
 * ========================================================================== */

static const char *status_name(webr_status_t st) {
    switch (st) {
        case WEBR_OK:                         return "WEBR_OK";
        case WEBR_ERR_INVALID_ARG:            return "WEBR_ERR_INVALID_ARG";
        case WEBR_ERR_OOM:                    return "WEBR_ERR_OOM";
        case WEBR_ERR_RESOURCE_LIMIT:         return "WEBR_ERR_RESOURCE_LIMIT";
        case WEBR_ERR_TIMEOUT:                return "WEBR_ERR_TIMEOUT";
        case WEBR_ERR_CANCELLED:              return "WEBR_ERR_CANCELLED";
        case WEBR_ERR_NETWORK:                return "WEBR_ERR_NETWORK";
        case WEBR_ERR_SSRF_BLOCKED:           return "WEBR_ERR_SSRF_BLOCKED";
        case WEBR_ERR_POLICY_DENIED:          return "WEBR_ERR_POLICY_DENIED";
        case WEBR_ERR_STALE_NODE:             return "WEBR_ERR_STALE_NODE";
        case WEBR_ERR_NOT_FOUND:              return "WEBR_ERR_NOT_FOUND";
        case WEBR_ERR_AMBIGUOUS_TARGET:       return "WEBR_ERR_AMBIGUOUS_TARGET";
        case WEBR_ERR_NOT_VISIBLE:            return "WEBR_ERR_NOT_VISIBLE";
        case WEBR_ERR_DISABLED:               return "WEBR_ERR_DISABLED";
        case WEBR_ERR_JS_EXCEPTION:           return "WEBR_ERR_JS_EXCEPTION";
        case WEBR_STATUS_CONFIRMATION_REQ:    return "WEBR_STATUS_CONFIRMATION_REQ";
        case WEBR_STATUS_ESCALATION_REQUIRED: return "WEBR_STATUS_ESCALATION_REQUIRED";
        case WEBR_ERR_INTERNAL:               return "WEBR_ERR_INTERNAL";
        default:                              return "WEBR_ERR_UNKNOWN";
    }
}

static napi_value throw_webr_status(napi_env env, webr_status_t st,
                                    webr_session_t *sess, const char *fallback) {
    const webr_error_info_t *info = (sess && g_api.loaded) ? g_api.session_last_error(sess) : NULL;
    const char              *msg  = (info && info->message && info->message[0] != '\0')
                                        ? info->message
                                        : (fallback ? fallback : status_name(st));

    char full_msg[512];
    (void)snprintf(full_msg, sizeof(full_msg), "%s (%d): %s", status_name(st), (int)st, msg);

    napi_value msg_val = NULL;
    napi_value err_obj = NULL;
    if (napi_create_string_utf8(env, full_msg, NAPI_AUTO_LENGTH, &msg_val) != napi_ok ||
        napi_create_error(env, NULL, msg_val, &err_obj) != napi_ok) {
        napi_throw_error(env, status_name(st), full_msg);
        return NULL;
    }

    napi_value v = NULL;
    if (napi_create_int32(env, (int32_t)st, &v) == napi_ok) {
        (void)napi_set_named_property(env, err_obj, "status", v);
    }
    if (napi_create_string_utf8(env, status_name(st), NAPI_AUTO_LENGTH, &v) == napi_ok) {
        (void)napi_set_named_property(env, err_obj, "statusName", v);
    }
    if (info) {
        if (napi_create_int32(env, (int32_t)info->escalation_reason, &v) == napi_ok) {
            (void)napi_set_named_property(env, err_obj, "escalationReason", v);
        }
        if (napi_create_int32(env, info->http_status, &v) == napi_ok) {
            (void)napi_set_named_property(env, err_obj, "httpStatus", v);
        }
        if (info->detail_json &&
            napi_create_string_utf8(env, info->detail_json, NAPI_AUTO_LENGTH, &v) == napi_ok) {
            (void)napi_set_named_property(env, err_obj, "detailJson", v);
        }
    }

    (void)napi_throw(env, err_obj);
    return NULL;
}

static bool require_loaded(napi_env env) {
    char err_buf[256];
    if (!ensure_webr_loaded(NULL, err_buf, sizeof(err_buf))) {
        napi_throw_error(env, "WEBR_LOAD_FAILED", err_buf);
        return false;
    }
    return true;
}

static bool dup_napi_string(napi_env env, napi_value val, char **out_str, size_t *out_len) {
    *out_str = NULL;
    if (out_len) {
        *out_len = 0;
    }

    napi_valuetype vt = napi_undefined;
    if (napi_typeof(env, val, &vt) != napi_ok || vt != napi_string) {
        napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "expected a string argument");
        return false;
    }

    size_t len = 0;
    if (napi_get_value_string_utf8(env, val, NULL, 0, &len) != napi_ok) {
        napi_throw_error(env, "ERR_STRING", "failed to measure UTF-8 string");
        return false;
    }

    char *buf = (char *)malloc(len + 1u);
    if (!buf) {
        napi_throw_error(env, "WEBR_ERR_OOM", "out of memory copying JS string");
        return false;
    }

    size_t copied = 0;
    if (napi_get_value_string_utf8(env, val, buf, len + 1u, &copied) != napi_ok) {
        free(buf);
        napi_throw_error(env, "ERR_STRING", "failed to copy UTF-8 string");
        return false;
    }
    buf[copied] = '\0';
    *out_str    = buf;
    if (out_len) {
        *out_len = copied;
    }
    return true;
}

static bool get_opt_prop(napi_env env, napi_value obj, const char *key,
                         napi_value *out_val, bool *out_present) {
    *out_present = false;
    *out_val     = NULL;
    bool has     = false;
    if (napi_has_named_property(env, obj, key, &has) != napi_ok) {
        return false;
    }
    if (!has) {
        return true;
    }
    napi_value v = NULL;
    if (napi_get_named_property(env, obj, key, &v) != napi_ok) {
        return false;
    }
    napi_valuetype vt = napi_undefined;
    if (napi_typeof(env, v, &vt) != napi_ok) {
        return false;
    }
    if (vt == napi_undefined || vt == napi_null) {
        return true;
    }
    *out_val     = v;
    *out_present = true;
    return true;
}

static engine_wrap_t *unwrap_engine(napi_env env, napi_value val, bool require_open) {
    napi_valuetype vt = napi_undefined;
    if (napi_typeof(env, val, &vt) != napi_ok || vt != napi_external) {
        napi_throw_type_error(env, "ERR_INVALID_HANDLE", "expected a WebR Engine handle");
        return NULL;
    }
    void *raw = NULL;
    if (napi_get_value_external(env, val, &raw) != napi_ok || !raw) {
        napi_throw_type_error(env, "ERR_INVALID_HANDLE", "invalid WebR Engine handle");
        return NULL;
    }
    engine_wrap_t *e = (engine_wrap_t *)raw;
    if (e->magic != WEBR_MAGIC_ENGINE) {
        napi_throw_type_error(env, "ERR_INVALID_HANDLE", "handle is not a WebR Engine");
        return NULL;
    }
    if (require_open && (e->closed || !e->ptr)) {
        napi_throw_error(env, "ERR_HANDLE_CLOSED", "WebR Engine handle is already closed");
        return NULL;
    }
    return e;
}

static session_wrap_t *unwrap_session(napi_env env, napi_value val, bool require_open) {
    napi_valuetype vt = napi_undefined;
    if (napi_typeof(env, val, &vt) != napi_ok || vt != napi_external) {
        napi_throw_type_error(env, "ERR_INVALID_HANDLE", "expected a WebR Session handle");
        return NULL;
    }
    void *raw = NULL;
    if (napi_get_value_external(env, val, &raw) != napi_ok || !raw) {
        napi_throw_type_error(env, "ERR_INVALID_HANDLE", "invalid WebR Session handle");
        return NULL;
    }
    session_wrap_t *s = (session_wrap_t *)raw;
    if (s->magic != WEBR_MAGIC_SESSION) {
        napi_throw_type_error(env, "ERR_INVALID_HANDLE", "handle is not a WebR Session");
        return NULL;
    }
    if (require_open && (s->closed || !s->ptr)) {
        napi_throw_error(env, "ERR_HANDLE_CLOSED", "WebR Session handle is already closed");
        return NULL;
    }
    return s;
}

static page_wrap_t *unwrap_page(napi_env env, napi_value val, bool require_open) {
    napi_valuetype vt = napi_undefined;
    if (napi_typeof(env, val, &vt) != napi_ok || vt != napi_external) {
        napi_throw_type_error(env, "ERR_INVALID_HANDLE", "expected a WebR Page handle");
        return NULL;
    }
    void *raw = NULL;
    if (napi_get_value_external(env, val, &raw) != napi_ok || !raw) {
        napi_throw_type_error(env, "ERR_INVALID_HANDLE", "invalid WebR Page handle");
        return NULL;
    }
    page_wrap_t *p = (page_wrap_t *)raw;
    if (p->magic != WEBR_MAGIC_PAGE) {
        napi_throw_type_error(env, "ERR_INVALID_HANDLE", "handle is not a WebR Page");
        return NULL;
    }
    if (require_open && (p->closed || !p->ptr)) {
        napi_throw_error(env, "ERR_HANDLE_CLOSED", "WebR Page handle is already closed");
        return NULL;
    }
    return p;
}

static napi_value take_buf_to_js_string(napi_env env, webr_buf_t *buf) {
    napi_value out = NULL;
    napi_status ns = napi_create_string_utf8(
        env,
        (buf->data && buf->len > 0) ? buf->data : "",
        (buf->data && buf->len > 0) ? buf->len : 0u,
        &out);
    g_api.buf_free(buf);
    if (ns != napi_ok) {
        napi_throw_error(env, "ERR_STRING", "failed to convert WebR buffer to JS string");
        return NULL;
    }
    return out;
}

/* ==========================================================================
 * Exported N-API Functions
 * ========================================================================== */

static napi_value napi_webr_load_library(napi_env env, napi_callback_info info) {
    size_t     argc = 1;
    napi_value argv[1];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok) {
        return NULL;
    }

    char *path = NULL;
    if (argc >= 1) {
        napi_valuetype vt = napi_undefined;
        if (napi_typeof(env, argv[0], &vt) == napi_ok && vt != napi_undefined && vt != napi_null) {
            if (!dup_napi_string(env, argv[0], &path, NULL)) {
                return NULL;
            }
        }
    }

    char err_buf[256];
    bool ok = ensure_webr_loaded(path, err_buf, sizeof(err_buf));
    free(path);
    if (!ok) {
        napi_throw_error(env, "WEBR_LOAD_FAILED", err_buf);
        return NULL;
    }

    napi_value out = NULL;
    (void)napi_create_string_utf8(env, g_api.loaded_path, NAPI_AUTO_LENGTH, &out);
    return out;
}

static napi_value napi_webr_version(napi_env env, napi_callback_info info) {
    (void)info;
    if (!require_loaded(env)) {
        return NULL;
    }
    const char *ver = g_api.version_string();
    napi_value  out = NULL;
    (void)napi_create_string_utf8(env, ver ? ver : "", NAPI_AUTO_LENGTH, &out);
    return out;
}

static napi_value napi_webr_create_engine(napi_env env, napi_callback_info info) {
    if (!require_loaded(env)) {
        return NULL;
    }

    size_t     argc = 1;
    napi_value argv[1];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok) {
        return NULL;
    }

    webr_engine_config_t cfg;
    g_api.engine_config_init(&cfg);

    char *ua    = NULL;
    char *ca    = NULL;
    char *proxy = NULL;

    if (argc >= 1) {
        napi_valuetype vt = napi_undefined;
        if (napi_typeof(env, argv[0], &vt) == napi_ok && vt == napi_object) {
            napi_value val     = NULL;
            bool       present = false;

            if (get_opt_prop(env, argv[0], "userAgent", &val, &present) && present) {
                if (!dup_napi_string(env, val, &ua, NULL)) {
                    goto fail_cfg;
                }
                cfg.user_agent = ua;
            }
            if (get_opt_prop(env, argv[0], "caBundlePath", &val, &present) && present) {
                if (!dup_napi_string(env, val, &ca, NULL)) {
                    goto fail_cfg;
                }
                cfg.ca_bundle_path = ca;
            }
            if (get_opt_prop(env, argv[0], "proxyUrl", &val, &present) && present) {
                if (!dup_napi_string(env, val, &proxy, NULL)) {
                    goto fail_cfg;
                }
                cfg.proxy_url = proxy;
            }
            if (get_opt_prop(env, argv[0], "blockPrivateIps", &val, &present) && present) {
                bool b = true;
                if (napi_get_value_bool(env, val, &b) != napi_ok) {
                    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "blockPrivateIps must be boolean");
                    goto fail_cfg;
                }
                cfg.block_private_ips = b;
            }
            if (get_opt_prop(env, argv[0], "defaultJsMemLimit", &val, &present) && present) {
                int64_t n = 0;
                if (napi_get_value_int64(env, val, &n) != napi_ok || n < 0) {
                    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "defaultJsMemLimit must be >= 0");
                    goto fail_cfg;
                }
                cfg.default_js_mem_limit = (size_t)n;
            }
            if (get_opt_prop(env, argv[0], "defaultDocMemLimit", &val, &present) && present) {
                int64_t n = 0;
                if (napi_get_value_int64(env, val, &n) != napi_ok || n < 0) {
                    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "defaultDocMemLimit must be >= 0");
                    goto fail_cfg;
                }
                cfg.default_doc_mem_limit = (size_t)n;
            }
            if (get_opt_prop(env, argv[0], "defaultTimeoutMs", &val, &present) && present) {
                uint32_t ms = 0;
                if (napi_get_value_uint32(env, val, &ms) != napi_ok) {
                    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "defaultTimeoutMs must be uint32");
                    goto fail_cfg;
                }
                cfg.default_timeout_ms = ms;
            }
        }
    }

    webr_engine_t *raw_eng = NULL;
    webr_status_t  st      = g_api.engine_create(&cfg, &raw_eng);
    free(ua);
    free(ca);
    free(proxy);

    if (st != WEBR_OK) {
        return throw_webr_status(env, st, NULL, "webr_engine_create failed");
    }

    engine_wrap_t *wrap = (engine_wrap_t *)calloc(1u, sizeof(*wrap));
    if (!wrap) {
        g_api.engine_destroy(raw_eng);
        napi_throw_error(env, "WEBR_ERR_OOM", "out of memory allocating engine wrapper");
        return NULL;
    }
    wrap->magic    = WEBR_MAGIC_ENGINE;
    wrap->ptr      = raw_eng;
    wrap->js_alive = true;

    napi_value ext = NULL;
    if (napi_create_external(env, wrap, engine_finalizer, NULL, &ext) != napi_ok) {
        g_api.engine_destroy(raw_eng);
        free(wrap);
        napi_throw_error(env, "WEBR_ERR_INTERNAL", "napi_create_external failed for engine");
        return NULL;
    }
    return ext;

fail_cfg:
    free(ua);
    free(ca);
    free(proxy);
    return NULL;
}

static napi_value napi_webr_destroy_engine(napi_env env, napi_callback_info info) {
    size_t     argc = 1;
    napi_value argv[1];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "destroyEngine(engine) requires 1 argument");
        return NULL;
    }
    engine_wrap_t *e = unwrap_engine(env, argv[0], false);
    if (!e) {
        return NULL;
    }
    e->closed = true;
    maybe_teardown_engine(e);

    napi_value undef = NULL;
    (void)napi_get_undefined(env, &undef);
    return undef;
}

static napi_value napi_webr_create_session(napi_env env, napi_callback_info info) {
    if (!require_loaded(env)) {
        return NULL;
    }
    size_t     argc = 1;
    napi_value argv[1];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "createSession(engine) requires 1 argument");
        return NULL;
    }
    engine_wrap_t *e = unwrap_engine(env, argv[0], true);
    if (!e) {
        return NULL;
    }

    webr_session_t *raw_sess = NULL;
    webr_status_t   st       = g_api.session_create(e->ptr, &raw_sess);
    if (st != WEBR_OK) {
        return throw_webr_status(env, st, NULL, "webr_session_create failed");
    }

    session_wrap_t *wrap = (session_wrap_t *)calloc(1u, sizeof(*wrap));
    if (!wrap) {
        g_api.session_destroy(raw_sess);
        napi_throw_error(env, "WEBR_ERR_OOM", "out of memory allocating session wrapper");
        return NULL;
    }
    wrap->magic    = WEBR_MAGIC_SESSION;
    wrap->ptr      = raw_sess;
    wrap->engine   = e;
    wrap->js_alive = true;
    e->child_count++;

    napi_value ext = NULL;
    if (napi_create_external(env, wrap, session_finalizer, NULL, &ext) != napi_ok) {
        wrap->closed   = true;
        wrap->js_alive = false;
        maybe_teardown_session(wrap);
        napi_throw_error(env, "WEBR_ERR_INTERNAL", "napi_create_external failed for session");
        return NULL;
    }
    return ext;
}

static napi_value napi_webr_destroy_session(napi_env env, napi_callback_info info) {
    size_t     argc = 1;
    napi_value argv[1];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "destroySession(session) requires 1 argument");
        return NULL;
    }
    session_wrap_t *s = unwrap_session(env, argv[0], false);
    if (!s) {
        return NULL;
    }
    s->closed = true;
    maybe_teardown_session(s);

    napi_value undef = NULL;
    (void)napi_get_undefined(env, &undef);
    return undef;
}

static napi_value napi_webr_session_cancel(napi_env env, napi_callback_info info) {
    size_t     argc = 1;
    napi_value argv[1];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "sessionCancel(session) requires 1 argument");
        return NULL;
    }
    session_wrap_t *s = unwrap_session(env, argv[0], true);
    if (!s) {
        return NULL;
    }
    g_api.session_cancel(s->ptr);

    napi_value undef = NULL;
    (void)napi_get_undefined(env, &undef);
    return undef;
}

static napi_value napi_webr_session_export_state(napi_env env, napi_callback_info info) {
    size_t     argc = 2;
    napi_value argv[2];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "sessionExportState(session, [includeSecrets])");
        return NULL;
    }
    session_wrap_t *s = unwrap_session(env, argv[0], true);
    if (!s) {
        return NULL;
    }
    bool include_secrets = false;
    if (argc >= 2) {
        napi_valuetype vt = napi_undefined;
        if (napi_typeof(env, argv[1], &vt) == napi_ok && vt == napi_boolean) {
            (void)napi_get_value_bool(env, argv[1], &include_secrets);
        }
    }

    webr_buf_t    buf = { NULL, 0 };
    webr_status_t st  = g_api.session_export_state(s->ptr, include_secrets, &buf);
    if (st != WEBR_OK) {
        g_api.buf_free(&buf);
        return throw_webr_status(env, st, s->ptr, "webr_session_export_state failed");
    }
    return take_buf_to_js_string(env, &buf);
}

static napi_value napi_webr_session_import_state(napi_env env, napi_callback_info info) {
    size_t     argc = 2;
    napi_value argv[2];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 2) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "sessionImportState(session, stateJson)");
        return NULL;
    }
    session_wrap_t *s = unwrap_session(env, argv[0], true);
    if (!s) {
        return NULL;
    }
    char  *json = NULL;
    size_t len  = 0;
    if (!dup_napi_string(env, argv[1], &json, &len)) {
        return NULL;
    }
    webr_status_t st = g_api.session_import_state(s->ptr, json, len);
    free(json);
    if (st != WEBR_OK) {
        return throw_webr_status(env, st, s->ptr, "webr_session_import_state failed");
    }

    napi_value undef = NULL;
    (void)napi_get_undefined(env, &undef);
    return undef;
}

static napi_value napi_webr_session_add_identity_grant(napi_env env, napi_callback_info info) {
    size_t     argc = 2;
    napi_value argv[2];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 2) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "sessionAddIdentityGrant(session, grantJson)");
        return NULL;
    }
    session_wrap_t *s = unwrap_session(env, argv[0], true);
    if (!s) {
        return NULL;
    }
    char  *json = NULL;
    size_t len  = 0;
    if (!dup_napi_string(env, argv[1], &json, &len)) {
        return NULL;
    }
    webr_status_t st = g_api.session_add_identity_grant(s->ptr, json, len);
    free(json);
    if (st != WEBR_OK) {
        return throw_webr_status(env, st, s->ptr, "webr_session_add_identity_grant failed");
    }

    napi_value undef = NULL;
    (void)napi_get_undefined(env, &undef);
    return undef;
}

static napi_value napi_webr_session_last_error(napi_env env, napi_callback_info info) {
    size_t     argc = 1;
    napi_value argv[1];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "sessionLastError(session)");
        return NULL;
    }
    session_wrap_t *s = unwrap_session(env, argv[0], true);
    if (!s) {
        return NULL;
    }
    const webr_error_info_t *err = g_api.session_last_error(s->ptr);
    if (!err) {
        napi_value null_v = NULL;
        (void)napi_get_null(env, &null_v);
        return null_v;
    }

    napi_value obj = NULL;
    napi_value v   = NULL;
    if (napi_create_object(env, &obj) != napi_ok) {
        return NULL;
    }
    if (napi_create_int32(env, (int32_t)err->code, &v) == napi_ok) {
        (void)napi_set_named_property(env, obj, "code", v);
    }
    if (napi_create_int32(env, (int32_t)err->escalation_reason, &v) == napi_ok) {
        (void)napi_set_named_property(env, obj, "escalationReason", v);
    }
    if (napi_create_int32(env, err->http_status, &v) == napi_ok) {
        (void)napi_set_named_property(env, obj, "httpStatus", v);
    }
    if (napi_create_string_utf8(env, err->message ? err->message : "", NAPI_AUTO_LENGTH, &v) == napi_ok) {
        (void)napi_set_named_property(env, obj, "message", v);
    }
    if (napi_create_string_utf8(env, err->detail_json ? err->detail_json : "", NAPI_AUTO_LENGTH, &v) == napi_ok) {
        (void)napi_set_named_property(env, obj, "detailJson", v);
    }
    return obj;
}

static napi_value napi_webr_create_page(napi_env env, napi_callback_info info) {
    if (!require_loaded(env)) {
        return NULL;
    }
    size_t     argc = 1;
    napi_value argv[1];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "createPage(session) requires 1 argument");
        return NULL;
    }
    session_wrap_t *s = unwrap_session(env, argv[0], true);
    if (!s) {
        return NULL;
    }

    webr_page_t  *raw_page = NULL;
    webr_status_t st       = g_api.page_create(s->ptr, &raw_page);
    if (st != WEBR_OK) {
        return throw_webr_status(env, st, s->ptr, "webr_page_create failed");
    }

    page_wrap_t *wrap = (page_wrap_t *)calloc(1u, sizeof(*wrap));
    if (!wrap) {
        g_api.page_destroy(raw_page);
        napi_throw_error(env, "WEBR_ERR_OOM", "out of memory allocating page wrapper");
        return NULL;
    }
    wrap->magic    = WEBR_MAGIC_PAGE;
    wrap->ptr      = raw_page;
    wrap->session  = s;
    wrap->js_alive = true;
    s->child_count++;

    napi_value ext = NULL;
    if (napi_create_external(env, wrap, page_finalizer, NULL, &ext) != napi_ok) {
        wrap->js_alive = false;
        teardown_page_handle(wrap);
        free(wrap);
        napi_throw_error(env, "WEBR_ERR_INTERNAL", "napi_create_external failed for page");
        return NULL;
    }
    return ext;
}

static napi_value napi_webr_destroy_page(napi_env env, napi_callback_info info) {
    size_t     argc = 1;
    napi_value argv[1];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "destroyPage(page) requires 1 argument");
        return NULL;
    }
    page_wrap_t *p = unwrap_page(env, argv[0], false);
    if (!p) {
        return NULL;
    }
    teardown_page_handle(p);

    napi_value undef = NULL;
    (void)napi_get_undefined(env, &undef);
    return undef;
}

static napi_value napi_webr_load_html(napi_env env, napi_callback_info info) {
    size_t     argc = 3;
    napi_value argv[3];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 2) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "loadHtml(page, html, [baseUrl])");
        return NULL;
    }
    page_wrap_t *p = unwrap_page(env, argv[0], true);
    if (!p) {
        return NULL;
    }

    char  *html     = NULL;
    size_t html_len = 0;
    if (!dup_napi_string(env, argv[1], &html, &html_len)) {
        return NULL;
    }

    char *base_url = NULL;
    if (argc >= 3) {
        napi_valuetype vt = napi_undefined;
        if (napi_typeof(env, argv[2], &vt) == napi_ok && vt != napi_undefined && vt != napi_null) {
            if (!dup_napi_string(env, argv[2], &base_url, NULL)) {
                free(html);
                return NULL;
            }
        }
    }

    webr_status_t st = g_api.page_load_html(
        p->ptr, html, html_len, base_url ? base_url : "about:blank");
    free(html);
    free(base_url);

    if (st != WEBR_OK) {
        return throw_webr_status(
            env, st, p->session ? p->session->ptr : NULL, "webr_page_load_html failed");
    }

    napi_value undef = NULL;
    (void)napi_get_undefined(env, &undef);
    return undef;
}

static napi_value napi_webr_navigate(napi_env env, napi_callback_info info) {
    size_t     argc = 3;
    napi_value argv[3];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 2) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "navigate(page, url, [options])");
        return NULL;
    }
    page_wrap_t *p = unwrap_page(env, argv[0], true);
    if (!p) {
        return NULL;
    }

    char *url = NULL;
    if (!dup_napi_string(env, argv[1], &url, NULL)) {
        return NULL;
    }

    webr_nav_opts_t opts;
    g_api.nav_opts_init(&opts);
    char *wait_until = NULL;

    if (argc >= 3) {
        napi_valuetype vt = napi_undefined;
        if (napi_typeof(env, argv[2], &vt) == napi_ok && vt == napi_object) {
            napi_value val     = NULL;
            bool       present = false;

            if (get_opt_prop(env, argv[2], "tierPolicy", &val, &present) && present) {
                int32_t tp = 0;
                if (napi_get_value_int32(env, val, &tp) != napi_ok) {
                    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "tierPolicy must be int32");
                    goto fail_nav;
                }
                opts.tier_policy = (webr_tier_policy_t)tp;
            }
            if (get_opt_prop(env, argv[2], "waitUntil", &val, &present) && present) {
                if (!dup_napi_string(env, val, &wait_until, NULL)) {
                    goto fail_nav;
                }
                opts.wait_until = wait_until;
            }
            if (get_opt_prop(env, argv[2], "timeoutMs", &val, &present) && present) {
                uint32_t ms = 0;
                if (napi_get_value_uint32(env, val, &ms) != napi_ok) {
                    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "timeoutMs must be uint32");
                    goto fail_nav;
                }
                opts.timeout_ms = ms;
            }
            if (get_opt_prop(env, argv[2], "loadStylesheets", &val, &present) && present) {
                bool b = true;
                if (napi_get_value_bool(env, val, &b) != napi_ok) {
                    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "loadStylesheets must be boolean");
                    goto fail_nav;
                }
                opts.load_stylesheets = b;
            }
        }
    }

    webr_status_t st = g_api.page_navigate(p->ptr, url, &opts);
    free(url);
    free(wait_until);

    if (st != WEBR_OK) {
        return throw_webr_status(
            env, st, p->session ? p->session->ptr : NULL, "webr_page_navigate failed");
    }

    napi_value undef = NULL;
    (void)napi_get_undefined(env, &undef);
    return undef;

fail_nav:
    free(url);
    free(wait_until);
    return NULL;
}

static napi_value napi_webr_snapshot_json(napi_env env, napi_callback_info info) {
    size_t     argc = 2;
    napi_value argv[2];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "snapshotJson(page, [options])");
        return NULL;
    }
    page_wrap_t *p = unwrap_page(env, argv[0], true);
    if (!p) {
        return NULL;
    }

    webr_snapshot_opts_t opts;
    g_api.snapshot_opts_init(&opts);
    char *mode      = NULL;
    char *scope_ref = NULL;

    if (argc >= 2) {
        napi_valuetype vt = napi_undefined;
        if (napi_typeof(env, argv[1], &vt) == napi_ok && vt == napi_object) {
            napi_value val     = NULL;
            bool       present = false;

            if (get_opt_prop(env, argv[1], "mode", &val, &present) && present) {
                if (!dup_napi_string(env, val, &mode, NULL)) {
                    goto fail_snap;
                }
                opts.mode = mode;
            }
            if (get_opt_prop(env, argv[1], "sinceEpoch", &val, &present) && present) {
                int64_t ep = 0;
                if (napi_get_value_int64(env, val, &ep) != napi_ok || ep < 0) {
                    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "sinceEpoch must be >= 0");
                    goto fail_snap;
                }
                opts.since_epoch = (uint64_t)ep;
            }
            if (get_opt_prop(env, argv[1], "scopeRef", &val, &present) && present) {
                if (!dup_napi_string(env, val, &scope_ref, NULL)) {
                    goto fail_snap;
                }
                opts.scope_ref = scope_ref;
            }
            if (get_opt_prop(env, argv[1], "maxNodes", &val, &present) && present) {
                uint32_t mn = 0;
                if (napi_get_value_uint32(env, val, &mn) != napi_ok) {
                    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "maxNodes must be uint32");
                    goto fail_snap;
                }
                opts.max_nodes = mn;
            }
            if (get_opt_prop(env, argv[1], "maxTextChars", &val, &present) && present) {
                uint32_t mt = 0;
                if (napi_get_value_uint32(env, val, &mt) != napi_ok) {
                    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "maxTextChars must be uint32");
                    goto fail_snap;
                }
                opts.max_text_chars = mt;
            }
            if (get_opt_prop(env, argv[1], "includeForms", &val, &present) && present) {
                bool b = true;
                if (napi_get_value_bool(env, val, &b) != napi_ok) {
                    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "includeForms must be boolean");
                    goto fail_snap;
                }
                opts.include_forms = b;
            }
            if (get_opt_prop(env, argv[1], "includeStructuredData", &val, &present) && present) {
                bool b = true;
                if (napi_get_value_bool(env, val, &b) != napi_ok) {
                    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "includeStructuredData must be boolean");
                    goto fail_snap;
                }
                opts.include_structured_data = b;
            }
            if (get_opt_prop(env, argv[1], "includeTools", &val, &present) && present) {
                bool b = true;
                if (napi_get_value_bool(env, val, &b) != napi_ok) {
                    napi_throw_type_error(env, "ERR_INVALID_ARG_TYPE", "includeTools must be boolean");
                    goto fail_snap;
                }
                opts.include_tools = b;
            }
        }
    }

    webr_buf_t    buf = { NULL, 0 };
    webr_status_t st  = g_api.page_snapshot_json(p->ptr, &opts, &buf);
    free(mode);
    free(scope_ref);

    if (st != WEBR_OK) {
        g_api.buf_free(&buf);
        return throw_webr_status(
            env, st, p->session ? p->session->ptr : NULL, "webr_page_snapshot_json failed");
    }
    return take_buf_to_js_string(env, &buf);

fail_snap:
    free(mode);
    free(scope_ref);
    return NULL;
}

static napi_value napi_webr_act_json(napi_env env, napi_callback_info info) {
    size_t     argc = 2;
    napi_value argv[2];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 2) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "actJson(page, actionJson)");
        return NULL;
    }
    page_wrap_t *p = unwrap_page(env, argv[0], true);
    if (!p) {
        return NULL;
    }
    char  *act_str = NULL;
    size_t act_len = 0;
    if (!dup_napi_string(env, argv[1], &act_str, &act_len)) {
        return NULL;
    }

    webr_buf_t    buf = { NULL, 0 };
    webr_status_t st  = g_api.page_act_json(p->ptr, act_str, act_len, &buf);
    free(act_str);

    if (st != WEBR_OK) {
        g_api.buf_free(&buf);
        return throw_webr_status(
            env, st, p->session ? p->session->ptr : NULL, "webr_page_act_json failed");
    }
    return take_buf_to_js_string(env, &buf);
}

static napi_value napi_webr_call_tool(napi_env env, napi_callback_info info) {
    size_t     argc = 4;
    napi_value argv[4];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 2) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS",
                              "callTool(page, toolName, [argsJson], [allowConsequential])");
        return NULL;
    }
    page_wrap_t *p = unwrap_page(env, argv[0], true);
    if (!p) {
        return NULL;
    }

    char *tool_name = NULL;
    if (!dup_napi_string(env, argv[1], &tool_name, NULL)) {
        return NULL;
    }

    char  *args_str = NULL;
    size_t args_len = 0;
    if (argc >= 3) {
        napi_valuetype vt = napi_undefined;
        if (napi_typeof(env, argv[2], &vt) == napi_ok && vt != napi_undefined && vt != napi_null) {
            if (!dup_napi_string(env, argv[2], &args_str, &args_len)) {
                free(tool_name);
                return NULL;
            }
        }
    }

    bool allow_conseq = false;
    if (argc >= 4) {
        napi_valuetype vt = napi_undefined;
        if (napi_typeof(env, argv[3], &vt) == napi_ok && vt == napi_boolean) {
            (void)napi_get_value_bool(env, argv[3], &allow_conseq);
        }
    }

    const char   *eff_args = args_str ? args_str : "{}";
    size_t        eff_len  = args_str ? args_len : 2u;
    webr_buf_t    buf      = { NULL, 0 };
    webr_status_t st       = g_api.page_call_tool(
        p->ptr, tool_name, eff_args, eff_len, allow_conseq, &buf);

    free(tool_name);
    free(args_str);

    if (st != WEBR_OK) {
        g_api.buf_free(&buf);
        return throw_webr_status(
            env, st, p->session ? p->session->ptr : NULL, "webr_page_call_tool failed");
    }
    return take_buf_to_js_string(env, &buf);
}

static napi_value napi_webr_eval_js(napi_env env, napi_callback_info info) {
    size_t     argc = 2;
    napi_value argv[2];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 2) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "evalJs(page, script)");
        return NULL;
    }
    page_wrap_t *p = unwrap_page(env, argv[0], true);
    if (!p) {
        return NULL;
    }
    char  *script = NULL;
    size_t len    = 0;
    if (!dup_napi_string(env, argv[1], &script, &len)) {
        return NULL;
    }

    webr_buf_t    buf = { NULL, 0 };
    webr_status_t st  = g_api.page_eval_js(p->ptr, script, len, &buf);
    free(script);

    if (st != WEBR_OK) {
        g_api.buf_free(&buf);
        return throw_webr_status(
            env, st, p->session ? p->session->ptr : NULL, "webr_page_eval_js failed");
    }
    return take_buf_to_js_string(env, &buf);
}

static napi_value napi_webr_export_handoff(napi_env env, napi_callback_info info) {
    size_t     argc = 2;
    napi_value argv[2];
    if (napi_get_cb_info(env, info, &argc, argv, NULL, NULL) != napi_ok || argc < 1) {
        napi_throw_type_error(env, "ERR_MISSING_ARGS", "exportHandoff(page, [includeSecrets])");
        return NULL;
    }
    page_wrap_t *p = unwrap_page(env, argv[0], true);
    if (!p) {
        return NULL;
    }
    bool include_secrets = false;
    if (argc >= 2) {
        napi_valuetype vt = napi_undefined;
        if (napi_typeof(env, argv[1], &vt) == napi_ok && vt == napi_boolean) {
            (void)napi_get_value_bool(env, argv[1], &include_secrets);
        }
    }

    webr_buf_t    buf = { NULL, 0 };
    webr_status_t st  = g_api.page_export_handoff(p->ptr, include_secrets, &buf);
    if (st != WEBR_OK) {
        g_api.buf_free(&buf);
        return throw_webr_status(
            env, st, p->session ? p->session->ptr : NULL, "webr_page_export_handoff failed");
    }
    return take_buf_to_js_string(env, &buf);
}

/* ==========================================================================
 * Module Registration
 * ========================================================================== */

static napi_value webr_addon_init(napi_env env, napi_value exports) {
    const napi_property_descriptor descs[] = {
        { "loadLibrary", NULL, napi_webr_load_library, NULL, NULL, NULL, napi_default, NULL },
        { "version", NULL, napi_webr_version, NULL, NULL, NULL, napi_default, NULL },
        { "createEngine", NULL, napi_webr_create_engine, NULL, NULL, NULL, napi_default, NULL },
        { "destroyEngine", NULL, napi_webr_destroy_engine, NULL, NULL, NULL, napi_default, NULL },
        { "createSession", NULL, napi_webr_create_session, NULL, NULL, NULL, napi_default, NULL },
        { "destroySession", NULL, napi_webr_destroy_session, NULL, NULL, NULL, napi_default, NULL },
        { "sessionCancel", NULL, napi_webr_session_cancel, NULL, NULL, NULL, napi_default, NULL },
        { "sessionExportState", NULL, napi_webr_session_export_state, NULL, NULL, NULL, napi_default, NULL },
        { "sessionImportState", NULL, napi_webr_session_import_state, NULL, NULL, NULL, napi_default, NULL },
        { "sessionAddIdentityGrant", NULL, napi_webr_session_add_identity_grant, NULL, NULL, NULL, napi_default, NULL },
        { "sessionLastError", NULL, napi_webr_session_last_error, NULL, NULL, NULL, napi_default, NULL },
        { "createPage", NULL, napi_webr_create_page, NULL, NULL, NULL, napi_default, NULL },
        { "destroyPage", NULL, napi_webr_destroy_page, NULL, NULL, NULL, napi_default, NULL },
        { "loadHtml", NULL, napi_webr_load_html, NULL, NULL, NULL, napi_default, NULL },
        { "navigate", NULL, napi_webr_navigate, NULL, NULL, NULL, napi_default, NULL },
        { "snapshotJson", NULL, napi_webr_snapshot_json, NULL, NULL, NULL, napi_default, NULL },
        { "actJson", NULL, napi_webr_act_json, NULL, NULL, NULL, napi_default, NULL },
        { "callTool", NULL, napi_webr_call_tool, NULL, NULL, NULL, napi_default, NULL },
        { "evalJs", NULL, napi_webr_eval_js, NULL, NULL, NULL, napi_default, NULL },
        { "exportHandoff", NULL, napi_webr_export_handoff, NULL, NULL, NULL, napi_default, NULL }
    };

    if (napi_define_properties(env, exports, sizeof(descs) / sizeof(descs[0]), descs) != napi_ok) {
        napi_throw_error(env, "WEBR_INIT_FAILED", "failed to export WebR N-API bindings");
        return NULL;
    }
    return exports;
}

#ifndef NODE_GYP_MODULE_NAME
#  define NODE_GYP_MODULE_NAME webr_addon
#endif

NAPI_MODULE(NODE_GYP_MODULE_NAME, webr_addon_init)
