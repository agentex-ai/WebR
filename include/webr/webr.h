#ifndef WEBR_H
#define WEBR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * WebR Public C11 ABI (v1.0)
 * Frozen contract per RFC-0001 / RFC-0003 / RFC-0004.
 * ========================================================================== */

#define WEBR_ABI_VERSION   0x00010000u /* v1.0.0 */
#define WEBR_VERSION_MAJOR 0
#define WEBR_VERSION_MINOR 1
#define WEBR_VERSION_PATCH 0

#if defined(_WIN32) || defined(__CYGWIN__)
#  if defined(WEBR_BUILDING_SHARED)
#    define WEBR_API __declspec(dllexport)
#  elif defined(WEBR_USING_SHARED)
#    define WEBR_API __declspec(dllimport)
#  else
#    define WEBR_API
#  endif
#elif defined(__GNUC__) && __GNUC__ >= 4
#  define WEBR_API __attribute__((visibility("default")))
#else
#  define WEBR_API
#endif

/* Opaque handles */
typedef struct webr_engine   webr_engine_t;
typedef struct webr_session  webr_session_t;
typedef struct webr_page     webr_page_t;
typedef struct webr_snapshot webr_snapshot_t;

/* 64-bit generational node handle: [doc_seq:16][gen:16][slot_idx:32] */
typedef uint64_t webr_node_id_t;

#define WEBR_NODE_ID_NULL ((webr_node_id_t)0)
#define WEBR_INDEX_NONE   UINT32_MAX

/* Unified status codes */
typedef enum webr_status {
    WEBR_OK                         = 0,
    WEBR_ERR_INVALID_ARG            = 1,
    WEBR_ERR_OOM                    = 2,
    WEBR_ERR_RESOURCE_LIMIT         = 3,
    WEBR_ERR_TIMEOUT                = 4,
    WEBR_ERR_CANCELLED              = 5,
    WEBR_ERR_NETWORK                = 6,
    WEBR_ERR_SSRF_BLOCKED           = 7,
    WEBR_ERR_POLICY_DENIED          = 8,  /* AIOS / host policy denied */
    WEBR_ERR_STALE_NODE             = 9,
    WEBR_ERR_NOT_FOUND              = 10,
    WEBR_ERR_AMBIGUOUS_TARGET       = 11,
    WEBR_ERR_NOT_VISIBLE            = 12,
    WEBR_ERR_DISABLED               = 13,
    WEBR_ERR_JS_EXCEPTION           = 14,
    WEBR_STATUS_CONFIRMATION_REQ    = 15, /* WebMCP consequentialHint requires confirmation */
    WEBR_STATUS_ESCALATION_REQUIRED = 16, /* Tier-2 full browser escalation required */
    WEBR_ERR_INTERNAL               = 255
} webr_status_t;

/* Execution tier scheduling policy */
typedef enum webr_tier_policy {
    WEBR_TIER_AUTO      = 0,
    WEBR_TIER_ZERO_ONLY = 1,
    WEBR_TIER_FORCE_JS  = 2
} webr_tier_policy_t;

/* Standardized Tier-2 escalation reasons */
typedef enum webr_escalation_reason {
    WEBR_ESC_NONE        = 0,
    WEBR_ESC_CHALLENGE   = 1,
    WEBR_ESC_CANVAS_UI   = 2,
    WEBR_ESC_AUTH_POPUP  = 3,
    WEBR_ESC_MISSING_API = 4,
    WEBR_ESC_JS_CRASH    = 5
} webr_escalation_reason_t;

/* APIR semantic role enum (RFC-0003 §2.1) */
typedef uint8_t webr_role_t;

enum {
    WEBR_ROLE_DOCUMENT = 0,
    WEBR_ROLE_MAIN,
    WEBR_ROLE_NAVIGATION,
    WEBR_ROLE_BANNER,
    WEBR_ROLE_CONTENTINFO,
    WEBR_ROLE_REGION,
    WEBR_ROLE_SEARCH,
    WEBR_ROLE_FORM,
    WEBR_ROLE_DIALOG,
    WEBR_ROLE_ALERT,
    WEBR_ROLE_HEADING,
    WEBR_ROLE_PARAGRAPH,
    WEBR_ROLE_TEXT,
    WEBR_ROLE_LIST,
    WEBR_ROLE_LISTITEM,
    WEBR_ROLE_TABLE,
    WEBR_ROLE_ROW,
    WEBR_ROLE_CELL,
    WEBR_ROLE_COLUMNHEADER,
    WEBR_ROLE_LINK,
    WEBR_ROLE_BUTTON,
    WEBR_ROLE_TEXTBOX,
    WEBR_ROLE_SEARCHBOX,
    WEBR_ROLE_PASSWORD,
    WEBR_ROLE_CHECKBOX,
    WEBR_ROLE_RADIO,
    WEBR_ROLE_COMBOBOX,
    WEBR_ROLE_OPTION,
    WEBR_ROLE_TAB,
    WEBR_ROLE_TABPANEL,
    WEBR_ROLE_MENU,
    WEBR_ROLE_MENUITEM,
    WEBR_ROLE_IMG,
    WEBR_ROLE_GENERIC_INTERACTIVE
};

/* APIR executable action bitmask (RFC-0003 §2.1) */
enum {
    WEBR_ACT_NONE   = 0,
    WEBR_ACT_CLICK  = 1u << 0,
    WEBR_ACT_FILL   = 1u << 1,
    WEBR_ACT_SELECT = 1u << 2,
    WEBR_ACT_CHECK  = 1u << 3,
    WEBR_ACT_SUBMIT = 1u << 4,
    WEBR_ACT_FOCUS  = 1u << 5,
    WEBR_ACT_EXPAND = 1u << 6
};

/* APIR semantic state bitmask (RFC-0003 §2.1) */
enum {
    WEBR_STATE_NONE      = 0,
    WEBR_STATE_DISABLED  = 1u << 0,
    WEBR_STATE_READONLY  = 1u << 1,
    WEBR_STATE_REQUIRED  = 1u << 2,
    WEBR_STATE_CHECKED   = 1u << 3,
    WEBR_STATE_SELECTED  = 1u << 4,
    WEBR_STATE_EXPANDED  = 1u << 5,
    WEBR_STATE_FOCUSED   = 1u << 6,
    WEBR_STATE_INVALID   = 1u << 7,
    WEBR_STATE_UNTRUSTED = 1u << 8
};

/* Heap-allocated buffer owned by libwebr; release with webr_buf_free() */
typedef struct webr_buf {
    char  *data;
    size_t len;
} webr_buf_t;

/* Non-owning string slice */
typedef struct webr_str_view {
    const char *ptr;
    size_t      len;
} webr_str_view_t;

/* Per-session structured error record */
typedef struct webr_error_info {
    webr_status_t            code;
    webr_escalation_reason_t escalation_reason;
    int32_t                  http_status;
    const char              *message;
    const char              *detail_json;
} webr_error_info_t;

/* Forward declaration for pluggable transport backend (RFC-0004 §1.1) */
typedef struct webr_transport_vtable webr_transport_vtable_t;

/* --------------------------------------------------------------------------
 * AIOS / Host governance hooks (all fields optional; NULL = built-in default)
 * -------------------------------------------------------------------------- */
typedef struct webr_host_hooks {
    uint32_t struct_size;
    void    *user_data;

    /* 1. URL / resolved-IP access arbitration: return true to allow, false to deny */
    bool (*policy_check_url)(void *ud, const char *url, const char *resolved_ip, const char *method);

    /* 2. Optional transport backend override (AIOS proxy gateway / zero-egress sandbox) */
    const webr_transport_vtable_t *transport_override;

    /* 3. Dynamic credential relay (AIOS Vault): output Authorization/Cookie patch JSON */
    webr_status_t (*resolve_identity)(void *ud, const char *origin, bool is_retry_401, webr_buf_t *out_headers_json);

    /* 4. Consequential action confirmation (e.g. WebMCP consequentialHint=true) */
    bool (*confirm_action)(void *ud, const char *page_url, const char *summary_json, size_t len);

    /* 5. Optional state persistence hook (sync .webrs / JSON snapshot to AIOS store) */
    webr_status_t (*persist_state)(void *ud, const char *session_key, const char *state_json, size_t len);

    /* 6. Optional sandbox initialization hook (used in standalone process isolation mode) */
    int (*sandbox_enter)(void *ud);

    /* 7. Optional structured audit & telemetry callback */
    void (*on_telemetry)(void *ud, const char *event_name, const char *payload_json, size_t len);
} webr_host_hooks_t;

/* Engine creation configuration */
typedef struct webr_engine_config {
    uint32_t                 struct_size;
    uint32_t                 abi_version;
    const char              *user_agent;
    const char              *ca_bundle_path;        /* NULL uses system default CA */
    const char              *proxy_url;
    bool                     block_private_ips;     /* default true (SSRF guard) */
    size_t                   default_js_mem_limit;  /* default 32 MiB */
    size_t                   default_doc_mem_limit; /* default 24 MiB */
    uint32_t                 default_timeout_ms;    /* default 15000 ms */
    const webr_host_hooks_t *host_hooks;            /* optional AIOS / host hooks */
} webr_engine_config_t;

/* Navigation options */
typedef struct webr_nav_opts {
    uint32_t           struct_size;
    webr_tier_policy_t tier_policy;
    const char        *wait_until;       /* "domcontentloaded" | "load" | "networkidle" */
    uint32_t           timeout_ms;
    bool               load_stylesheets; /* default true */
} webr_nav_opts_t;

/* APIR snapshot options */
typedef struct webr_snapshot_opts {
    uint32_t    struct_size;
    const char *mode;                    /* "full" | "interactive_only" | "reader" */
    uint64_t    since_epoch;             /* 0 = full snapshot; >0 = delta APIR */
    const char *scope_ref;
    uint32_t    max_nodes;               /* default 512 */
    uint32_t    max_text_chars;          /* default 16000 */
    bool        include_forms;
    bool        include_structured_data;
    bool        include_tools;
} webr_snapshot_opts_t;

/* Read-only zero-copy APIR node view (Track A) */
typedef struct webr_agent_node_view {
    webr_node_id_t  source_node;
    uint32_t        ref_id;
    uint32_t        parent_idx;
    uint32_t        first_child;
    uint32_t        next_sibling;
    webr_role_t     role;
    uint8_t         heading_level;
    uint16_t        actions;
    uint16_t        states;
    webr_str_view_t name;
    webr_str_view_t value;
    webr_str_view_t text;
} webr_agent_node_view_t;

/* --------------------------------------------------------------------------
 * 0. Version & Config Initialization Helpers
 * -------------------------------------------------------------------------- */
WEBR_API const char *webr_version_string(void);
WEBR_API void        webr_engine_config_init(webr_engine_config_t *cfg);
WEBR_API void        webr_nav_opts_init(webr_nav_opts_t *opts);
WEBR_API void        webr_snapshot_opts_init(webr_snapshot_opts_t *opts);

/* --------------------------------------------------------------------------
 * 1. Engine & Session Lifecycle
 * -------------------------------------------------------------------------- */
WEBR_API webr_status_t webr_engine_create(const webr_engine_config_t *cfg, webr_engine_t **out_engine);
WEBR_API void          webr_engine_destroy(webr_engine_t *engine);

WEBR_API webr_status_t webr_session_create(webr_engine_t *engine, webr_session_t **out_session);
WEBR_API void          webr_session_destroy(webr_session_t *session);
WEBR_API void          webr_session_cancel(webr_session_t *session); /* thread-safe */

WEBR_API webr_status_t webr_session_export_state(webr_session_t *session, bool include_secrets, webr_buf_t *out_json);
WEBR_API webr_status_t webr_session_import_state(webr_session_t *session, const char *state_json, size_t len);
WEBR_API webr_status_t webr_session_add_identity_grant(webr_session_t *session, const char *grant_json, size_t len);

/* --------------------------------------------------------------------------
 * 2. Page Lifecycle, Navigation & Offline HTML Load
 * -------------------------------------------------------------------------- */
WEBR_API webr_status_t webr_page_create(webr_session_t *session, webr_page_t **out_page);
WEBR_API void          webr_page_destroy(webr_page_t *page);

WEBR_API webr_status_t webr_page_navigate(webr_page_t *page, const char *url, const webr_nav_opts_t *opts);
WEBR_API webr_status_t webr_page_load_html(webr_page_t *page, const char *html, size_t len, const char *base_url);

/* --------------------------------------------------------------------------
 * 3. Dual-Track APIR Snapshot (Zero-Copy C View + FFI-Friendly JSON)
 * -------------------------------------------------------------------------- */
WEBR_API webr_status_t webr_page_snapshot(webr_page_t *page, const webr_snapshot_opts_t *opts, webr_snapshot_t **out_snap);
WEBR_API uint64_t      webr_snapshot_dom_epoch(const webr_snapshot_t *snap);
WEBR_API size_t        webr_snapshot_node_count(const webr_snapshot_t *snap);
WEBR_API bool          webr_snapshot_get_node(const webr_snapshot_t *snap, size_t idx, webr_agent_node_view_t *out_view);
WEBR_API webr_status_t webr_snapshot_to_json(const webr_snapshot_t *snap, webr_buf_t *out_json);
WEBR_API void          webr_snapshot_destroy(webr_snapshot_t *snap);

WEBR_API webr_status_t webr_page_snapshot_json(webr_page_t *page, const webr_snapshot_opts_t *opts, webr_buf_t *out_json);

/* --------------------------------------------------------------------------
 * 4. Renderless Actions, WebMCP Tools & Controlled JS Evaluation
 * -------------------------------------------------------------------------- */
WEBR_API webr_status_t webr_page_act_json(webr_page_t *page, const char *action_json, size_t len, webr_buf_t *out_result_json);
WEBR_API webr_status_t webr_page_call_tool(webr_page_t *page, const char *tool_name, const char *args_json,
                                           size_t args_len, bool allow_consequential, webr_buf_t *out_result_json);
WEBR_API webr_status_t webr_page_eval_js(webr_page_t *page, const char *script, size_t len, webr_buf_t *out_json);

/* --------------------------------------------------------------------------
 * 5. Tier-2 Escalation Handoff Export
 * -------------------------------------------------------------------------- */
WEBR_API webr_status_t webr_page_export_handoff(webr_page_t *page, bool include_secrets, webr_buf_t *out_json);

/* --------------------------------------------------------------------------
 * 6. Low-Level Event Loop Integration (epoll)
 * -------------------------------------------------------------------------- */
WEBR_API int           webr_session_get_epoll_fd(webr_session_t *session);
WEBR_API webr_status_t webr_session_poll_once(webr_session_t *session, int timeout_ms);

/* --------------------------------------------------------------------------
 * 7. Error Retrieval & Memory Management
 * -------------------------------------------------------------------------- */
WEBR_API const webr_error_info_t *webr_session_last_error(const webr_session_t *session);
WEBR_API void                     webr_buf_free(webr_buf_t *buf);

#ifdef __cplusplus
}
#endif

#endif /* WEBR_H */
