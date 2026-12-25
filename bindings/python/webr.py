"""Zero-dependency Python ctypes bindings for WebR (libwebr C11 ABI v1.0).

Auto-locates ``libwebr.so`` (or platform equivalent) via the ``WEBR_LIB_PATH``
environment variable or common build/system paths, and exposes idiomatic
context-manager wrappers (:class:`Engine`, :class:`Session`, :class:`Page`,
:class:`Snapshot`) over all 31 exported symbols of ``include/webr/webr.h``.
"""

from __future__ import annotations

import ctypes
import ctypes.util
from dataclasses import dataclass
from enum import IntEnum, IntFlag
import json
import os
from pathlib import Path
import sys
from typing import Any, Dict, Iterable, Optional, Union

__all__ = [
    "WEBR_ABI_VERSION",
    "WEBR_VERSION_MAJOR",
    "WEBR_VERSION_MINOR",
    "WEBR_VERSION_PATCH",
    "WEBR_NODE_ID_NULL",
    "WEBR_INDEX_NONE",
    "WebrStatus",
    "WebrTierPolicy",
    "WebrEscalationReason",
    "WebrRole",
    "WebrActionMask",
    "WebrStateMask",
    "WebrBuf",
    "WebrStrView",
    "WebrErrorInfo",
    "WebrHostHooks",
    "WebrEngineConfig",
    "WebrNavOpts",
    "WebrSnapshotOpts",
    "WebrAgentNodeView",
    "ErrorInfo",
    "AgentNode",
    "WebrError",
    "load_library",
    "version",
    "Engine",
    "Session",
    "Page",
    "Snapshot",
]

# ============================================================================
# ABI Constants & Enums (include/webr/webr.h)
# ============================================================================

WEBR_ABI_VERSION = 0x00010000
WEBR_VERSION_MAJOR = 0
WEBR_VERSION_MINOR = 1
WEBR_VERSION_PATCH = 0

WEBR_NODE_ID_NULL = 0
WEBR_INDEX_NONE = 0xFFFFFFFF


class WebrStatus(IntEnum):
    OK = 0
    ERR_INVALID_ARG = 1
    ERR_OOM = 2
    ERR_RESOURCE_LIMIT = 3
    ERR_TIMEOUT = 4
    ERR_CANCELLED = 5
    ERR_NETWORK = 6
    ERR_SSRF_BLOCKED = 7
    ERR_POLICY_DENIED = 8
    ERR_STALE_NODE = 9
    ERR_NOT_FOUND = 10
    ERR_AMBIGUOUS_TARGET = 11
    ERR_NOT_VISIBLE = 12
    ERR_DISABLED = 13
    ERR_JS_EXCEPTION = 14
    STATUS_CONFIRMATION_REQ = 15
    STATUS_ESCALATION_REQUIRED = 16
    ERR_INTERNAL = 255


class WebrTierPolicy(IntEnum):
    AUTO = 0
    ZERO_ONLY = 1
    FORCE_JS = 2


class WebrEscalationReason(IntEnum):
    NONE = 0
    CHALLENGE = 1
    CANVAS_UI = 2
    AUTH_POPUP = 3
    MISSING_API = 4
    JS_CRASH = 5


class WebrRole(IntEnum):
    DOCUMENT = 0
    MAIN = 1
    NAVIGATION = 2
    BANNER = 3
    CONTENTINFO = 4
    REGION = 5
    SEARCH = 6
    FORM = 7
    DIALOG = 8
    ALERT = 9
    HEADING = 10
    PARAGRAPH = 11
    TEXT = 12
    LIST = 13
    LISTITEM = 14
    TABLE = 15
    ROW = 16
    CELL = 17
    COLUMNHEADER = 18
    LINK = 19
    BUTTON = 20
    TEXTBOX = 21
    SEARCHBOX = 22
    PASSWORD = 23
    CHECKBOX = 24
    RADIO = 25
    COMBOBOX = 26
    OPTION = 27
    TAB = 28
    TABPANEL = 29
    MENU = 30
    MENUITEM = 31
    IMG = 32
    GENERIC_INTERACTIVE = 33


class WebrActionMask(IntFlag):
    NONE = 0
    CLICK = 1 << 0
    FILL = 1 << 1
    SELECT = 1 << 2
    CHECK = 1 << 3
    SUBMIT = 1 << 4
    FOCUS = 1 << 5
    EXPAND = 1 << 6


class WebrStateMask(IntFlag):
    NONE = 0
    DISABLED = 1 << 0
    READONLY = 1 << 1
    REQUIRED = 1 << 2
    CHECKED = 1 << 3
    SELECTED = 1 << 4
    EXPANDED = 1 << 5
    FOCUSED = 1 << 6
    INVALID = 1 << 7
    UNTRUSTED = 1 << 8


# ============================================================================
# C Struct Definitions (exact layout match with include/webr/webr.h)
# ============================================================================


class WebrBuf(ctypes.Structure):
    """Owned buffer returned by libwebr; always release with ``webr_buf_free``."""

    _fields_ = [
        ("data", ctypes.c_void_p),
        ("len", ctypes.c_size_t),
    ]


class WebrStrView(ctypes.Structure):
    """Non-owning string slice."""

    _fields_ = [
        ("ptr", ctypes.c_void_p),
        ("len", ctypes.c_size_t),
    ]

    def to_str(self) -> str:
        if not self.ptr or self.len == 0:
            return ""
        return ctypes.string_at(self.ptr, self.len).decode("utf-8", errors="replace")


class WebrErrorInfo(ctypes.Structure):
    _fields_ = [
        ("code", ctypes.c_int),
        ("escalation_reason", ctypes.c_int),
        ("http_status", ctypes.c_int32),
        ("message", ctypes.c_char_p),
        ("detail_json", ctypes.c_char_p),
    ]


POLICY_CHECK_URL_CB = ctypes.CFUNCTYPE(
    ctypes.c_bool,
    ctypes.c_void_p,
    ctypes.c_char_p,
    ctypes.c_char_p,
    ctypes.c_char_p,
)
RESOLVE_IDENTITY_CB = ctypes.CFUNCTYPE(
    ctypes.c_int,
    ctypes.c_void_p,
    ctypes.c_char_p,
    ctypes.c_bool,
    ctypes.POINTER(WebrBuf),
)
CONFIRM_ACTION_CB = ctypes.CFUNCTYPE(
    ctypes.c_bool,
    ctypes.c_void_p,
    ctypes.c_char_p,
    ctypes.c_char_p,
    ctypes.c_size_t,
)
PERSIST_STATE_CB = ctypes.CFUNCTYPE(
    ctypes.c_int,
    ctypes.c_void_p,
    ctypes.c_char_p,
    ctypes.c_char_p,
    ctypes.c_size_t,
)
SANDBOX_ENTER_CB = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p)
ON_TELEMETRY_CB = ctypes.CFUNCTYPE(
    None,
    ctypes.c_void_p,
    ctypes.c_char_p,
    ctypes.c_char_p,
    ctypes.c_size_t,
)


class WebrHostHooks(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("user_data", ctypes.c_void_p),
        ("policy_check_url", POLICY_CHECK_URL_CB),
        ("transport_override", ctypes.c_void_p),
        ("resolve_identity", RESOLVE_IDENTITY_CB),
        ("confirm_action", CONFIRM_ACTION_CB),
        ("persist_state", PERSIST_STATE_CB),
        ("sandbox_enter", SANDBOX_ENTER_CB),
        ("on_telemetry", ON_TELEMETRY_CB),
    ]


class WebrEngineConfig(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("abi_version", ctypes.c_uint32),
        ("user_agent", ctypes.c_char_p),
        ("ca_bundle_path", ctypes.c_char_p),
        ("proxy_url", ctypes.c_char_p),
        ("block_private_ips", ctypes.c_bool),
        ("default_js_mem_limit", ctypes.c_size_t),
        ("default_doc_mem_limit", ctypes.c_size_t),
        ("default_timeout_ms", ctypes.c_uint32),
        ("host_hooks", ctypes.POINTER(WebrHostHooks)),
    ]


class WebrNavOpts(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("tier_policy", ctypes.c_int),
        ("wait_until", ctypes.c_char_p),
        ("timeout_ms", ctypes.c_uint32),
        ("load_stylesheets", ctypes.c_bool),
    ]


class WebrSnapshotOpts(ctypes.Structure):
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("mode", ctypes.c_char_p),
        ("since_epoch", ctypes.c_uint64),
        ("scope_ref", ctypes.c_char_p),
        ("max_nodes", ctypes.c_uint32),
        ("max_text_chars", ctypes.c_uint32),
        ("include_forms", ctypes.c_bool),
        ("include_structured_data", ctypes.c_bool),
        ("include_tools", ctypes.c_bool),
    ]


class WebrAgentNodeView(ctypes.Structure):
    _fields_ = [
        ("source_node", ctypes.c_uint64),
        ("ref_id", ctypes.c_uint32),
        ("parent_idx", ctypes.c_uint32),
        ("first_child", ctypes.c_uint32),
        ("next_sibling", ctypes.c_uint32),
        ("role", ctypes.c_uint8),
        ("heading_level", ctypes.c_uint8),
        ("actions", ctypes.c_uint16),
        ("states", ctypes.c_uint16),
        ("name", WebrStrView),
        ("value", WebrStrView),
        ("text", WebrStrView),
    ]


# ============================================================================
# Pythonic Data & Error Types
# ============================================================================


@dataclass(frozen=True)
class ErrorInfo:
    code: WebrStatus
    escalation_reason: WebrEscalationReason
    http_status: int
    message: str
    detail_json: str


@dataclass(frozen=True)
class AgentNode:
    source_node: int
    ref_id: int
    parent_idx: int
    first_child: int
    next_sibling: int
    role: WebrRole
    heading_level: int
    actions: WebrActionMask
    states: WebrStateMask
    name: str
    value: str
    text: str


class WebrError(RuntimeError):
    """Raised when a ``libwebr`` C call returns a non-OK ``webr_status_t``."""

    def __init__(
        self,
        status: Union[int, WebrStatus],
        message: str = "",
        *,
        escalation_reason: WebrEscalationReason = WebrEscalationReason.NONE,
        http_status: int = 0,
        detail_json: str = "",
    ) -> None:
        try:
            self.status = WebrStatus(int(status))
        except ValueError:
            self.status = WebrStatus.ERR_INTERNAL
        self.escalation_reason = escalation_reason
        self.http_status = http_status
        self.detail_json = detail_json
        self.message = message or self.status.name
        super().__init__(f"{self.status.name} ({int(self.status)}): {self.message}")


# ============================================================================
# Shared Library Discovery & Symbol Binding
# ============================================================================

_LIB_CACHE: Dict[str, ctypes.CDLL] = {}


def _platform_lib_names() -> Iterable[str]:
    if sys.platform == "darwin":
        return ("libwebr.dylib", "libwebr.so")
    if sys.platform == "win32":
        return ("webr.dll", "libwebr.dll")
    return ("libwebr.so",)


def _candidate_library_paths() -> list[Path]:
    names = list(_platform_lib_names())
    here = Path(__file__).resolve().parent
    repo_root = here.parent.parent
    roots = [
        here,
        repo_root / "build",
        repo_root / "build-release",
        repo_root / "build-rel",
        repo_root,
        Path("/var/tmp/webr-m3-rel"),
        Path("/var/tmp/webr-m2-rel"),
        Path("/usr/local/lib"),
        Path("/usr/lib"),
    ]
    candidates: list[Path] = []
    for root in roots:
        for name in names:
            candidates.append(root / name)
    return candidates


def _configure_signatures(lib: ctypes.CDLL) -> None:
    c_void_p = ctypes.c_void_p
    c_char_p = ctypes.c_char_p
    c_size_t = ctypes.c_size_t
    c_int = ctypes.c_int
    c_bool = ctypes.c_bool
    c_uint64 = ctypes.c_uint64

    # 0. Version & Config Initialization Helpers
    lib.webr_version_string.argtypes = []
    lib.webr_version_string.restype = c_char_p

    lib.webr_engine_config_init.argtypes = [ctypes.POINTER(WebrEngineConfig)]
    lib.webr_engine_config_init.restype = None

    lib.webr_nav_opts_init.argtypes = [ctypes.POINTER(WebrNavOpts)]
    lib.webr_nav_opts_init.restype = None

    lib.webr_snapshot_opts_init.argtypes = [ctypes.POINTER(WebrSnapshotOpts)]
    lib.webr_snapshot_opts_init.restype = None

    # 1. Engine & Session Lifecycle
    lib.webr_engine_create.argtypes = [
        ctypes.POINTER(WebrEngineConfig),
        ctypes.POINTER(c_void_p),
    ]
    lib.webr_engine_create.restype = c_int

    lib.webr_engine_destroy.argtypes = [c_void_p]
    lib.webr_engine_destroy.restype = None

    lib.webr_session_create.argtypes = [c_void_p, ctypes.POINTER(c_void_p)]
    lib.webr_session_create.restype = c_int

    lib.webr_session_destroy.argtypes = [c_void_p]
    lib.webr_session_destroy.restype = None

    lib.webr_session_cancel.argtypes = [c_void_p]
    lib.webr_session_cancel.restype = None

    lib.webr_session_export_state.argtypes = [
        c_void_p,
        c_bool,
        ctypes.POINTER(WebrBuf),
    ]
    lib.webr_session_export_state.restype = c_int

    lib.webr_session_import_state.argtypes = [c_void_p, c_void_p, c_size_t]
    lib.webr_session_import_state.restype = c_int

    lib.webr_session_add_identity_grant.argtypes = [c_void_p, c_void_p, c_size_t]
    lib.webr_session_add_identity_grant.restype = c_int

    # 2. Page Lifecycle, Navigation & Offline HTML Load
    lib.webr_page_create.argtypes = [c_void_p, ctypes.POINTER(c_void_p)]
    lib.webr_page_create.restype = c_int

    lib.webr_page_destroy.argtypes = [c_void_p]
    lib.webr_page_destroy.restype = None

    lib.webr_page_navigate.argtypes = [
        c_void_p,
        c_char_p,
        ctypes.POINTER(WebrNavOpts),
    ]
    lib.webr_page_navigate.restype = c_int

    lib.webr_page_load_html.argtypes = [c_void_p, c_void_p, c_size_t, c_char_p]
    lib.webr_page_load_html.restype = c_int

    # 3. Dual-Track APIR Snapshot
    lib.webr_page_snapshot.argtypes = [
        c_void_p,
        ctypes.POINTER(WebrSnapshotOpts),
        ctypes.POINTER(c_void_p),
    ]
    lib.webr_page_snapshot.restype = c_int

    lib.webr_snapshot_dom_epoch.argtypes = [c_void_p]
    lib.webr_snapshot_dom_epoch.restype = c_uint64

    lib.webr_snapshot_node_count.argtypes = [c_void_p]
    lib.webr_snapshot_node_count.restype = c_size_t

    lib.webr_snapshot_get_node.argtypes = [
        c_void_p,
        c_size_t,
        ctypes.POINTER(WebrAgentNodeView),
    ]
    lib.webr_snapshot_get_node.restype = c_bool

    lib.webr_snapshot_to_json.argtypes = [c_void_p, ctypes.POINTER(WebrBuf)]
    lib.webr_snapshot_to_json.restype = c_int

    lib.webr_snapshot_destroy.argtypes = [c_void_p]
    lib.webr_snapshot_destroy.restype = None

    lib.webr_page_snapshot_json.argtypes = [
        c_void_p,
        ctypes.POINTER(WebrSnapshotOpts),
        ctypes.POINTER(WebrBuf),
    ]
    lib.webr_page_snapshot_json.restype = c_int

    # 4. Renderless Actions, WebMCP Tools & Controlled JS Evaluation
    lib.webr_page_act_json.argtypes = [
        c_void_p,
        c_void_p,
        c_size_t,
        ctypes.POINTER(WebrBuf),
    ]
    lib.webr_page_act_json.restype = c_int

    lib.webr_page_call_tool.argtypes = [
        c_void_p,
        c_char_p,
        c_void_p,
        c_size_t,
        c_bool,
        ctypes.POINTER(WebrBuf),
    ]
    lib.webr_page_call_tool.restype = c_int

    lib.webr_page_eval_js.argtypes = [
        c_void_p,
        c_void_p,
        c_size_t,
        ctypes.POINTER(WebrBuf),
    ]
    lib.webr_page_eval_js.restype = c_int

    # 5. Tier-2 Escalation Handoff Export
    lib.webr_page_export_handoff.argtypes = [
        c_void_p,
        c_bool,
        ctypes.POINTER(WebrBuf),
    ]
    lib.webr_page_export_handoff.restype = c_int

    # 6. Low-Level Event Loop Integration (epoll)
    lib.webr_session_get_epoll_fd.argtypes = [c_void_p]
    lib.webr_session_get_epoll_fd.restype = c_int

    lib.webr_session_poll_once.argtypes = [c_void_p, c_int]
    lib.webr_session_poll_once.restype = c_int

    # 7. Error Retrieval & Memory Management
    lib.webr_session_last_error.argtypes = [c_void_p]
    lib.webr_session_last_error.restype = ctypes.POINTER(WebrErrorInfo)

    lib.webr_buf_free.argtypes = [ctypes.POINTER(WebrBuf)]
    lib.webr_buf_free.restype = None


def load_library(lib_path: Optional[Union[str, os.PathLike[str]]] = None) -> ctypes.CDLL:
    """Load and bind ``libwebr`` using *lib_path*, ``WEBR_LIB_PATH``, or defaults."""
    explicit = lib_path or os.environ.get("WEBR_LIB_PATH")
    if explicit:
        resolved = str(Path(explicit))
        if resolved in _LIB_CACHE:
            return _LIB_CACHE[resolved]
        lib = ctypes.CDLL(resolved)
        _configure_signatures(lib)
        _LIB_CACHE[resolved] = lib
        return lib

    tried: list[str] = []
    for cand in _candidate_library_paths():
        if cand.is_file():
            key = str(cand)
            if key in _LIB_CACHE:
                return _LIB_CACHE[key]
            lib = ctypes.CDLL(key)
            _configure_signatures(lib)
            _LIB_CACHE[key] = lib
            return lib
        tried.append(str(cand))

    sys_found = ctypes.util.find_library("webr")
    if sys_found:
        if sys_found in _LIB_CACHE:
            return _LIB_CACHE[sys_found]
        lib = ctypes.CDLL(sys_found)
        _configure_signatures(lib)
        _LIB_CACHE[sys_found] = lib
        return lib

    for name in _platform_lib_names():
        try:
            if name in _LIB_CACHE:
                return _LIB_CACHE[name]
            lib = ctypes.CDLL(name)
            _configure_signatures(lib)
            _LIB_CACHE[name] = lib
            return lib
        except OSError:
            tried.append(name)

    raise FileNotFoundError(
        "Unable to locate libwebr shared library. Set WEBR_LIB_PATH or pass lib_path=. "
        f"Searched: {', '.join(tried)}"
    )


def version(lib_path: Optional[Union[str, os.PathLike[str]]] = None) -> str:
    """Return the version string reported by ``webr_version_string()``."""
    lib = load_library(lib_path)
    raw = lib.webr_version_string()
    return raw.decode("utf-8") if raw else ""


# ============================================================================
# Internal Helpers
# ============================================================================


def _to_json_bytes(value: Union[str, bytes, bytearray, Dict[str, Any], Any]) -> bytes:
    if isinstance(value, bytes):
        return value
    if isinstance(value, bytearray):
        return bytes(value)
    if isinstance(value, str):
        return value.encode("utf-8")
    return json.dumps(value, ensure_ascii=False, separators=(",", ":")).encode("utf-8")


def _to_utf8_bytes(value: Union[str, bytes, bytearray]) -> bytes:
    if isinstance(value, bytes):
        return value
    if isinstance(value, bytearray):
        return bytes(value)
    return value.encode("utf-8")


def _take_buf_str(lib: ctypes.CDLL, buf: WebrBuf) -> str:
    try:
        if not buf.data or buf.len == 0:
            return ""
        return ctypes.string_at(buf.data, buf.len).decode("utf-8", errors="replace")
    finally:
        lib.webr_buf_free(ctypes.byref(buf))


def _read_session_error(lib: ctypes.CDLL, session_handle: Optional[ctypes.c_void_p]) -> Optional[ErrorInfo]:
    if not session_handle:
        return None
    ptr = lib.webr_session_last_error(session_handle)
    if not ptr:
        return None
    info = ptr.contents
    try:
        code = WebrStatus(info.code)
    except ValueError:
        code = WebrStatus.ERR_INTERNAL
    try:
        esc = WebrEscalationReason(info.escalation_reason)
    except ValueError:
        esc = WebrEscalationReason.NONE
    return ErrorInfo(
        code=code,
        escalation_reason=esc,
        http_status=int(info.http_status),
        message=info.message.decode("utf-8", errors="replace") if info.message else "",
        detail_json=info.detail_json.decode("utf-8", errors="replace") if info.detail_json else "",
    )


def _check_status(
    status: int,
    lib: ctypes.CDLL,
    session_handle: Optional[ctypes.c_void_p] = None,
    fallback_msg: str = "",
) -> None:
    if status == WebrStatus.OK:
        return
    info = _read_session_error(lib, session_handle)
    if info is not None and (info.code == status or info.message):
        raise WebrError(
            status,
            info.message or fallback_msg,
            escalation_reason=info.escalation_reason,
            http_status=info.http_status,
            detail_json=info.detail_json,
        )
    raise WebrError(status, fallback_msg)


# ============================================================================
# Context-Manager API: Engine, Session, Page, Snapshot
# ============================================================================


class Engine:
    """Owns a ``webr_engine_t*`` handle."""

    def __init__(
        self,
        *,
        user_agent: Optional[str] = None,
        ca_bundle_path: Optional[str] = None,
        proxy_url: Optional[str] = None,
        block_private_ips: Optional[bool] = None,
        default_js_mem_limit: Optional[int] = None,
        default_doc_mem_limit: Optional[int] = None,
        default_timeout_ms: Optional[int] = None,
        lib_path: Optional[Union[str, os.PathLike[str]]] = None,
    ) -> None:
        self._lib = load_library(lib_path)
        self._handle: Optional[ctypes.c_void_p] = None

        cfg = WebrEngineConfig()
        self._lib.webr_engine_config_init(ctypes.byref(cfg))

        # Keep encoded byte buffers alive across webr_engine_create.
        self._cfg_refs: list[bytes] = []
        if user_agent is not None:
            b = user_agent.encode("utf-8")
            self._cfg_refs.append(b)
            cfg.user_agent = b
        if ca_bundle_path is not None:
            b = ca_bundle_path.encode("utf-8")
            self._cfg_refs.append(b)
            cfg.ca_bundle_path = b
        if proxy_url is not None:
            b = proxy_url.encode("utf-8")
            self._cfg_refs.append(b)
            cfg.proxy_url = b
        if block_private_ips is not None:
            cfg.block_private_ips = bool(block_private_ips)
        if default_js_mem_limit is not None:
            cfg.default_js_mem_limit = int(default_js_mem_limit)
        if default_doc_mem_limit is not None:
            cfg.default_doc_mem_limit = int(default_doc_mem_limit)
        if default_timeout_ms is not None:
            cfg.default_timeout_ms = int(default_timeout_ms)

        out = ctypes.c_void_p()
        st = self._lib.webr_engine_create(ctypes.byref(cfg), ctypes.byref(out))
        _check_status(st, self._lib, fallback_msg="webr_engine_create failed")
        self._handle = out

    @property
    def version(self) -> str:
        raw = self._lib.webr_version_string()
        return raw.decode("utf-8") if raw else ""

    @property
    def closed(self) -> bool:
        return self._handle is None

    def _require_handle(self) -> ctypes.c_void_p:
        if self._handle is None:
            raise RuntimeError("WebR Engine is already closed")
        return self._handle

    def new_session(self) -> "Session":
        return Session(self)

    def close(self) -> None:
        handle = self._handle
        if handle is not None:
            self._handle = None
            self._lib.webr_engine_destroy(handle)

    def __enter__(self) -> "Engine":
        self._require_handle()
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass


class Session:
    """Owns a ``webr_session_t*`` handle (isolated cookies, storage, epoll loop)."""

    def __init__(self, engine: Engine) -> None:
        self._engine = engine
        self._lib = engine._lib
        self._handle: Optional[ctypes.c_void_p] = None

        out = ctypes.c_void_p()
        st = self._lib.webr_session_create(engine._require_handle(), ctypes.byref(out))
        _check_status(st, self._lib, fallback_msg="webr_session_create failed")
        self._handle = out

    @property
    def closed(self) -> bool:
        return self._handle is None

    def _require_handle(self) -> ctypes.c_void_p:
        if self._handle is None:
            raise RuntimeError("WebR Session is already closed")
        return self._handle

    def new_page(self) -> "Page":
        return Page(self)

    def cancel(self) -> None:
        self._lib.webr_session_cancel(self._require_handle())

    def export_state(self, include_secrets: bool = False) -> str:
        handle = self._require_handle()
        buf = WebrBuf()
        st = self._lib.webr_session_export_state(
            handle, bool(include_secrets), ctypes.byref(buf)
        )
        if st != WebrStatus.OK:
            self._lib.webr_buf_free(ctypes.byref(buf))
            _check_status(st, self._lib, handle, "webr_session_export_state failed")
        return _take_buf_str(self._lib, buf)

    def import_state(self, state_json: Union[str, bytes, bytearray, Dict[str, Any]]) -> None:
        handle = self._require_handle()
        raw = _to_json_bytes(state_json)
        st = self._lib.webr_session_import_state(handle, raw, len(raw))
        _check_status(st, self._lib, handle, "webr_session_import_state failed")

    def add_identity_grant(self, grant_json: Union[str, bytes, bytearray, Dict[str, Any]]) -> None:
        handle = self._require_handle()
        raw = _to_json_bytes(grant_json)
        st = self._lib.webr_session_add_identity_grant(handle, raw, len(raw))
        _check_status(st, self._lib, handle, "webr_session_add_identity_grant failed")

    @property
    def epoll_fd(self) -> int:
        return int(self._lib.webr_session_get_epoll_fd(self._require_handle()))

    def poll_once(self, timeout_ms: int = 0) -> None:
        handle = self._require_handle()
        st = self._lib.webr_session_poll_once(handle, int(timeout_ms))
        _check_status(st, self._lib, handle, "webr_session_poll_once failed")

    def last_error(self) -> Optional[ErrorInfo]:
        return _read_session_error(self._lib, self._require_handle())

    def close(self) -> None:
        handle = self._handle
        if handle is not None:
            self._handle = None
            self._lib.webr_session_destroy(handle)

    def __enter__(self) -> "Session":
        self._require_handle()
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass


class Snapshot:
    """Owns a Track-A zero-copy ``webr_snapshot_t*`` handle."""

    def __init__(self, page: "Page", handle: ctypes.c_void_p) -> None:
        self._page = page
        self._lib = page._lib
        self._handle: Optional[ctypes.c_void_p] = handle

    @property
    def closed(self) -> bool:
        return self._handle is None

    def _require_handle(self) -> ctypes.c_void_p:
        if self._handle is None:
            raise RuntimeError("WebR Snapshot is already closed")
        return self._handle

    @property
    def dom_epoch(self) -> int:
        return int(self._lib.webr_snapshot_dom_epoch(self._require_handle()))

    @property
    def node_count(self) -> int:
        return int(self._lib.webr_snapshot_node_count(self._require_handle()))

    def __len__(self) -> int:
        return self.node_count

    def get_node(self, idx: int) -> AgentNode:
        view = WebrAgentNodeView()
        ok = self._lib.webr_snapshot_get_node(
            self._require_handle(), ctypes.c_size_t(idx), ctypes.byref(view)
        )
        if not ok:
            raise IndexError(f"snapshot node index out of range: {idx}")
        try:
            role = WebrRole(view.role)
        except ValueError:
            role = WebrRole.GENERIC_INTERACTIVE
        return AgentNode(
            source_node=int(view.source_node),
            ref_id=int(view.ref_id),
            parent_idx=int(view.parent_idx),
            first_child=int(view.first_child),
            next_sibling=int(view.next_sibling),
            role=role,
            heading_level=int(view.heading_level),
            actions=WebrActionMask(view.actions),
            states=WebrStateMask(view.states),
            name=view.name.to_str(),
            value=view.value.to_str(),
            text=view.text.to_str(),
        )

    def to_json(self) -> str:
        handle = self._require_handle()
        buf = WebrBuf()
        st = self._lib.webr_snapshot_to_json(handle, ctypes.byref(buf))
        if st != WebrStatus.OK:
            self._lib.webr_buf_free(ctypes.byref(buf))
            _check_status(st, self._lib, self._page._session._handle, "webr_snapshot_to_json failed")
        return _take_buf_str(self._lib, buf)

    def close(self) -> None:
        handle = self._handle
        if handle is not None:
            self._handle = None
            self._lib.webr_snapshot_destroy(handle)

    def __enter__(self) -> "Snapshot":
        self._require_handle()
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass


class Page:
    """Owns a ``webr_page_t*`` handle."""

    def __init__(self, session: Session) -> None:
        self._session = session
        self._lib = session._lib
        self._handle: Optional[ctypes.c_void_p] = None

        out = ctypes.c_void_p()
        sess_h = session._require_handle()
        st = self._lib.webr_page_create(sess_h, ctypes.byref(out))
        _check_status(st, self._lib, sess_h, "webr_page_create failed")
        self._handle = out

    @property
    def closed(self) -> bool:
        return self._handle is None

    def _require_handle(self) -> ctypes.c_void_p:
        if self._handle is None:
            raise RuntimeError("WebR Page is already closed")
        return self._handle

    def load_html(self, html: Union[str, bytes, bytearray], base_url: str = "about:blank") -> None:
        handle = self._require_handle()
        raw = _to_utf8_bytes(html)
        base_b = base_url.encode("utf-8") if base_url is not None else None
        ptr = ctypes.c_char_p(raw) if len(raw) > 0 else ctypes.c_char_p(b"")
        st = self._lib.webr_page_load_html(handle, ptr, len(raw), base_b)
        _check_status(st, self._lib, self._session._handle, "webr_page_load_html failed")

    def navigate(
        self,
        url: str,
        *,
        tier_policy: Optional[WebrTierPolicy] = None,
        wait_until: Optional[str] = None,
        timeout_ms: Optional[int] = None,
        load_stylesheets: Optional[bool] = None,
    ) -> None:
        handle = self._require_handle()
        opts = WebrNavOpts()
        self._lib.webr_nav_opts_init(ctypes.byref(opts))

        keepalive: list[bytes] = []
        if tier_policy is not None:
            opts.tier_policy = int(tier_policy)
        if wait_until is not None:
            wb = wait_until.encode("utf-8")
            keepalive.append(wb)
            opts.wait_until = wb
        if timeout_ms is not None:
            opts.timeout_ms = int(timeout_ms)
        if load_stylesheets is not None:
            opts.load_stylesheets = bool(load_stylesheets)

        st = self._lib.webr_page_navigate(handle, url.encode("utf-8"), ctypes.byref(opts))
        _check_status(st, self._lib, self._session._handle, "webr_page_navigate failed")

    def _build_snapshot_opts(
        self,
        *,
        mode: Optional[str] = None,
        since_epoch: Optional[int] = None,
        scope_ref: Optional[str] = None,
        max_nodes: Optional[int] = None,
        max_text_chars: Optional[int] = None,
        include_forms: Optional[bool] = None,
        include_structured_data: Optional[bool] = None,
        include_tools: Optional[bool] = None,
    ) -> tuple[WebrSnapshotOpts, list[bytes]]:
        opts = WebrSnapshotOpts()
        self._lib.webr_snapshot_opts_init(ctypes.byref(opts))
        keepalive: list[bytes] = []
        if mode is not None:
            mb = mode.encode("utf-8")
            keepalive.append(mb)
            opts.mode = mb
        if since_epoch is not None:
            opts.since_epoch = int(since_epoch)
        if scope_ref is not None:
            sb = scope_ref.encode("utf-8")
            keepalive.append(sb)
            opts.scope_ref = sb
        if max_nodes is not None:
            opts.max_nodes = int(max_nodes)
        if max_text_chars is not None:
            opts.max_text_chars = int(max_text_chars)
        if include_forms is not None:
            opts.include_forms = bool(include_forms)
        if include_structured_data is not None:
            opts.include_structured_data = bool(include_structured_data)
        if include_tools is not None:
            opts.include_tools = bool(include_tools)
        return opts, keepalive

    def snapshot(
        self,
        *,
        mode: Optional[str] = None,
        since_epoch: Optional[int] = None,
        scope_ref: Optional[str] = None,
        max_nodes: Optional[int] = None,
        max_text_chars: Optional[int] = None,
        include_forms: Optional[bool] = None,
        include_structured_data: Optional[bool] = None,
        include_tools: Optional[bool] = None,
    ) -> Snapshot:
        handle = self._require_handle()
        opts, _keep = self._build_snapshot_opts(
            mode=mode,
            since_epoch=since_epoch,
            scope_ref=scope_ref,
            max_nodes=max_nodes,
            max_text_chars=max_text_chars,
            include_forms=include_forms,
            include_structured_data=include_structured_data,
            include_tools=include_tools,
        )
        out = ctypes.c_void_p()
        st = self._lib.webr_page_snapshot(handle, ctypes.byref(opts), ctypes.byref(out))
        _check_status(st, self._lib, self._session._handle, "webr_page_snapshot failed")
        return Snapshot(self, out)

    def snapshot_json(
        self,
        *,
        mode: Optional[str] = None,
        since_epoch: Optional[int] = None,
        scope_ref: Optional[str] = None,
        max_nodes: Optional[int] = None,
        max_text_chars: Optional[int] = None,
        include_forms: Optional[bool] = None,
        include_structured_data: Optional[bool] = None,
        include_tools: Optional[bool] = None,
    ) -> str:
        handle = self._require_handle()
        opts, _keep = self._build_snapshot_opts(
            mode=mode,
            since_epoch=since_epoch,
            scope_ref=scope_ref,
            max_nodes=max_nodes,
            max_text_chars=max_text_chars,
            include_forms=include_forms,
            include_structured_data=include_structured_data,
            include_tools=include_tools,
        )
        buf = WebrBuf()
        st = self._lib.webr_page_snapshot_json(handle, ctypes.byref(opts), ctypes.byref(buf))
        if st != WebrStatus.OK:
            self._lib.webr_buf_free(ctypes.byref(buf))
            _check_status(st, self._lib, self._session._handle, "webr_page_snapshot_json failed")
        return _take_buf_str(self._lib, buf)

    def snapshot_dict(self, **kwargs: Any) -> Dict[str, Any]:
        return json.loads(self.snapshot_json(**kwargs))

    def act_json(self, action: Union[str, bytes, bytearray, Dict[str, Any]]) -> str:
        handle = self._require_handle()
        raw = _to_json_bytes(action)
        buf = WebrBuf()
        st = self._lib.webr_page_act_json(handle, raw, len(raw), ctypes.byref(buf))
        if st != WebrStatus.OK:
            self._lib.webr_buf_free(ctypes.byref(buf))
            _check_status(st, self._lib, self._session._handle, "webr_page_act_json failed")
        return _take_buf_str(self._lib, buf)

    def act(self, action: Union[str, bytes, bytearray, Dict[str, Any]]) -> Dict[str, Any]:
        return json.loads(self.act_json(action))

    def call_tool(
        self,
        tool_name: str,
        args: Union[str, bytes, bytearray, Dict[str, Any]] = "{}",
        *,
        allow_consequential: bool = False,
    ) -> str:
        handle = self._require_handle()
        raw_args = _to_json_bytes(args)
        buf = WebrBuf()
        st = self._lib.webr_page_call_tool(
            handle,
            tool_name.encode("utf-8"),
            raw_args,
            len(raw_args),
            bool(allow_consequential),
            ctypes.byref(buf),
        )
        if st != WebrStatus.OK:
            self._lib.webr_buf_free(ctypes.byref(buf))
            _check_status(st, self._lib, self._session._handle, "webr_page_call_tool failed")
        return _take_buf_str(self._lib, buf)

    def eval_js(self, script: Union[str, bytes, bytearray]) -> str:
        handle = self._require_handle()
        raw = _to_utf8_bytes(script)
        buf = WebrBuf()
        st = self._lib.webr_page_eval_js(handle, raw, len(raw), ctypes.byref(buf))
        if st != WebrStatus.OK:
            self._lib.webr_buf_free(ctypes.byref(buf))
            _check_status(st, self._lib, self._session._handle, "webr_page_eval_js failed")
        return _take_buf_str(self._lib, buf)

    def export_handoff(self, include_secrets: bool = False) -> str:
        handle = self._require_handle()
        buf = WebrBuf()
        st = self._lib.webr_page_export_handoff(
            handle, bool(include_secrets), ctypes.byref(buf)
        )
        if st != WebrStatus.OK:
            self._lib.webr_buf_free(ctypes.byref(buf))
            _check_status(st, self._lib, self._session._handle, "webr_page_export_handoff failed")
        return _take_buf_str(self._lib, buf)

    def close(self) -> None:
        handle = self._handle
        if handle is not None:
            self._handle = None
            self._lib.webr_page_destroy(handle)

    def __enter__(self) -> "Page":
        self._require_handle()
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass
