//! Raw FFI bindings to `libwebr` (`include/webr/webr.h`, C11 ABI v1.0).
//!
//! All 31 exported symbols, `#[repr(C)]` structures, enumerations, bitflags,
//! and opaque handles match `include/webr/webr.h` exactly.

#![no_std]
#![allow(
    non_camel_case_types,
    non_snake_case,
    non_upper_case_globals,
    clippy::missing_safety_doc
)]

use core::ffi::{c_char, c_int, c_void};
use core::marker::{PhantomData, PhantomPinned};

/* ==========================================================================
 * ABI & Version Constants
 * ========================================================================== */

pub const WEBR_ABI_VERSION: u32 = 0x0001_0000;
pub const WEBR_VERSION_MAJOR: u32 = 0;
pub const WEBR_VERSION_MINOR: u32 = 1;
pub const WEBR_VERSION_PATCH: u32 = 0;

/* ==========================================================================
 * Opaque Handles
 * ========================================================================== */

#[repr(C)]
pub struct webr_engine {
    _data: [u8; 0],
    _marker: PhantomData<(*mut u8, PhantomPinned)>,
}
pub type webr_engine_t = webr_engine;

#[repr(C)]
pub struct webr_session {
    _data: [u8; 0],
    _marker: PhantomData<(*mut u8, PhantomPinned)>,
}
pub type webr_session_t = webr_session;

#[repr(C)]
pub struct webr_page {
    _data: [u8; 0],
    _marker: PhantomData<(*mut u8, PhantomPinned)>,
}
pub type webr_page_t = webr_page;

#[repr(C)]
pub struct webr_snapshot {
    _data: [u8; 0],
    _marker: PhantomData<(*mut u8, PhantomPinned)>,
}
pub type webr_snapshot_t = webr_snapshot;

/// Forward declaration for pluggable transport backend (RFC-0004 §1.1).
#[repr(C)]
pub struct webr_transport_vtable {
    _data: [u8; 0],
    _marker: PhantomData<(*mut u8, PhantomPinned)>,
}
pub type webr_transport_vtable_t = webr_transport_vtable;

/* ==========================================================================
 * Generational Node Handle
 * ========================================================================== */

/// 64-bit generational node handle: `[doc_seq:16][gen:16][slot_idx:32]`.
pub type webr_node_id_t = u64;

pub const WEBR_NODE_ID_NULL: webr_node_id_t = 0;
pub const WEBR_INDEX_NONE: u32 = u32::MAX;

/* ==========================================================================
 * Enumerations & Bitmasks
 * ========================================================================== */

/// Unified status codes (`enum webr_status`).
#[repr(C)]
#[derive(Copy, Clone, Debug, PartialEq, Eq, Hash)]
pub enum webr_status {
    WEBR_OK = 0,
    WEBR_ERR_INVALID_ARG = 1,
    WEBR_ERR_OOM = 2,
    WEBR_ERR_RESOURCE_LIMIT = 3,
    WEBR_ERR_TIMEOUT = 4,
    WEBR_ERR_CANCELLED = 5,
    WEBR_ERR_NETWORK = 6,
    WEBR_ERR_SSRF_BLOCKED = 7,
    /// AIOS / host policy denied.
    WEBR_ERR_POLICY_DENIED = 8,
    WEBR_ERR_STALE_NODE = 9,
    WEBR_ERR_NOT_FOUND = 10,
    WEBR_ERR_AMBIGUOUS_TARGET = 11,
    WEBR_ERR_NOT_VISIBLE = 12,
    WEBR_ERR_DISABLED = 13,
    WEBR_ERR_JS_EXCEPTION = 14,
    /// WebMCP `consequentialHint` requires confirmation.
    WEBR_STATUS_CONFIRMATION_REQ = 15,
    /// Tier-2 full browser escalation required.
    WEBR_STATUS_ESCALATION_REQUIRED = 16,
    WEBR_ERR_INTERNAL = 255,
}
pub type webr_status_t = webr_status;

/// Execution tier scheduling policy (`enum webr_tier_policy`).
#[repr(C)]
#[derive(Copy, Clone, Debug, PartialEq, Eq, Hash)]
pub enum webr_tier_policy {
    WEBR_TIER_AUTO = 0,
    WEBR_TIER_ZERO_ONLY = 1,
    WEBR_TIER_FORCE_JS = 2,
}
pub type webr_tier_policy_t = webr_tier_policy;

/// Standardized Tier-2 escalation reasons (`enum webr_escalation_reason`).
#[repr(C)]
#[derive(Copy, Clone, Debug, PartialEq, Eq, Hash)]
pub enum webr_escalation_reason {
    WEBR_ESC_NONE = 0,
    WEBR_ESC_CHALLENGE = 1,
    WEBR_ESC_CANVAS_UI = 2,
    WEBR_ESC_AUTH_POPUP = 3,
    WEBR_ESC_MISSING_API = 4,
    WEBR_ESC_JS_CRASH = 5,
}
pub type webr_escalation_reason_t = webr_escalation_reason;

/// APIR semantic role enum (RFC-0003 §2.1).
pub type webr_role_t = u8;

pub const WEBR_ROLE_DOCUMENT: webr_role_t = 0;
pub const WEBR_ROLE_MAIN: webr_role_t = 1;
pub const WEBR_ROLE_NAVIGATION: webr_role_t = 2;
pub const WEBR_ROLE_BANNER: webr_role_t = 3;
pub const WEBR_ROLE_CONTENTINFO: webr_role_t = 4;
pub const WEBR_ROLE_REGION: webr_role_t = 5;
pub const WEBR_ROLE_SEARCH: webr_role_t = 6;
pub const WEBR_ROLE_FORM: webr_role_t = 7;
pub const WEBR_ROLE_DIALOG: webr_role_t = 8;
pub const WEBR_ROLE_ALERT: webr_role_t = 9;
pub const WEBR_ROLE_HEADING: webr_role_t = 10;
pub const WEBR_ROLE_PARAGRAPH: webr_role_t = 11;
pub const WEBR_ROLE_TEXT: webr_role_t = 12;
pub const WEBR_ROLE_LIST: webr_role_t = 13;
pub const WEBR_ROLE_LISTITEM: webr_role_t = 14;
pub const WEBR_ROLE_TABLE: webr_role_t = 15;
pub const WEBR_ROLE_ROW: webr_role_t = 16;
pub const WEBR_ROLE_CELL: webr_role_t = 17;
pub const WEBR_ROLE_COLUMNHEADER: webr_role_t = 18;
pub const WEBR_ROLE_LINK: webr_role_t = 19;
pub const WEBR_ROLE_BUTTON: webr_role_t = 20;
pub const WEBR_ROLE_TEXTBOX: webr_role_t = 21;
pub const WEBR_ROLE_SEARCHBOX: webr_role_t = 22;
pub const WEBR_ROLE_PASSWORD: webr_role_t = 23;
pub const WEBR_ROLE_CHECKBOX: webr_role_t = 24;
pub const WEBR_ROLE_RADIO: webr_role_t = 25;
pub const WEBR_ROLE_COMBOBOX: webr_role_t = 26;
pub const WEBR_ROLE_OPTION: webr_role_t = 27;
pub const WEBR_ROLE_TAB: webr_role_t = 28;
pub const WEBR_ROLE_TABPANEL: webr_role_t = 29;
pub const WEBR_ROLE_MENU: webr_role_t = 30;
pub const WEBR_ROLE_MENUITEM: webr_role_t = 31;
pub const WEBR_ROLE_IMG: webr_role_t = 32;
pub const WEBR_ROLE_GENERIC_INTERACTIVE: webr_role_t = 33;

/// APIR executable action bitmask (RFC-0003 §2.1).
pub const WEBR_ACT_NONE: u16 = 0;
pub const WEBR_ACT_CLICK: u16 = 1 << 0;
pub const WEBR_ACT_FILL: u16 = 1 << 1;
pub const WEBR_ACT_SELECT: u16 = 1 << 2;
pub const WEBR_ACT_CHECK: u16 = 1 << 3;
pub const WEBR_ACT_SUBMIT: u16 = 1 << 4;
pub const WEBR_ACT_FOCUS: u16 = 1 << 5;
pub const WEBR_ACT_EXPAND: u16 = 1 << 6;

/// APIR semantic state bitmask (RFC-0003 §2.1).
pub const WEBR_STATE_NONE: u16 = 0;
pub const WEBR_STATE_DISABLED: u16 = 1 << 0;
pub const WEBR_STATE_READONLY: u16 = 1 << 1;
pub const WEBR_STATE_REQUIRED: u16 = 1 << 2;
pub const WEBR_STATE_CHECKED: u16 = 1 << 3;
pub const WEBR_STATE_SELECTED: u16 = 1 << 4;
pub const WEBR_STATE_EXPANDED: u16 = 1 << 5;
pub const WEBR_STATE_FOCUSED: u16 = 1 << 6;
pub const WEBR_STATE_INVALID: u16 = 1 << 7;
pub const WEBR_STATE_UNTRUSTED: u16 = 1 << 8;

/* ==========================================================================
 * C11 ABI Structures
 * ========================================================================== */

/// Heap-allocated buffer owned by `libwebr`; release with [`webr_buf_free`].
#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct webr_buf {
    pub data: *mut c_char,
    pub len: usize,
}
pub type webr_buf_t = webr_buf;

/// Non-owning string slice.
#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct webr_str_view {
    pub ptr: *const c_char,
    pub len: usize,
}
pub type webr_str_view_t = webr_str_view;

/// Per-session structured error record.
#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct webr_error_info {
    pub code: webr_status_t,
    pub escalation_reason: webr_escalation_reason_t,
    pub http_status: i32,
    pub message: *const c_char,
    pub detail_json: *const c_char,
}
pub type webr_error_info_t = webr_error_info;

/// AIOS / Host governance hooks (all fields optional; `None` / null = built-in default).
#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct webr_host_hooks {
    pub struct_size: u32,
    pub user_data: *mut c_void,

    /// 1. URL / resolved-IP access arbitration: return `true` to allow, `false` to deny.
    pub policy_check_url: Option<
        unsafe extern "C" fn(
            ud: *mut c_void,
            url: *const c_char,
            resolved_ip: *const c_char,
            method: *const c_char,
        ) -> bool,
    >,

    /// 2. Optional transport backend override (AIOS proxy gateway / zero-egress sandbox).
    pub transport_override: *const webr_transport_vtable_t,

    /// 3. Dynamic credential relay (AIOS Vault): output Authorization/Cookie patch JSON.
    pub resolve_identity: Option<
        unsafe extern "C" fn(
            ud: *mut c_void,
            origin: *const c_char,
            is_retry_401: bool,
            out_headers_json: *mut webr_buf_t,
        ) -> webr_status_t,
    >,

    /// 4. Consequential action confirmation (e.g. WebMCP `consequentialHint=true`).
    pub confirm_action: Option<
        unsafe extern "C" fn(
            ud: *mut c_void,
            page_url: *const c_char,
            summary_json: *const c_char,
            len: usize,
        ) -> bool,
    >,

    /// 5. Optional state persistence hook (sync `.webrs` / JSON snapshot to AIOS store).
    pub persist_state: Option<
        unsafe extern "C" fn(
            ud: *mut c_void,
            session_key: *const c_char,
            state_json: *const c_char,
            len: usize,
        ) -> webr_status_t,
    >,

    /// 6. Optional sandbox initialization hook (used in standalone process isolation mode).
    pub sandbox_enter: Option<unsafe extern "C" fn(ud: *mut c_void) -> c_int>,

    /// 7. Optional structured audit & telemetry callback.
    pub on_telemetry: Option<
        unsafe extern "C" fn(
            ud: *mut c_void,
            event_name: *const c_char,
            payload_json: *const c_char,
            len: usize,
        ),
    >,
}
pub type webr_host_hooks_t = webr_host_hooks;

/// Engine creation configuration.
#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct webr_engine_config {
    pub struct_size: u32,
    pub abi_version: u32,
    pub user_agent: *const c_char,
    pub ca_bundle_path: *const c_char,
    pub proxy_url: *const c_char,
    pub block_private_ips: bool,
    pub default_js_mem_limit: usize,
    pub default_doc_mem_limit: usize,
    pub default_timeout_ms: u32,
    pub host_hooks: *const webr_host_hooks_t,
}
pub type webr_engine_config_t = webr_engine_config;

/// Navigation options.
#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct webr_nav_opts {
    pub struct_size: u32,
    pub tier_policy: webr_tier_policy_t,
    pub wait_until: *const c_char,
    pub timeout_ms: u32,
    pub load_stylesheets: bool,
}
pub type webr_nav_opts_t = webr_nav_opts;

/// APIR snapshot options.
#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct webr_snapshot_opts {
    pub struct_size: u32,
    pub mode: *const c_char,
    pub since_epoch: u64,
    pub scope_ref: *const c_char,
    pub max_nodes: u32,
    pub max_text_chars: u32,
    pub include_forms: bool,
    pub include_structured_data: bool,
    pub include_tools: bool,
}
pub type webr_snapshot_opts_t = webr_snapshot_opts;

/// Read-only zero-copy APIR node view (Track A).
#[repr(C)]
#[derive(Copy, Clone, Debug)]
pub struct webr_agent_node_view {
    pub source_node: webr_node_id_t,
    pub ref_id: u32,
    pub parent_idx: u32,
    pub first_child: u32,
    pub next_sibling: u32,
    pub role: webr_role_t,
    pub heading_level: u8,
    pub actions: u16,
    pub states: u16,
    pub name: webr_str_view_t,
    pub value: webr_str_view_t,
    pub text: webr_str_view_t,
}
pub type webr_agent_node_view_t = webr_agent_node_view;

/* ==========================================================================
 * Exported C11 ABI Functions (all 31 symbols)
 * ========================================================================== */

#[link(name = "webr")]
extern "C" {
    /* 0. Version & Config Initialization Helpers (4) */
    pub fn webr_version_string() -> *const c_char;
    pub fn webr_engine_config_init(cfg: *mut webr_engine_config_t);
    pub fn webr_nav_opts_init(opts: *mut webr_nav_opts_t);
    pub fn webr_snapshot_opts_init(opts: *mut webr_snapshot_opts_t);

    /* 1. Engine & Session Lifecycle (8) */
    pub fn webr_engine_create(
        cfg: *const webr_engine_config_t,
        out_engine: *mut *mut webr_engine_t,
    ) -> webr_status_t;
    pub fn webr_engine_destroy(engine: *mut webr_engine_t);

    pub fn webr_session_create(
        engine: *mut webr_engine_t,
        out_session: *mut *mut webr_session_t,
    ) -> webr_status_t;
    pub fn webr_session_destroy(session: *mut webr_session_t);
    pub fn webr_session_cancel(session: *mut webr_session_t);

    pub fn webr_session_export_state(
        session: *mut webr_session_t,
        include_secrets: bool,
        out_json: *mut webr_buf_t,
    ) -> webr_status_t;
    pub fn webr_session_import_state(
        session: *mut webr_session_t,
        state_json: *const c_char,
        len: usize,
    ) -> webr_status_t;
    pub fn webr_session_add_identity_grant(
        session: *mut webr_session_t,
        grant_json: *const c_char,
        len: usize,
    ) -> webr_status_t;

    /* 2. Page Lifecycle, Navigation & Offline HTML Load (4) */
    pub fn webr_page_create(
        session: *mut webr_session_t,
        out_page: *mut *mut webr_page_t,
    ) -> webr_status_t;
    pub fn webr_page_destroy(page: *mut webr_page_t);

    pub fn webr_page_navigate(
        page: *mut webr_page_t,
        url: *const c_char,
        opts: *const webr_nav_opts_t,
    ) -> webr_status_t;
    pub fn webr_page_load_html(
        page: *mut webr_page_t,
        html: *const c_char,
        len: usize,
        base_url: *const c_char,
    ) -> webr_status_t;

    /* 3. Dual-Track APIR Snapshot (7) */
    pub fn webr_page_snapshot(
        page: *mut webr_page_t,
        opts: *const webr_snapshot_opts_t,
        out_snap: *mut *mut webr_snapshot_t,
    ) -> webr_status_t;
    pub fn webr_snapshot_dom_epoch(snap: *const webr_snapshot_t) -> u64;
    pub fn webr_snapshot_node_count(snap: *const webr_snapshot_t) -> usize;
    pub fn webr_snapshot_get_node(
        snap: *const webr_snapshot_t,
        idx: usize,
        out_view: *mut webr_agent_node_view_t,
    ) -> bool;
    pub fn webr_snapshot_to_json(
        snap: *const webr_snapshot_t,
        out_json: *mut webr_buf_t,
    ) -> webr_status_t;
    pub fn webr_snapshot_destroy(snap: *mut webr_snapshot_t);

    pub fn webr_page_snapshot_json(
        page: *mut webr_page_t,
        opts: *const webr_snapshot_opts_t,
        out_json: *mut webr_buf_t,
    ) -> webr_status_t;

    /* 4. Renderless Actions, WebMCP Tools & Controlled JS Evaluation (3) */
    pub fn webr_page_act_json(
        page: *mut webr_page_t,
        action_json: *const c_char,
        len: usize,
        out_result_json: *mut webr_buf_t,
    ) -> webr_status_t;
    pub fn webr_page_call_tool(
        page: *mut webr_page_t,
        tool_name: *const c_char,
        args_json: *const c_char,
        args_len: usize,
        allow_consequential: bool,
        out_result_json: *mut webr_buf_t,
    ) -> webr_status_t;
    pub fn webr_page_eval_js(
        page: *mut webr_page_t,
        script: *const c_char,
        len: usize,
        out_json: *mut webr_buf_t,
    ) -> webr_status_t;

    /* 5. Tier-2 Escalation Handoff Export (1) */
    pub fn webr_page_export_handoff(
        page: *mut webr_page_t,
        include_secrets: bool,
        out_json: *mut webr_buf_t,
    ) -> webr_status_t;

    /* 6. Low-Level Event Loop Integration (2) */
    pub fn webr_session_get_epoll_fd(session: *mut webr_session_t) -> c_int;
    pub fn webr_session_poll_once(
        session: *mut webr_session_t,
        timeout_ms: c_int,
    ) -> webr_status_t;

    /* 7. Error Retrieval & Memory Management (2) */
    pub fn webr_session_last_error(session: *const webr_session_t) -> *const webr_error_info_t;
    pub fn webr_buf_free(buf: *mut webr_buf_t);
}
