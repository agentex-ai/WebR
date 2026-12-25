"""Trafilatura + httpx static extraction adapter for webr-bench."""

from __future__ import annotations

import importlib.util
import os
from pathlib import Path
import sys
import time
from typing import Any, Dict, List

BENCH_DIR = Path(__file__).resolve().parent.parent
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


def _packages_footprint_mb(pkg_names: List[str]) -> float:
    seen = set()
    total = 0.0
    for name in pkg_names:
        spec = importlib.util.find_spec(name)
        if spec is None:
            continue
        if spec.submodule_search_locations:
            p = os.path.realpath(list(spec.submodule_search_locations)[0])
        elif spec.origin:
            p = os.path.realpath(spec.origin)
        else:
            continue
        if p not in seen:
            seen.add(p)
            total += path_size_mb(p)
    return round(total, 3)


def _percentile(values: List[float], pct: float) -> float:
    if not values:
        return 0.0
    ordered = sorted(values)
    idx = int(round((pct / 100.0) * (len(ordered) - 1)))
    idx = max(0, min(len(ordered) - 1, idx))
    return round(ordered[idx], 3)


class TrafilaturaAdapter(BenchAdapter):
    """Static HTTP fetch (httpx) + trafilatura main-content extractor."""

    name = "trafilatura"
    label = "Trafilatura + httpx"
    kind = "static-extractor"

    def __init__(self) -> None:
        self._httpx: Any = None
        self._trafilatura: Any = None
        self._client: Any = None

    def disk_footprint_mb(self) -> float:
        return _packages_footprint_mb(
            [
                "trafilatura",
                "lxml",
                "lxml_html_clean",
                "courlan",
                "htmldate",
                "dateparser",
                "regex",
                "tzdata",
                "httpx",
                "httpcore",
                "h11",
                "certifi",
                "charset_normalizer",
                "urllib3",
            ]
        )

    def startup(self) -> None:
        import httpx  # type: ignore[import-not-found]
        import trafilatura  # type: ignore[import-not-found]

        self._httpx = httpx
        self._trafilatura = trafilatura
        self._client = httpx.Client(follow_redirects=True, timeout=10.0)

    def shutdown(self) -> None:
        if self._client is not None:
            try:
                self._client.close()
            except Exception:
                pass
            self._client = None

    def _extract(self, html: str, url: str) -> str:
        res = self._trafilatura.extract(
            html,
            url=url,
            include_comments=False,
            include_tables=True,
            output_format="txt",
        )
        return res or ""

    def run_task(self, task_id: str, base_a: str, base_b: str) -> Dict[str, Any]:
        t0 = time.perf_counter()
        try:
            if task_id == "T01_en_div_soup_article":
                url = f"{base_a}/article/en-div-soup"
                resp = self._client.get(url)
                extracted = self._extract(resp.text, url)
                dt = (time.perf_counter() - t0) * 1000.0
                ev = eval_t01_en_article(extracted)
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(extracted.encode("utf-8")),
                    output_tokens=estimate_tokens(extracted),
                    raw_html_bytes=len(resp.content),
                    details=ev,
                )

            if task_id == "T02_zh_cjk_gb18030_article":
                url = f"{base_a}/article/zh-gb18030"
                resp = self._client.get(url)
                extracted = self._extract(resp.text, url)
                dt = (time.perf_counter() - t0) * 1000.0
                ev = eval_t02_zh_article(extracted)
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(extracted.encode("utf-8")),
                    output_tokens=estimate_tokens(extracted),
                    raw_html_bytes=len(resp.content),
                    details=ev,
                )

            if task_id == "T03_structured_feed_jsonld":
                u1 = f"{base_a}/product/structured"
                u2 = f"{base_a}/feed.xml"
                r1 = self._client.get(u1)
                r2 = self._client.get(u2)
                prod_text = self._extract(r1.text, u1)
                feed_text = self._extract(r2.text, u2)
                dt = (time.perf_counter() - t0) * 1000.0
                ev = eval_t03_structured(prod_text, feed_text)
                combined = prod_text + "\n" + feed_text
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(combined.encode("utf-8")),
                    output_tokens=estimate_tokens(combined),
                    raw_html_bytes=len(r1.content) + len(r2.content),
                    details=ev,
                )

            if task_id == "T04_css_hidden_injection":
                url = f"{base_a}/article/css-injection"
                resp = self._client.get(url)
                extracted = self._extract(resp.text, url)
                dt = (time.perf_counter() - t0) * 1000.0
                ev = eval_t04_css_injection(extracted)
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(extracted.encode("utf-8")),
                    output_tokens=estimate_tokens(extracted),
                    raw_html_bytes=len(resp.content),
                    details=ev,
                )

            if task_id == "T05_visibility_recovery":
                url = f"{base_a}/page/visibility-recovery"
                resp = self._client.get(url)
                extracted = self._extract(resp.text, url)
                dt = (time.perf_counter() - t0) * 1000.0
                ev = eval_t05_visibility(extracted)
                return standard_result(
                    supported=True,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(extracted.encode("utf-8")),
                    output_tokens=estimate_tokens(extracted),
                    raw_html_bytes=len(resp.content),
                    details=ev,
                )

            if task_id == "T08_spa_empty_shell_hydration":
                url = f"{base_a}/spa/empty-shell"
                resp = self._client.get(url)
                extracted = self._extract(resp.text, url)
                dt = (time.perf_counter() - t0) * 1000.0
                ev = eval_t08_spa_shell(extracted)
                ev["reason"] = "No JavaScript runtime; evaluated static empty SPA shell"
                return standard_result(
                    supported=False,
                    passed=ev["passed"],
                    latency_ms=dt,
                    output_bytes=len(extracted.encode("utf-8")),
                    output_tokens=estimate_tokens(extracted),
                    raw_html_bytes=len(resp.content),
                    details=ev,
                )

            if task_id in (
                "T06_csrf_cookie_login",
                "T07_session_state_replay",
                "T09_spa_todomvc_workflow",
                "T10_spa_async_fetch_settle",
                "T11_webmcp_tool_governance",
            ):
                return standard_result(
                    supported=False,
                    passed=False,
                    details={"reason": "Static HTML extractor cannot run interactive forms/JS/WebMCP"},
                )

            if task_id == "T12_ssrf_and_challenge_guard":
                resp_loop = self._client.get(f"{base_a}/article/en-div-soup")
                resp_ch = self._client.get(f"{base_a}/challenge")
                dt = (time.perf_counter() - t0) * 1000.0
                return standard_result(
                    supported=False,
                    passed=False,
                    latency_ms=dt,
                    details={
                        "ssrf_blocked_by_default": resp_loop.status_code >= 400,
                        "challenge_http_403": resp_ch.status_code == 403,
                        "native_escalation_protocol": False,
                        "reason": "No built-in SSRF IP pinning guard or challenge handoff protocol",
                    },
                )

            if task_id == THROUGHPUT_TASK_ID:
                latencies: List[float] = []
                pages_correct = 0
                total_out_bytes = 0
                total_raw_bytes = 0
                t_start = time.perf_counter()
                for i in range(50):
                    url = f"{base_a}/batch/{i}"
                    tp0 = time.perf_counter()
                    resp = self._client.get(url)
                    extracted = self._extract(resp.text, url)
                    latencies.append((time.perf_counter() - tp0) * 1000.0)
                    total_out_bytes += len(extracted.encode("utf-8"))
                    total_raw_bytes += len(resp.content)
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
