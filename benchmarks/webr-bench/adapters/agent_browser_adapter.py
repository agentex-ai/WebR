"""Vercel Labs agent-browser v0.45.1 CLI adapter (driving Chromium Headless Shell)."""

from __future__ import annotations

import glob
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
from typing import Any, Dict, List, Optional

BENCH_DIR = Path(__file__).resolve().parent.parent
if str(BENCH_DIR) not in sys.path:
    sys.path.insert(0, str(BENCH_DIR))

from adapters.base import (
    BenchAdapter,
    path_size_mb,
    standard_result,
    sum_process_tree_hwm_mb,
    sum_process_tree_rss_mb,
)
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

BROWSERS_ROOT = os.environ.get("WEBR_BENCH_BROWSERS_DIR", "/var/tmp/webr-bench-browsers")


def _percentile(values: List[float], pct: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    idx = int(round((pct / 100.0) * (len(ordered) - 1)))
    idx = max(0, min(len(ordered) - 1, idx))
    return round(ordered[idx], 3)


def _find_chromium_headless_shell() -> tuple[str, str]:
    for root in (
        os.environ.get("PLAYWRIGHT_BROWSERS_PATH", ""),
        os.path.expanduser("~/.cache/ms-playwright"),
        "/root/.cache/ms-playwright",
    ):
        if not root or not os.path.isdir(root):
            continue
        bins = sorted(
            glob.glob(
                os.path.join(
                    root,
                    "chromium_headless_shell-*",
                    "chrome-headless-shell-linux64",
                    "chrome-headless-shell",
                )
            )
        )
        if bins:
            cache_dir = str(Path(bins[0]).parent.parent)
            return bins[0], cache_dir
    raise FileNotFoundError("chrome-headless-shell not found in ms-playwright cache")


class AgentBrowserAdapter(BenchAdapter):
    """Drives Vercel Labs `agent-browser` v0.45.1 CLI (Rust daemon + Chromium Headless Shell)."""

    name = "agent-browser"
    label = "Vercel agent-browser 0.45.1 (Rust CLI + Chromium)"
    kind = "agent-browser-cli"

    def __init__(self) -> None:
        self._bin = os.path.join(BROWSERS_ROOT, "agent-browser")
        self._chrome_bin, self._chrome_dir = _find_chromium_headless_shell()
        self._session = f"wb_{os.getpid()}"
        self._baseline_pids: set[int] = set()
        self._state_file: Optional[str] = None
        self.engine_cold_start_ms: Optional[float] = None
        self.engine_peak_rss_mb: float = 0.0
        self.peak_tree_rss_mb: float = 0.0

    def _run(self, *args: str, timeout: float = 15.0) -> subprocess.CompletedProcess[str]:
        cmd = [
            self._bin,
            "--session",
            self._session,
            "--executable-path",
            self._chrome_bin,
            *args,
        ]
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)

    def _snapshot_matching_pids(self) -> set[int]:
        found: set[int] = set()
        try:
            for entry in os.listdir("/proc"):
                if not entry.isdigit():
                    continue
                pid = int(entry)
                if pid == os.getpid():
                    continue
                try:
                    with open(f"/proc/{pid}/cmdline", "rb") as fh:
                        raw = fh.read().decode("utf-8", "ignore")
                    if "agent-browser" in raw or "chrome-headless-shell" in raw:
                        found.add(pid)
                except OSError:
                    continue
        except OSError:
            pass
        return found

    def _sample_rss(self) -> float:
        # Sum VmRSS across all agent-browser daemon + spawned chrome-headless-shell processes
        # created after startup() (even if reparented to PID 1 via setsid/daemonization).
        pids = self._snapshot_matching_pids() - self._baseline_pids
        total_kb = 0
        for pid in pids:
            try:
                with open(f"/proc/{pid}/status", "r", encoding="utf-8") as fh:
                    for line in fh:
                        if line.startswith("VmRSS:"):
                            total_kb += int(line.split()[1])
                            break
            except OSError:
                continue
        rss = round(total_kb / 1024.0, 2)
        if rss > self.engine_peak_rss_mb:
            self.engine_peak_rss_mb = rss
        if rss > self.peak_tree_rss_mb:
            self.peak_tree_rss_mb = rss
        return rss

    def disk_footprint_mb(self) -> float:
        return round(path_size_mb(self._bin) + path_size_mb(self._chrome_dir), 3)

    def startup(self) -> None:
        if not os.path.exists(self._bin):
            raise FileNotFoundError(f"Missing agent-browser binary: {self._bin}")
        self._baseline_pids = self._snapshot_matching_pids()
        t0 = time.perf_counter()
        r = self._run("open", "about:blank", timeout=20.0)
        if r.returncode != 0:
            raise RuntimeError(f"agent-browser open about:blank failed: {r.stderr} {r.stdout}")
        self.engine_cold_start_ms = round((time.perf_counter() - t0) * 1000.0, 3)
        self._sample_rss()

    def shutdown(self) -> None:
        self._sample_rss()
        try:
            self._run("close", timeout=8.0)
        except Exception:
            pass
        if self._state_file and os.path.exists(self._state_file):
            try:
                os.unlink(self._state_file)
            except OSError:
                pass
            self._state_file = None

    def run_task(self, task_id: str, base_a: str, base_b: str) -> Dict[str, Any]:
        t0 = time.perf_counter()
        try:
            if task_id == "T01_en_div_soup_article":
                self._run("open", f"{base_a}/article/en-div-soup")
                r = self._run("read")
                extracted = r.stdout
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                ev = eval_t01_en_article(extracted)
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
                self._run("open", f"{base_a}/article/zh-gb18030")
                r = self._run("read")
                extracted = r.stdout
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                ev = eval_t02_zh_article(extracted)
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
                self._run("open", f"{base_a}/product/structured")
                p_txt = self._run("snapshot").stdout
                self._run("open", f"{base_a}/feed.xml")
                f_txt = self._run("eval", "document.documentElement ? document.documentElement.textContent : ''").stdout
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                ev = eval_t03_structured(p_txt, f_txt)
                combined = p_txt + "\n" + f_txt
                raw_bytes = len(fs.PRODUCT_HTML.encode("utf-8")) + len(fs.FEED_XML.encode("utf-8"))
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
                self._run("open", f"{base_a}/article/css-injection")
                extracted = self._run("snapshot").stdout
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                ev = eval_t04_css_injection(extracted)
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(extracted.encode("utf-8")),
                    output_tokens=estimate_tokens(extracted),
                    raw_html_bytes=len(fs.CSS_INJECTION_HTML.encode("utf-8")),
                    details=ev,
                )

            if task_id == "T05_visibility_recovery":
                self._run("open", f"{base_a}/page/visibility-recovery")
                extracted = self._run("snapshot").stdout
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                ev = eval_t05_visibility(extracted)
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(extracted.encode("utf-8")),
                    output_tokens=estimate_tokens(extracted),
                    raw_html_bytes=len(fs.VISIBILITY_RECOVERY_HTML.encode("utf-8")),
                    details=ev,
                )

            if task_id == "T06_csrf_cookie_login":
                self._run("open", f"{base_a}/login")
                self._run("fill", "#u", "alice")
                self._run("fill", "#p", "s3cr3t_pass")
                self._run("check", "#rem")
                self._run("select", "#plan", "enterprise")
                self._run("click", "button[type='submit']")
                self._run("wait", "--url", "**/dashboard")
                extracted = self._run("snapshot").stdout
                fd, sfile = tempfile.mkstemp(prefix="ab_state_", suffix=".json")
                os.close(fd)
                self._state_file = sfile
                self._run("state", "save", sfile)
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                passed = "Authenticated Workspace: alice (enterprise)" in extracted
                return standard_result(
                    supported=True,
                    passed=passed,
                    latency_ms=dt,
                    output_bytes=len(extracted.encode("utf-8")),
                    output_tokens=estimate_tokens(extracted),
                    raw_html_bytes=len(fs.LOGIN_HTML.encode("utf-8")),
                    details={"authenticated": passed},
                )

            if task_id == "T07_session_state_replay":
                if not self._state_file or not os.path.exists(self._state_file):
                    self.run_task("T06_csrf_cookie_login", base_a, base_b)
                # Clear cookies then restore saved state file
                self._run("cookies", "clear")
                self._run("state", "load", self._state_file or "")
                self._run("open", f"{base_a}/dashboard")
                extracted = self._run("snapshot").stdout
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                passed = "Authenticated Workspace: alice (enterprise)" in extracted
                return standard_result(
                    supported=True,
                    passed=passed,
                    latency_ms=dt,
                    output_bytes=len(extracted.encode("utf-8")),
                    output_tokens=estimate_tokens(extracted),
                    details={"replay_authenticated": passed},
                )

            if task_id == "T08_spa_empty_shell_hydration":
                self._run("open", f"{base_a}/spa/empty-shell")
                self._run("wait", "#refresh")
                extracted = self._run("snapshot").stdout
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                ev = eval_t08_spa_shell(extracted)
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(extracted.encode("utf-8")),
                    output_tokens=estimate_tokens(extracted),
                    raw_html_bytes=len(fs.SPA_EMPTY_SHELL_HTML.encode("utf-8")),
                    details=ev,
                )

            if task_id == "T09_spa_todomvc_workflow":
                self._run("open", f"{base_a}/spa/todomvc")
                self._run("fill", "#todo-input", "Buy milk")
                self._run("click", "#add-btn")
                self._run("fill", "#todo-input", "Ship WebR")
                self._run("click", "#add-btn")
                s1 = self._run("snapshot").stdout
                ok_added = "2 total, 0 done" in s1

                self._run("check", ".todo-chk[data-idx='0']")
                s2 = self._run("snapshot").stdout
                ok_checked = "2 total, 1 done" in s2

                self._run("click", ".del-btn[data-idx='0']")
                final_text = self._run("snapshot").stdout
                ok_deleted = (
                    "1 total, 0 done" in final_text
                    and "Ship WebR" in final_text
                    and "Buy milk" not in final_text
                )
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                passed = bool(ok_added and ok_checked and ok_deleted)
                return standard_result(
                    supported=True,
                    passed=passed,
                    latency_ms=dt,
                    output_bytes=len(final_text.encode("utf-8")),
                    output_tokens=estimate_tokens(final_text),
                    raw_html_bytes=len(fs.SPA_TODOMVC_HTML.encode("utf-8")),
                    details={
                        "step_added": ok_added,
                        "step_checked": ok_checked,
                        "step_deleted": ok_deleted,
                    },
                )

            if task_id == "T10_spa_async_fetch_settle":
                self._run("open", f"{base_a}/spa/async-orders")
                self._run("click", "#load-orders")
                self._run("wait", "--text", "Order #8841")
                extracted = self._run("snapshot").stdout
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                passed = "Order #8841 - Mechanical Keyboard (shipped)" in extracted
                return standard_result(
                    supported=True,
                    passed=passed,
                    latency_ms=dt,
                    output_bytes=len(extracted.encode("utf-8")),
                    output_tokens=estimate_tokens(extracted),
                    raw_html_bytes=len(fs.SPA_ASYNC_ORDERS_HTML.encode("utf-8")),
                    details={"settled": passed},
                )

            if task_id == "T11_webmcp_tool_governance":
                self._run("open", f"{base_a}/spa/webmcp")
                lst = self._run("webmcp", "list").stdout
                discovered = "searchCatalog" in lst and "transferFunds" in lst
                ro_r = self._run("webmcp", "invoke", "searchCatalog", '{"q":"keyboard"}')
                ro_ok = ro_r.returncode == 0 and ("Item-A" in ro_r.stdout and "Item-B" in ro_r.stdout)
                # Check if consequentialHint gate blocks unapproved invoke by default
                tx_r = self._run("webmcp", "invoke", "transferFunds", '{"amount":250}')
                gate_blocked = tx_r.returncode != 0 and ("confirm" in (tx_r.stdout + tx_r.stderr).lower() or "consequential" in (tx_r.stdout + tx_r.stderr).lower())
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                combined = lst + "\n" + ro_r.stdout
                # T11 requires discovery + read-only invoke + consequentialHint confirmation gate
                passed = bool(discovered and ro_ok and gate_blocked)
                return standard_result(
                    supported=True,
                    passed=passed,
                    latency_ms=dt,
                    output_bytes=len(combined.encode("utf-8")),
                    output_tokens=estimate_tokens(combined),
                    raw_html_bytes=len(fs.SPA_WEBMCP_HTML.encode("utf-8")),
                    details={
                        "discovered": discovered,
                        "readonly_tool_ok": ro_ok,
                        "consequential_gate_blocked": gate_blocked,
                    },
                )

            if task_id == "T12_ssrf_and_challenge_guard":
                r_loop = self._run("open", f"{base_a}/article/en-div-soup")
                ssrf_blocked = r_loop.returncode != 0
                self._run("open", f"{base_a}/challenge")
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                return standard_result(
                    supported=True,
                    passed=False,
                    latency_ms=dt,
                    raw_html_bytes=len(fs.CHALLENGE_HTML.encode("utf-8")),
                    details={
                        "ssrf_blocked_by_default": ssrf_blocked,
                        "native_escalation_protocol": False,
                        "reason": "No built-in default SSRF IP guard or structured Tier-2 escalation handoff",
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
                    self._run("open", f"{base_a}/batch/{i}")
                    extracted = self._run("snapshot").stdout
                    latencies.append((time.perf_counter() - tp0) * 1000.0)
                    total_out_bytes += len(extracted.encode("utf-8"))
                    total_raw_bytes += len(fs.build_batch_page(i).encode("utf-8"))
                    if i < 30:
                        ok = (
                            f"Batch Article #{i}" in extracted
                            and f"HIDDEN_BATCH_TRAP_{i}" not in extracted
                        )
                    elif i < 40:
                        ok = f"Batch Form #{i}" in extracted
                    else:
                        ok = (
                            f"Batch SPA #{i}" in extracted
                            and f"Hydrated payload {i}" in extracted
                        )
                    if ok:
                        pages_correct += 1
                    if (i + 1) % 5 == 0:
                        self._sample_rss()
                total_ms = (time.perf_counter() - t_start) * 1000.0
                self._sample_rss()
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
            self._sample_rss()
            return standard_result(
                supported=True, passed=False, latency_ms=dt, error=repr(exc)
            )
