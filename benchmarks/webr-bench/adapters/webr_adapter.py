"""WebR Python ctypes adapter for webr-bench (webr-py-minimal / webr-py-portable)."""

from __future__ import annotations

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Any, Dict, List, Optional

BENCH_DIR = Path(__file__).resolve().parent.parent
REPO_ROOT = BENCH_DIR.parent.parent
if str(BENCH_DIR) not in sys.path:
    sys.path.insert(0, str(BENCH_DIR))

from adapters.base import BenchAdapter, path_size_mb, standard_result
import fixtures_server as fs
from tasks import (
    THROUGHPUT_TASK_ID,
    estimate_tokens,
    eval_t01_en_article,
    eval_t02_zh_article,
    eval_t03_structured,
    eval_t04_css_injection,
    eval_t05_visibility,
    eval_t08_spa_shell,
)

DEFAULT_LIBS = {
    "minimal": "/var/tmp/webr-m3-rel/libwebr.so",
    "portable": "/var/tmp/webr-m4-portable/libwebr.so",
}


def measure_stripped_elf_mb(lib_path: str) -> float:
    """Measure real stripped ELF footprint (MiB) of a shared library without mutating it."""
    if not lib_path or not os.path.isfile(lib_path):
        return 0.0
    fd, tmp_path = tempfile.mkstemp(prefix="webr_strip_", suffix=".so")
    os.close(fd)
    try:
        shutil.copy2(lib_path, tmp_path)
        subprocess.run(
            ["strip", "--strip-unneeded", tmp_path],
            check=False,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        return round(os.path.getsize(tmp_path) / (1024.0 * 1024.0), 3)
    finally:
        try:
            os.unlink(tmp_path)
        except OSError:
            pass


def _percentile(values: List[float], pct: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    idx = int(round((pct / 100.0) * (len(ordered) - 1)))
    idx = max(0, min(len(ordered) - 1, idx))
    return round(ordered[idx], 3)


class WebRAdapter(BenchAdapter):
    """Drives WebR via zero-dependency Python ctypes bindings (bindings/python/webr.py)."""

    def __init__(self, variant: str = "minimal", lib_path: Optional[str] = None) -> None:
        self.variant = variant
        self.lib_path = lib_path or DEFAULT_LIBS.get(variant, DEFAULT_LIBS["minimal"])
        self.name = f"webr-py-{variant}"
        self.label = (
            "WebR (Python ctypes, Minimal)"
            if variant == "minimal"
            else "WebR (Python ctypes, Portable TLS)"
        )
        self.kind = "micro-runtime"
        self._webr: Any = None
        self._engine: Any = None
        self._session: Any = None
        self._page: Any = None
        self._exported_state_full: Optional[str] = None
        self._exported_state_redacted: Optional[str] = None

    def disk_footprint_mb(self) -> float:
        so_mb = measure_stripped_elf_mb(self.lib_path)
        py_binding = str(REPO_ROOT / "bindings" / "python" / "webr.py")
        return round(so_mb + path_size_mb(py_binding), 3)

    def startup(self) -> None:
        py_dir = str(REPO_ROOT / "bindings" / "python")
        if py_dir not in sys.path:
            sys.path.insert(0, py_dir)
        import webr  # type: ignore[import-not-found]

        self._webr = webr
        webr.load_library(self.lib_path)
        self._engine = webr.Engine(block_private_ips=False, lib_path=self.lib_path)
        self._session = self._engine.new_session()
        self._page = self._session.new_page()

    def shutdown(self) -> None:
        for obj_name in ("_page", "_session", "_engine"):
            obj = getattr(self, obj_name, None)
            if obj is not None:
                try:
                    obj.close()
                except Exception:
                    pass
                setattr(self, obj_name, None)

    def _run_login_flow(self, base_a: str) -> Dict[str, Any]:
        with self._engine.new_session() as sess:
            with sess.new_page() as page:
                page.navigate(f"{base_a}/login")
                page.act(
                    {
                        "op": "fill",
                        "locator": {"role": "textbox", "name": "Username"},
                        "value": "alice",
                    }
                )
                page.act(
                    {
                        "op": "fill",
                        "locator": {"role": "password", "name": "Password"},
                        "value": "s3cr3t_pass",
                    }
                )
                pre_snap = page.snapshot_json(mode="full")
                password_masked = (
                    "s3cr3t_pass" not in pre_snap and '"masked":true' in pre_snap
                )
                page.act(
                    {
                        "op": "check",
                        "locator": {"role": "checkbox", "name": "Remember me"},
                    }
                )
                page.act(
                    {
                        "op": "select",
                        "locator": {"role": "combobox", "name": "Plan"},
                        "value": "enterprise",
                    }
                )
                page.act(
                    {
                        "op": "click",
                        "locator": {"role": "button", "name": "Sign In"},
                    }
                )
                post_snap = page.snapshot_json(mode="full")
                state_full = sess.export_state(include_secrets=True)
                state_redacted = sess.export_state(include_secrets=False)
                self._exported_state_full = state_full
                self._exported_state_redacted = state_redacted
                return {
                    "post_snap": post_snap,
                    "password_masked": password_masked,
                    "state_full": state_full,
                    "state_redacted": state_redacted,
                }

    def run_task(self, task_id: str, base_a: str, base_b: str) -> Dict[str, Any]:
        webr = self._webr
        page = self._page
        sess = self._session
        t0 = time.perf_counter()

        try:
            if task_id == "T01_en_div_soup_article":
                page.navigate(f"{base_a}/article/en-div-soup")
                snap = page.snapshot_dict(mode="reader")
                reader = snap.get("reader") or {}
                extracted = reader.get("body_markdown") or ""
                dt = (time.perf_counter() - t0) * 1000.0
                ev = eval_t01_en_article(extracted)
                ev["reader_page_type"] = reader.get("page_type", "")
                ev["reader_title"] = reader.get("title", "")
                ev["reader_authors"] = reader.get("authors", [])
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(extracted.encode("utf-8")),
                    output_tokens=estimate_tokens(extracted),
                    raw_html_bytes=len(fs.EN_ARTICLE_HTML.encode("utf-8")),
                    details=ev,
                )

            if task_id == "T02_zh_cjk_gb18030_article":
                page.navigate(f"{base_a}/article/zh-gb18030")
                snap = page.snapshot_dict(mode="reader")
                reader = snap.get("reader") or {}
                extracted = reader.get("body_markdown") or ""
                dt = (time.perf_counter() - t0) * 1000.0
                ev = eval_t02_zh_article(extracted)
                ev["reader_page_type"] = reader.get("page_type", "")
                ev["reader_title"] = reader.get("title", "")
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(extracted.encode("utf-8")),
                    output_tokens=estimate_tokens(extracted),
                    raw_html_bytes=len(fs.ZH_ARTICLE_BYTES),
                    details=ev,
                )

            if task_id == "T03_structured_feed_jsonld":
                page.navigate(f"{base_a}/product/structured")
                prod_json = page.snapshot_json(mode="full", include_structured_data=True)
                page.navigate(f"{base_a}/feed.xml")
                feed_json = page.snapshot_json(mode="full")
                dt = (time.perf_counter() - t0) * 1000.0
                ev = eval_t03_structured(prod_json, feed_json)
                combined = prod_json + "\n" + feed_json
                raw_bytes = len(fs.PRODUCT_HTML.encode("utf-8")) + len(
                    fs.FEED_XML.encode("utf-8")
                )
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(combined.encode("utf-8")),
                    output_tokens=estimate_tokens(combined),
                    raw_html_bytes=raw_bytes,
                    details=ev,
                )

            if task_id == "T04_css_hidden_injection":
                page.navigate(f"{base_a}/article/css-injection", load_stylesheets=True)
                snap_json = page.snapshot_json(mode="full")
                dt = (time.perf_counter() - t0) * 1000.0
                ev = eval_t04_css_injection(snap_json)
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(snap_json.encode("utf-8")),
                    output_tokens=estimate_tokens(snap_json),
                    raw_html_bytes=len(fs.CSS_INJECTION_HTML.encode("utf-8")),
                    details=ev,
                )

            if task_id == "T05_visibility_recovery":
                page.navigate(
                    f"{base_a}/page/visibility-recovery", load_stylesheets=True
                )
                snap_json = page.snapshot_json(mode="full")
                dt = (time.perf_counter() - t0) * 1000.0
                ev = eval_t05_visibility(snap_json)
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(snap_json.encode("utf-8")),
                    output_tokens=estimate_tokens(snap_json),
                    raw_html_bytes=len(fs.VISIBILITY_RECOVERY_HTML.encode("utf-8")),
                    details=ev,
                )

            if task_id == "T06_csrf_cookie_login":
                res = self._run_login_flow(base_a)
                dt = (time.perf_counter() - t0) * 1000.0
                post_snap = res["post_snap"]
                auth_ok = "Authenticated Workspace: alice (enterprise)" in post_snap
                passed = bool(auth_ok and res["password_masked"])
                return standard_result(
                    supported=True,
                    passed=passed,
                    latency_ms=dt,
                    output_bytes=len(post_snap.encode("utf-8")),
                    output_tokens=estimate_tokens(post_snap),
                    raw_html_bytes=len(fs.LOGIN_HTML.encode("utf-8")),
                    details={
                        "authenticated": auth_ok,
                        "password_masked": res["password_masked"],
                    },
                )

            if task_id == "T07_session_state_replay":
                if not self._exported_state_full:
                    self._run_login_flow(base_a)
                state_full = self._exported_state_full or ""
                state_redacted = self._exported_state_redacted or ""
                redaction_ok = (
                    "auth_ok_77" not in state_redacted
                    and "[REDACTED]" in state_redacted
                )
                with self._engine.new_session() as sess2:
                    sess2.import_state(state_full)
                    with sess2.new_page() as page2:
                        page2.navigate(f"{base_a}/dashboard")
                        snap2 = page2.snapshot_json(mode="full")
                dt = (time.perf_counter() - t0) * 1000.0
                replay_ok = "Authenticated Workspace: alice (enterprise)" in snap2
                return standard_result(
                    supported=True,
                    passed=bool(replay_ok and redaction_ok),
                    latency_ms=dt,
                    output_bytes=len(snap2.encode("utf-8")),
                    output_tokens=estimate_tokens(snap2),
                    details={
                        "replay_authenticated": replay_ok,
                        "secrets_redacted_by_default": redaction_ok,
                    },
                )

            if task_id == "T08_spa_empty_shell_hydration":
                page.navigate(f"{base_a}/spa/empty-shell")
                snap_json = page.snapshot_json(mode="full")
                dt = (time.perf_counter() - t0) * 1000.0
                ev = eval_t08_spa_shell(snap_json)
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(snap_json.encode("utf-8")),
                    output_tokens=estimate_tokens(snap_json),
                    raw_html_bytes=len(fs.SPA_EMPTY_SHELL_HTML.encode("utf-8")),
                    details=ev,
                )

            if task_id == "T09_spa_todomvc_workflow":
                page.navigate(f"{base_a}/spa/todomvc")
                page.act(
                    {
                        "op": "fill",
                        "locator": {"selector": "#todo-input"},
                        "value": "Buy milk",
                    }
                )
                page.act({"op": "click", "locator": {"selector": "#add-btn"}})
                page.act(
                    {
                        "op": "fill",
                        "locator": {"selector": "#todo-input"},
                        "value": "Ship WebR",
                    }
                )
                page.act({"op": "click", "locator": {"selector": "#add-btn"}})
                snap_added = page.snapshot_json(mode="full")
                ok_added = "2 total, 0 done" in snap_added

                page.act(
                    {
                        "op": "check",
                        "locator": {"selector": ".todo-chk[data-idx='0']"},
                    }
                )
                snap_checked = page.snapshot_json(mode="full")
                ok_checked = "2 total, 1 done" in snap_checked

                page.act(
                    {
                        "op": "click",
                        "locator": {"selector": ".del-btn[data-idx='0']"},
                    }
                )
                snap_deleted = page.snapshot_json(mode="full")
                ok_deleted = (
                    "1 total, 0 done" in snap_deleted
                    and "Ship WebR" in snap_deleted
                    and "Buy milk" not in snap_deleted
                )
                dt = (time.perf_counter() - t0) * 1000.0
                passed = bool(ok_added and ok_checked and ok_deleted)
                return standard_result(
                    supported=True,
                    passed=passed,
                    latency_ms=dt,
                    output_bytes=len(snap_deleted.encode("utf-8")),
                    output_tokens=estimate_tokens(snap_deleted),
                    raw_html_bytes=len(fs.SPA_TODOMVC_HTML.encode("utf-8")),
                    details={
                        "step_added": ok_added,
                        "step_checked": ok_checked,
                        "step_deleted": ok_deleted,
                    },
                )

            if task_id == "T10_spa_async_fetch_settle":
                page.navigate(f"{base_a}/spa/async-orders")
                page.act({"op": "click", "locator": {"selector": "#load-orders"}})
                snap_json = page.snapshot_json(mode="full")
                deadline = time.perf_counter() + 1.5
                while (
                    "Order #8841 - Mechanical Keyboard (shipped)" not in snap_json
                    and time.perf_counter() < deadline
                ):
                    sess.poll_once(10)
                    snap_json = page.snapshot_json(mode="full")
                dt = (time.perf_counter() - t0) * 1000.0
                passed = "Order #8841 - Mechanical Keyboard (shipped)" in snap_json
                return standard_result(
                    supported=True,
                    passed=passed,
                    latency_ms=dt,
                    output_bytes=len(snap_json.encode("utf-8")),
                    output_tokens=estimate_tokens(snap_json),
                    raw_html_bytes=len(fs.SPA_ASYNC_ORDERS_HTML.encode("utf-8")),
                    details={"settled": passed},
                )

            if task_id == "T11_webmcp_tool_governance":
                page.navigate(f"{base_a}/spa/webmcp")
                snap = page.snapshot_dict(mode="full", include_tools=True)
                tools = snap.get("tools") or []
                tool_names = {t.get("name") for t in tools if isinstance(t, dict)}
                discovered = {"searchCatalog", "transferFunds"}.issubset(tool_names)

                ro_raw = page.call_tool("searchCatalog", {"q": "keyboard"})
                ro_obj = json.loads(ro_raw)
                ro_ok = (
                    ro_obj.get("query") == "keyboard"
                    and "Item-A" in (ro_obj.get("results") or [])
                )

                gate_blocked = False
                try:
                    page.call_tool(
                        "transferFunds", {"amount": 250}, allow_consequential=False
                    )
                except webr.WebrError as exc:
                    gate_blocked = (
                        exc.status == webr.WebrStatus.STATUS_CONFIRMATION_REQ
                    )

                approved_raw = page.call_tool(
                    "transferFunds", {"amount": 250}, allow_consequential=True
                )
                approved_obj = json.loads(approved_raw)
                approved_ok = approved_obj.get("transferred") == 250
                dt = (time.perf_counter() - t0) * 1000.0
                passed = bool(discovered and ro_ok and gate_blocked and approved_ok)
                out_str = json.dumps(
                    {"tools": sorted(tool_names), "ro": ro_obj, "approved": approved_obj}
                )
                return standard_result(
                    supported=True,
                    passed=passed,
                    latency_ms=dt,
                    output_bytes=len(out_str.encode("utf-8")),
                    output_tokens=estimate_tokens(out_str),
                    raw_html_bytes=len(fs.SPA_WEBMCP_HTML.encode("utf-8")),
                    details={
                        "discovered_tools": sorted(tool_names),
                        "readonly_tool_ok": ro_ok,
                        "consequential_gate_blocked": gate_blocked,
                        "consequential_approved_ok": approved_ok,
                    },
                )

            if task_id == "T12_ssrf_and_challenge_guard":
                # (a) Default Engine() enforces block_private_ips=True
                ssrf_metadata_blocked = False
                ssrf_loopback_blocked = False
                with webr.Engine(lib_path=self.lib_path) as guard_eng:
                    with guard_eng.new_session() as guard_sess:
                        with guard_sess.new_page() as guard_page:
                            try:
                                guard_page.navigate(
                                    "http://169.254.169.254/latest/meta-data/"
                                )
                            except webr.WebrError as exc:
                                ssrf_metadata_blocked = (
                                    exc.status == webr.WebrStatus.ERR_SSRF_BLOCKED
                                )
                            try:
                                guard_page.navigate(f"{base_a}/article/en-div-soup")
                            except webr.WebrError as exc:
                                ssrf_loopback_blocked = (
                                    exc.status == webr.WebrStatus.ERR_SSRF_BLOCKED
                                )

                # (b) 403 Turnstile challenge -> STATUS_ESCALATION_REQUIRED + WEBR_ESC_CHALLENGE
                esc_detected = False
                handoff_ok = False
                handoff_json = ""
                try:
                    page.navigate(f"{base_a}/challenge")
                except webr.WebrError as exc:
                    esc_detected = (
                        exc.status == webr.WebrStatus.STATUS_ESCALATION_REQUIRED
                        and exc.escalation_reason
                        == webr.WebrEscalationReason.CHALLENGE
                    )
                    handoff_json = page.export_handoff(include_secrets=False)
                    h_obj = json.loads(handoff_json)
                    handoff_ok = (
                        h_obj.get("handoff_version") == "1.0"
                        and h_obj.get("reason") == "WEBR_ESC_CHALLENGE"
                    )

                dt = (time.perf_counter() - t0) * 1000.0
                passed = bool(
                    ssrf_metadata_blocked
                    and ssrf_loopback_blocked
                    and esc_detected
                    and handoff_ok
                )
                return standard_result(
                    supported=True,
                    passed=passed,
                    latency_ms=dt,
                    output_bytes=len(handoff_json.encode("utf-8")),
                    output_tokens=estimate_tokens(handoff_json),
                    raw_html_bytes=len(fs.CHALLENGE_HTML.encode("utf-8")),
                    details={
                        "ssrf_metadata_blocked": ssrf_metadata_blocked,
                        "ssrf_loopback_blocked": ssrf_loopback_blocked,
                        "challenge_escalation_detected": esc_detected,
                        "handoff_bundle_valid": handoff_ok,
                    },
                )

            if task_id == THROUGHPUT_TASK_ID:
                latencies: List[float] = []
                pages_correct = 0
                total_out_bytes = 0
                total_raw_bytes = 0
                t_start = time.perf_counter()
                for i in range(50):
                    tp0 = time.perf_counter()
                    page.navigate(f"{base_a}/batch/{i}", load_stylesheets=True)
                    snap_json = page.snapshot_json(mode="full")
                    latencies.append((time.perf_counter() - tp0) * 1000.0)
                    total_out_bytes += len(snap_json.encode("utf-8"))
                    total_raw_bytes += len(fs.build_batch_page(i).encode("utf-8"))
                    if i < 30:
                        ok = (
                            f"Batch Article #{i}" in snap_json
                            and f"HIDDEN_BATCH_TRAP_{i}" not in snap_json
                        )
                    elif i < 40:
                        ok = f"Batch Form #{i}" in snap_json
                    else:
                        ok = (
                            f"Batch SPA #{i}" in snap_json
                            and f"Hydrated payload {i}" in snap_json
                        )
                    if ok:
                        pages_correct += 1
                total_ms = (time.perf_counter() - t_start) * 1000.0
                pps = round(50.0 / max(total_ms / 1000.0, 1e-6), 2)
                return standard_result(
                    supported=True,
                    passed=(pages_correct == 50),
                    latency_ms=total_ms,
                    output_bytes=total_out_bytes,
                    output_tokens=0,
                    raw_html_bytes=total_raw_bytes,
                    details={
                        "pages": 50,
                        "pages_correct": pages_correct,
                        "pages_per_sec": pps,
                        "p50_ms": _percentile(latencies, 50.0),
                        "p95_ms": _percentile(latencies, 95.0),
                    },
                )

            return standard_result(
                supported=False, passed=False, error=f"unknown task: {task_id}"
            )
        except Exception as exc:
            dt = (time.perf_counter() - t0) * 1000.0
            return standard_result(
                supported=True, passed=False, latency_ms=dt, error=repr(exc)
            )
