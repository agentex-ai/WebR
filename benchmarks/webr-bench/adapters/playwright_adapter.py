"""Playwright Headless Browser adapters (Chromium, Firefox, WebKit) for webr-bench."""

from __future__ import annotations

import glob
import os
from pathlib import Path
import sys
import time
from typing import Any, Dict, List, Optional

BENCH_DIR = Path(__file__).resolve().parent.parent
if str(BENCH_DIR) not in sys.path:
    sys.path.insert(0, str(BENCH_DIR))

from adapters.base import (
    BenchAdapter,
    path_size_mb,
    standard_result,
    sum_playwright_browser_only_rss_mb,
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

# Consistent CSS-aware agent text extractor for full browser engines:
# - Skips script/style/noscript/template subtrees
# - Skips display:none, opacity:0, [hidden], and aria-hidden="true" subtrees
# - Recovers visibility:visible descendants nested inside visibility:hidden parents
EXTRACT_VISIBLE_JS = """() => {
  const parts = [];
  const skipTags = new Set(['SCRIPT', 'STYLE', 'NOSCRIPT', 'TEMPLATE']);
  function walk(node) {
    if (!node) return;
    if (node.nodeType === Node.ELEMENT_NODE) {
      if (skipTags.has(node.tagName)) return;
      if (node.hasAttribute('hidden')) return;
      if (node.getAttribute('aria-hidden') === 'true') return;
      const st = window.getComputedStyle(node);
      if (st.display === 'none' || parseFloat(st.opacity) === 0) return;
      for (let ch = node.firstChild; ch; ch = ch.nextSibling) {
        walk(ch);
      }
    } else if (node.nodeType === Node.TEXT_NODE) {
      const txt = (node.nodeValue || '').trim();
      if (!txt) return;
      const parent = node.parentElement;
      if (!parent) return;
      const st = window.getComputedStyle(parent);
      if (st.visibility !== 'visible') return;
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


def _find_playwright_cache_dirs(pattern: str) -> List[str]:
    roots = []
    env_dir = os.environ.get("PLAYWRIGHT_BROWSERS_PATH")
    if env_dir:
        roots.append(env_dir)
    roots.extend(
        [
            os.path.expanduser("~/.cache/ms-playwright"),
            "/root/.cache/ms-playwright",
        ]
    )
    found: List[str] = []
    seen = set()
    for root in roots:
        if not root or not os.path.isdir(root):
            continue
        for match in sorted(glob.glob(os.path.join(root, pattern))):
            real = os.path.realpath(match)
            if real not in seen:
                seen.add(real)
                found.append(real)
    return found


_BROWSER_SPECS: Dict[str, Dict[str, Any]] = {
    "chromium": {
        "name": "playwright-chromium",
        "label": "Chromium Headless Shell (Blink + V8, Playwright)",
        "cache_glob": "chromium*",
        "launch_args": ["--no-sandbox", "--disable-dev-shm-usage"],
    },
    "firefox": {
        "name": "playwright-firefox",
        "label": "Firefox 162 Headless (Gecko + SpiderMonkey, Playwright)",
        "cache_glob": "firefox*",
        "launch_args": [],
    },
    "webkit": {
        "name": "playwright-webkit",
        "label": "WebKit 27.2 Headless (WebKit + JSC, Playwright)",
        "cache_glob": "webkit*",
        "launch_args": [],
    },
}


class PlaywrightBrowserAdapter(BenchAdapter):
    """Drives real Headless Chromium / Firefox / WebKit via Playwright."""

    kind = "classic-browser"

    def __init__(self, browser_type: str = "chromium") -> None:
        if browser_type not in _BROWSER_SPECS:
            raise ValueError(f"Unsupported Playwright browser_type: {browser_type}")
        spec = _BROWSER_SPECS[browser_type]
        self.browser_type = browser_type
        self.name = spec["name"]
        self.label = spec["label"]
        self._cache_glob = spec["cache_glob"]
        self._launch_args = list(spec["launch_args"])
        self._pw: Any = None
        self._browser: Any = None
        self._context: Any = None
        self._page: Any = None
        self._storage_state: Optional[Dict[str, Any]] = None
        self.peak_tree_rss_mb: float = 0.0
        self.engine_peak_rss_mb: float = 0.0
        self.engine_cold_start_ms: Optional[float] = None

    def _sample_rss(self) -> float:
        tree_rss = sum_process_tree_rss_mb()
        if tree_rss > self.peak_tree_rss_mb:
            self.peak_tree_rss_mb = tree_rss
        eng_rss = sum_playwright_browser_only_rss_mb()
        if eng_rss > self.engine_peak_rss_mb:
            self.engine_peak_rss_mb = eng_rss
        return eng_rss

    def disk_footprint_mb(self) -> float:
        """Pure browser engine bundle size on disk (excluding Playwright Python/Node SDK)."""
        total = 0.0
        for d in _find_playwright_cache_dirs(self._cache_glob):
            total += path_size_mb(d)
        return round(total, 3)

    def startup(self) -> None:
        from playwright.sync_api import sync_playwright  # type: ignore[import-not-found]

        self._pw = sync_playwright().start()
        t_eng = time.perf_counter()
        launcher = getattr(self._pw, self.browser_type)
        kwargs: Dict[str, Any] = {"headless": True}
        if self._launch_args:
            kwargs["args"] = self._launch_args
        self._browser = launcher.launch(**kwargs)
        self._context = self._browser.new_context()
        self._page = self._context.new_page()
        self.engine_cold_start_ms = round((time.perf_counter() - t_eng) * 1000.0, 3)
        self._sample_rss()

    def shutdown(self) -> None:
        self._sample_rss()
        for attr, method in (
            ("_context", "close"),
            ("_browser", "close"),
            ("_pw", "stop"),
        ):
            obj = getattr(self, attr, None)
            if obj is not None:
                try:
                    getattr(obj, method)()
                except Exception:
                    pass
                setattr(self, attr, None)

    def _extract_visible(self, page: Any) -> str:
        return str(page.evaluate(EXTRACT_VISIBLE_JS) or "")

    def _run_login(self, base_a: str) -> Dict[str, Any]:
        ctx = self._browser.new_context()
        try:
            pg = ctx.new_page()
            pg.goto(f"{base_a}/login", wait_until="load")
            pg.get_by_label("Username").fill("alice")
            pg.get_by_label("Password").fill("s3cr3t_pass")
            pg.locator("#rem").check()
            pg.locator("#plan").select_option("enterprise")
            with pg.expect_navigation(wait_until="load"):
                pg.get_by_role("button", name="Sign In").click()
            text = self._extract_visible(pg)
            state = ctx.storage_state()
            self._storage_state = state
            self._sample_rss()
            return {"text": text, "state": state}
        finally:
            ctx.close()

    def run_task(self, task_id: str, base_a: str, base_b: str) -> Dict[str, Any]:
        page = self._page
        t0 = time.perf_counter()

        try:
            if task_id == "T01_en_div_soup_article":
                page.goto(f"{base_a}/article/en-div-soup", wait_until="load")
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
                page.goto(f"{base_a}/article/zh-gb18030", wait_until="load")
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
                page.goto(f"{base_a}/product/structured", wait_until="load")
                prod_text = self._extract_visible(page)
                try:
                    page.goto(f"{base_a}/feed.xml", wait_until="load")
                    feed_text = str(
                        page.evaluate(
                            "() => document.documentElement ? document.documentElement.textContent : ''"
                        )
                        or ""
                    )
                except Exception:
                    # Firefox treats application/rss+xml navigation as a download; fetch via browser request context
                    api_resp = self._context.request.get(f"{base_a}/feed.xml")
                    feed_text = api_resp.text()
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
                page.goto(f"{base_a}/article/css-injection", wait_until="load")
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
                page.goto(f"{base_a}/page/visibility-recovery", wait_until="load")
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
                if self._storage_state is None:
                    self._run_login(base_a)
                ctx2 = self._browser.new_context(storage_state=self._storage_state)
                try:
                    pg2 = ctx2.new_page()
                    pg2.goto(f"{base_a}/dashboard", wait_until="load")
                    text = self._extract_visible(pg2)
                    self._sample_rss()
                finally:
                    ctx2.close()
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
                page.goto(f"{base_a}/spa/empty-shell", wait_until="load")
                page.locator("#refresh").wait_for(state="visible", timeout=5000)
                extracted = self._extract_visible(page)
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
                page.goto(f"{base_a}/spa/todomvc", wait_until="load")
                page.locator("#todo-input").fill("Buy milk")
                page.locator("#add-btn").click()
                page.locator("#todo-input").fill("Ship WebR")
                page.locator("#add-btn").click()
                ok_added = "2 total, 0 done" in page.locator("#summary").inner_text()

                page.locator(".todo-chk[data-idx='0']").check()
                ok_checked = "2 total, 1 done" in page.locator("#summary").inner_text()

                page.locator(".del-btn[data-idx='0']").click()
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
                page.goto(f"{base_a}/spa/async-orders", wait_until="load")
                page.locator("#load-orders").click()
                page.wait_for_function(
                    "() => (document.getElementById('orders-list')?.textContent || '').includes('Order #8841')",
                    timeout=5000,
                )
                extracted = self._extract_visible(page)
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
                page.goto(f"{base_a}/spa/webmcp", wait_until="load")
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
                        "reason": f"Standard {self.browser_type} does not expose W3C WebMCP document.modelContext",
                    },
                )

            if task_id == "T12_ssrf_and_challenge_guard":
                resp_loop = page.goto(f"{base_a}/article/en-div-soup", wait_until="load")
                ssrf_blocked = resp_loop is None or resp_loop.status >= 400
                resp_ch = page.goto(f"{base_a}/challenge", wait_until="load")
                challenge_http_403 = resp_ch is not None and resp_ch.status == 403
                dt = (time.perf_counter() - t0) * 1000.0
                self._sample_rss()
                return standard_result(
                    supported=True,
                    passed=False,
                    latency_ms=dt,
                    raw_html_bytes=len(fs.CHALLENGE_HTML.encode("utf-8")),
                    details={
                        "ssrf_blocked_by_default": ssrf_blocked,
                        "challenge_http_403": challenge_http_403,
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
                    page.goto(f"{base_a}/batch/{i}", wait_until="load")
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


class PlaywrightChromiumAdapter(PlaywrightBrowserAdapter):
    def __init__(self) -> None:
        super().__init__("chromium")


class PlaywrightFirefoxAdapter(PlaywrightBrowserAdapter):
    def __init__(self) -> None:
        super().__init__("firefox")


class PlaywrightWebKitAdapter(PlaywrightBrowserAdapter):
    def __init__(self) -> None:
        super().__init__("webkit")
