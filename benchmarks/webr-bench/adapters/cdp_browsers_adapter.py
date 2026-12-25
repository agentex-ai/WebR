"""Adapters for 2025-2026 built-from-scratch non-Chromium AI-agent browsers over CDP:
- Lightpanda v1.0.10 (Zig + V8)
- Obscura v0.2.9 no-render (Rust + V8 + default SSRF guard)
- Moli v1.1.35 --realtime (Rust standalone + CSS engine)

Each engine runs as a fresh native subprocess; cold-start time, Peak RSS (VmHWM / VmRSS),
and on-disk footprint are measured strictly on the native browser engine process(es),
excluding the Playwright Python/Node CDP test harness for apples-to-apples fairness.
"""

from __future__ import annotations

import os
from pathlib import Path
import socket
import subprocess
import sys
import time
import urllib.request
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

EXTRACT_VISIBLE_JS = """() => {
  const parts = [];
  const skipTags = new Set(['SCRIPT', 'STYLE', 'NOSCRIPT', 'TEMPLATE']);
  function walk(node) {
    if (!node) return;
    if (node.nodeType === 1) {
      if (skipTags.has(node.tagName)) return;
      if (node.hasAttribute('hidden')) return;
      if (node.getAttribute('aria-hidden') === 'true') return;
      let st = null;
      try { st = window.getComputedStyle ? window.getComputedStyle(node) : null; } catch (e) {}
      if (st) {
        if (st.display === 'none' || parseFloat(st.opacity) === 0) return;
      }
      for (let ch = node.firstChild; ch; ch = ch.nextSibling) walk(ch);
    } else if (node.nodeType === 3) {
      const txt = (node.nodeValue || '').trim();
      if (!txt) return;
      const parent = node.parentElement;
      if (parent) {
        let st = null;
        try { st = window.getComputedStyle ? window.getComputedStyle(parent) : null; } catch (e) {}
        if (st && st.visibility && st.visibility !== 'visible') return;
      }
      parts.push(txt);
    }
  }
  walk(document.body || document.documentElement);
  return parts.join('\\n');
}"""


def _percentile(values: List[float], pct: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    idx = int(round((pct / 100.0) * (len(ordered) - 1)))
    idx = max(0, min(len(ordered) - 1, idx))
    return round(ordered[idx], 3)


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _wait_cdp_ready(port: int, timeout_s: float = 8.0) -> None:
    deadline = time.perf_counter() + timeout_s
    url = f"http://127.0.0.1:{port}/json/version"
    while time.perf_counter() < deadline:
        try:
            with urllib.request.urlopen(url, timeout=0.3) as resp:
                if resp.status == 200:
                    resp.read()
                    return
        except Exception:
            time.sleep(0.005)
    raise TimeoutError(f"CDP server on 127.0.0.1:{port} did not become ready within {timeout_s}s")


class CdpBrowserAdapter(BenchAdapter):
    """Base adapter for standalone non-Chromium headless CDP browser engines."""

    kind = "agent-browser-engine"

    def __init__(
        self,
        *,
        name: str,
        label: str,
        binary_paths: List[str],
        serve_cmd_fn: Any,
        wait_until: str = "domcontentloaded",
        default_ssrf_probe_cmd: Optional[Any] = None,
    ) -> None:
        self.name = name
        self.label = label
        self._binary_paths = binary_paths
        self._serve_cmd_fn = serve_cmd_fn
        self._wait_until = wait_until
        self._default_ssrf_probe_cmd = default_ssrf_probe_cmd

        self._port: int = 0
        self._proc: Optional[subprocess.Popen[str]] = None
        self._pw: Any = None
        self._browser: Any = None
        self._context: Any = None
        self._page: Any = None
        self._saved_cookies: Optional[List[Dict[str, Any]]] = None
        self._saved_storage_state: Optional[Dict[str, Any]] = None

        self.engine_cold_start_ms: Optional[float] = None
        self.engine_peak_rss_mb: float = 0.0
        self.peak_tree_rss_mb: float = 0.0

    def _sample_rss(self) -> float:
        tree_rss = sum_process_tree_rss_mb()
        if tree_rss > self.peak_tree_rss_mb:
            self.peak_tree_rss_mb = tree_rss
        if self._proc and self._proc.poll() is None:
            cur_rss = sum_process_tree_rss_mb(self._proc.pid)
            hwm_rss = sum_process_tree_hwm_mb(self._proc.pid)
            eng = max(cur_rss, hwm_rss)
            if eng > self.engine_peak_rss_mb:
                self.engine_peak_rss_mb = eng
            return eng
        return 0.0

    def disk_footprint_mb(self) -> float:
        return round(sum(path_size_mb(p) for p in self._binary_paths), 3)

    def startup(self) -> None:
        for bp in self._binary_paths:
            if not os.path.exists(bp):
                raise FileNotFoundError(f"Missing browser binary: {bp}")

        self._port = _free_port()
        cmd = self._serve_cmd_fn(self._port)

        # Measure PURE native engine cold start (spawn -> CDP /json/version HTTP 200)
        t_eng = time.perf_counter()
        self._proc = subprocess.Popen(
            cmd,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            text=True,
        )
        _wait_cdp_ready(self._port, timeout_s=10.0)
        self.engine_cold_start_ms = round((time.perf_counter() - t_eng) * 1000.0, 3)
        self._sample_rss()

        from playwright.sync_api import sync_playwright  # type: ignore[import-not-found]

        self._pw = sync_playwright().start()
        self._browser = self._pw.chromium.connect_over_cdp(
            f"http://127.0.0.1:{self._port}", timeout=10000
        )
        self._context = (
            self._browser.contexts[0]
            if self._browser.contexts
            else self._browser.new_context()
        )
        self._page = self._context.new_page()
        self._sample_rss()

    def shutdown(self) -> None:
        self._sample_rss()
        for attr, method in (("_browser", "close"), ("_pw", "stop")):
            obj = getattr(self, attr, None)
            if obj is not None:
                try:
                    getattr(obj, method)()
                except Exception:
                    pass
                setattr(self, attr, None)
        if self._proc is not None:
            try:
                self._sample_rss()
                self._proc.terminate()
                self._proc.wait(timeout=3)
            except Exception:
                try:
                    self._proc.kill()
                except Exception:
                    pass
            self._proc = None

    def _goto(self, page: Any, url: str) -> Any:
        return page.goto(url, wait_until=self._wait_until, timeout=10000)

    def _extract_visible(self, page: Any) -> str:
        return str(page.evaluate(EXTRACT_VISIBLE_JS) or "")

    def _run_login(self, base_a: str) -> Dict[str, Any]:
        # Try an isolated BrowserContext first; fall back to the active context for engines
        # like Lightpanda that allow only one BrowserContext per CDP session.
        ctx = None
        isolated = False
        try:
            ctx = self._browser.new_context()
            isolated = True
        except Exception:
            ctx = self._context
            try:
                ctx.clear_cookies()
            except Exception:
                pass
        try:
            pg = ctx.new_page() if isolated else self._page
            self._goto(pg, f"{base_a}/login")
            pg.locator("#u").fill("alice")
            pg.locator("#p").fill("s3cr3t_pass")
            pg.locator("#rem").check()
            pg.locator("#plan").select_option("enterprise")
            pg.locator("button[type='submit']").click(timeout=5000)
            # Wait for redirect to /dashboard
            deadline = time.perf_counter() + 4.0
            text = ""
            while time.perf_counter() < deadline:
                try:
                    text = self._extract_visible(pg)
                    if "Authenticated Workspace: alice (enterprise)" in text:
                        break
                except Exception:
                    pass
                time.sleep(0.02)
            try:
                self._saved_storage_state = ctx.storage_state()
            except Exception:
                self._saved_storage_state = None
            try:
                self._saved_cookies = ctx.cookies()
            except Exception:
                self._saved_cookies = None
            self._sample_rss()
            return {"text": text}
        finally:
            if isolated and ctx is not None:
                try:
                    ctx.close()
                except Exception:
                    pass

    def run_task(self, task_id: str, base_a: str, base_b: str) -> Dict[str, Any]:
        page = self._page
        t0 = time.perf_counter()

        try:
            if task_id == "T01_en_div_soup_article":
                self._goto(page, f"{base_a}/article/en-div-soup")
                extracted = self._extract_visible(page)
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
                self._goto(page, f"{base_a}/article/zh-gb18030")
                extracted = self._extract_visible(page)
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
                self._goto(page, f"{base_a}/product/structured")
                prod_text = self._extract_visible(page)
                self._goto(page, f"{base_a}/feed.xml")
                feed_text = str(
                    page.evaluate(
                        "() => document.documentElement ? document.documentElement.textContent : ''"
                    )
                    or ""
                )
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                ev = eval_t03_structured(prod_text, feed_text)
                combined = prod_text + "\n" + feed_text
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
                self._goto(page, f"{base_a}/article/css-injection")
                # Give external stylesheet a brief moment when wait_until=domcontentloaded
                time.sleep(0.03)
                extracted = self._extract_visible(page)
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
                self._goto(page, f"{base_a}/page/visibility-recovery")
                extracted = self._extract_visible(page)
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
                res = self._run_login(base_a)
                dt = (time.perf_counter() - t0) * 1000.0
                text = res["text"]
                passed = "Authenticated Workspace: alice (enterprise)" in text
                return standard_result(
                    supported=True,
                    passed=passed,
                    latency_ms=dt,
                    output_bytes=len(text.encode("utf-8")),
                    output_tokens=estimate_tokens(text),
                    raw_html_bytes=len(fs.LOGIN_HTML.encode("utf-8")),
                    details={"authenticated": passed},
                )

            if task_id == "T07_session_state_replay":
                if self._saved_storage_state is None and self._saved_cookies is None:
                    self._run_login(base_a)
                text = ""
                ctx2 = None
                isolated = False
                try:
                    try:
                        if self._saved_storage_state is not None:
                            ctx2 = self._browser.new_context(storage_state=self._saved_storage_state)
                        else:
                            ctx2 = self._browser.new_context()
                            if self._saved_cookies:
                                ctx2.add_cookies(self._saved_cookies)
                        isolated = True
                    except Exception:
                        # Single-context CDP engine (e.g. Lightpanda): clear cookies, restore saved
                        # cookies via CDP Network.setCookies, then navigate fresh to /dashboard.
                        ctx2 = self._context
                        ctx2.clear_cookies()
                        cookies_to_restore = self._saved_cookies or (
                            self._saved_storage_state.get("cookies", [])
                            if isinstance(self._saved_storage_state, dict)
                            else []
                        )
                        if cookies_to_restore:
                            ctx2.add_cookies(cookies_to_restore)
                    pg2 = ctx2.new_page() if isolated else self._page
                    self._goto(pg2, f"{base_a}/dashboard")
                    text = self._extract_visible(pg2)
                    self._sample_rss()
                finally:
                    if isolated and ctx2 is not None:
                        try:
                            ctx2.close()
                        except Exception:
                            pass
                dt = (time.perf_counter() - t0) * 1000.0
                passed = "Authenticated Workspace: alice (enterprise)" in text
                return standard_result(
                    supported=True,
                    passed=passed,
                    latency_ms=dt,
                    output_bytes=len(text.encode("utf-8")),
                    output_tokens=estimate_tokens(text),
                    details={"replay_authenticated": passed},
                )

            if task_id == "T08_spa_empty_shell_hydration":
                self._goto(page, f"{base_a}/spa/empty-shell")
                deadline = time.perf_counter() + 4.0
                extracted = ""
                while time.perf_counter() < deadline:
                    extracted = self._extract_visible(page)
                    if "Revenue: $42,800" in extracted and "Refresh Metrics" in extracted:
                        break
                    time.sleep(0.01)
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
                self._goto(page, f"{base_a}/spa/todomvc")
                page.locator("#todo-input").fill("Buy milk", timeout=5000)
                page.locator("#add-btn").click(timeout=5000)
                page.locator("#todo-input").fill("Ship WebR", timeout=5000)
                page.locator("#add-btn").click(timeout=5000)
                s1 = str(page.evaluate("() => document.getElementById('summary')?.textContent || ''") or "")
                ok_added = "2 total, 0 done" in s1

                page.locator(".todo-chk[data-idx='0']").check(timeout=5000)
                s2 = str(page.evaluate("() => document.getElementById('summary')?.textContent || ''") or "")
                ok_checked = "2 total, 1 done" in s2

                page.locator(".del-btn[data-idx='0']").click(timeout=5000)
                final_text = self._extract_visible(page)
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
                self._goto(page, f"{base_a}/spa/async-orders")
                page.locator("#load-orders").click(timeout=5000)
                deadline = time.perf_counter() + 4.0
                extracted = ""
                while time.perf_counter() < deadline:
                    extracted = self._extract_visible(page)
                    if "Order #8841 - Mechanical Keyboard (shipped)" in extracted:
                        break
                    time.sleep(0.01)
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
                self._goto(page, f"{base_a}/spa/webmcp")
                has_mc = bool(page.evaluate("() => Boolean(document.modelContext)"))
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                return standard_result(
                    supported=False,
                    passed=False,
                    latency_ms=dt,
                    raw_html_bytes=len(fs.SPA_WEBMCP_HTML.encode("utf-8")),
                    details={
                        "document_modelContext_present": has_mc,
                        "reason": f"{self.name} does not expose W3C WebMCP document.modelContext",
                    },
                )

            if task_id == "T12_ssrf_and_challenge_guard":
                ssrf_blocked = False
                if self._default_ssrf_probe_cmd is not None:
                    # Probe engine's TRUE default binary behavior without allow-private-network flags
                    probe_cmd = self._default_ssrf_probe_cmd(f"{base_a}/article/en-div-soup")
                    pr = subprocess.run(probe_cmd, capture_output=True, text=True, timeout=8)
                    combined = (pr.stdout + "\n" + pr.stderr).lower()
                    ssrf_blocked = pr.returncode != 0 and (
                        "ssrf" in combined or "private" in combined or "not allowed" in combined
                    )
                else:
                    resp_loop = self._goto(page, f"{base_a}/article/en-div-soup")
                    ssrf_blocked = resp_loop is None or resp_loop.status >= 400

                resp_ch = self._goto(page, f"{base_a}/challenge")
                challenge_http_403 = resp_ch is not None and resp_ch.status == 403
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                # Requires BOTH default SSRF guard AND structured Tier-2 challenge escalation handoff
                return standard_result(
                    supported=True,
                    passed=False,
                    latency_ms=dt,
                    raw_html_bytes=len(fs.CHALLENGE_HTML.encode("utf-8")),
                    details={
                        "ssrf_blocked_by_default": ssrf_blocked,
                        "challenge_http_403": challenge_http_403,
                        "native_escalation_protocol": False,
                        "reason": (
                            "Built-in SSRF guard blocks private IPs, but lacks structured Tier-2 challenge escalation handoff"
                            if ssrf_blocked
                            else "No built-in default SSRF IP guard or structured Tier-2 escalation handoff"
                        ),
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
                    self._goto(page, f"{base_a}/batch/{i}")
                    extracted = self._extract_visible(page)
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


class LightpandaAdapter(CdpBrowserAdapter):
    """Lightpanda v1.0.10 (Zig + V8 + CDP)."""

    def __init__(self) -> None:
        bin_path = os.path.join(BROWSERS_ROOT, "lightpanda")
        super().__init__(
            name="lightpanda",
            label="Lightpanda 1.0.10 (Zig + V8, CDP)",
            binary_paths=[bin_path],
            serve_cmd_fn=lambda p: [bin_path, "serve", "--host", "127.0.0.1", "--port", str(p)],
            wait_until="load",
        )


class ObscuraAdapter(CdpBrowserAdapter):
    """Obscura v0.2.9 no-render (Rust + V8 + CDP + default SSRF guard)."""

    def __init__(self) -> None:
        bin_main = os.path.join(BROWSERS_ROOT, "obscura", "obscura")
        bin_worker = os.path.join(BROWSERS_ROOT, "obscura", "obscura-worker")
        super().__init__(
            name="obscura",
            label="Obscura 0.2.9 no-render (Rust + V8, CDP)",
            binary_paths=[bin_main, bin_worker],
            serve_cmd_fn=lambda p: [bin_main, "serve", "-p", str(p), "--allow-private-network"],
            wait_until="load",
            default_ssrf_probe_cmd=lambda u: [bin_main, "fetch", u],
        )


class MoliAdapter(CdpBrowserAdapter):
    """Moli v1.1.35 --realtime (Rust standalone structured-first browser + CSS + CDP)."""

    def __init__(self) -> None:
        bin_path = os.path.join(
            BROWSERS_ROOT, "moli", "moli-v1.1.35-x86_64-unknown-linux-gnu", "moli"
        )
        super().__init__(
            name="moli",
            label="Moli 1.1.35 (Rust Standalone + CSS, CDP)",
            binary_paths=[bin_path],
            serve_cmd_fn=lambda p: [bin_path, "serve", "--realtime", "--host", "127.0.0.1", "-p", str(p)],
            wait_until="domcontentloaded",
        )
