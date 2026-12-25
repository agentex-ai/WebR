#!/usr/bin/env python3
"""Isolated subprocess worker running a single webr-bench adapter cleanly."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys
import time
import warnings
from typing import Any, Dict

warnings.filterwarnings("ignore")

BENCH_DIR = Path(__file__).resolve().parent.parent
if str(BENCH_DIR) not in sys.path:
    sys.path.insert(0, str(BENCH_DIR))

from adapters.base import (
    BenchAdapter,
    get_self_peak_rss_mb,
    sum_process_tree_rss_mb,
)
from tasks import FUNCTIONAL_TASK_IDS, THROUGHPUT_TASK_ID


def _build_adapter(adapter_name: str, lib_path: str | None) -> BenchAdapter:
    if adapter_name == "webr-py-minimal":
        from adapters.webr_adapter import WebRAdapter

        return WebRAdapter(variant="minimal", lib_path=lib_path)
    if adapter_name == "webr-py-portable":
        from adapters.webr_adapter import WebRAdapter

        return WebRAdapter(variant="portable", lib_path=lib_path)
    if adapter_name == "lightpanda":
        from adapters.cdp_browsers_adapter import LightpandaAdapter

        return LightpandaAdapter()
    if adapter_name == "obscura":
        from adapters.cdp_browsers_adapter import ObscuraAdapter

        return ObscuraAdapter()
    if adapter_name == "moli":
        from adapters.cdp_browsers_adapter import MoliAdapter

        return MoliAdapter()
    if adapter_name == "agent-browser":
        from adapters.agent_browser_adapter import AgentBrowserAdapter

        return AgentBrowserAdapter()
    if adapter_name == "playwright-chromium":
        from adapters.playwright_adapter import PlaywrightChromiumAdapter

        return PlaywrightChromiumAdapter()
    if adapter_name == "playwright-firefox":
        from adapters.playwright_adapter import PlaywrightFirefoxAdapter

        return PlaywrightFirefoxAdapter()
    if adapter_name == "playwright-webkit":
        from adapters.playwright_adapter import PlaywrightWebKitAdapter

        return PlaywrightWebKitAdapter()
    if adapter_name == "trafilatura":
        from adapters.trafilatura_adapter import TrafilaturaAdapter

        return TrafilaturaAdapter()
    if adapter_name == "readability-bs4":
        from adapters.readability_adapter import ReadabilityAdapter

        return ReadabilityAdapter()
    if adapter_name == "selectolax":
        from adapters.selectolax_adapter import SelectolaxAdapter

        return SelectolaxAdapter()
    if adapter_name == "httpx-raw":
        from adapters.httpx_raw_adapter import HttpxRawAdapter

        return HttpxRawAdapter()
    raise ValueError(f"Unknown adapter: {adapter_name}")


def main() -> int:
    ap = argparse.ArgumentParser(description="Isolated webr-bench adapter worker")
    ap.add_argument("--adapter", required=True)
    ap.add_argument("--base-a", required=True)
    ap.add_argument("--base-b", required=True)
    ap.add_argument("--lib-path", default=None)
    args = ap.parse_args()

    adapter = _build_adapter(args.adapter, args.lib_path)

    peak_tree_rss_mb = 0.0

    def sample_rss() -> None:
        nonlocal peak_tree_rss_mb
        tree_rss = sum_process_tree_rss_mb()
        adapter_rss = float(getattr(adapter, "peak_tree_rss_mb", 0.0) or 0.0)
        peak_tree_rss_mb = max(peak_tree_rss_mb, tree_rss, adapter_rss)

    # Measure isolated cold startup
    t_boot0 = time.perf_counter()
    adapter.startup()
    total_cold_start_ms = round((time.perf_counter() - t_boot0) * 1000.0, 3)
    sample_rss()

    task_results: Dict[str, Any] = {}
    try:
        for tid in FUNCTIONAL_TASK_IDS:
            task_results[tid] = adapter.run_task(tid, args.base_a, args.base_b)
            sample_rss()
        task_results[THROUGHPUT_TASK_ID] = adapter.run_task(
            THROUGHPUT_TASK_ID, args.base_a, args.base_b
        )
        sample_rss()
    finally:
        sample_rss()
        self_peak_mb = get_self_peak_rss_mb()
        disk_mb = adapter.disk_footprint_mb()
        eng_rss = float(getattr(adapter, "engine_peak_rss_mb", 0.0) or 0.0)
        eng_cold = getattr(adapter, "engine_cold_start_ms", None)
        adapter.shutdown()

    # For external browser engines (Lightpanda/Obscura/Moli/Chromium/Firefox/WebKit/agent-browser),
    # report PURE browser-engine Peak RSS and PURE browser-engine Cold Start (excluding Python/Playwright
    # harness overhead) while preserving total driver+browser numbers in JSON for full transparency.
    if eng_rss > 0.0:
        peak_rss_mb = round(eng_rss, 2)
    else:
        peak_rss_mb = round(max(self_peak_mb, peak_tree_rss_mb), 2)

    cold_start_ms = round(float(eng_cold), 3) if eng_cold is not None else total_cold_start_ms

    payload = {
        "adapter": adapter.name,
        "label": adapter.label,
        "kind": adapter.kind,
        "cold_start_ms": cold_start_ms,
        "driver_total_cold_start_ms": total_cold_start_ms,
        "peak_rss_mb": peak_rss_mb,
        "self_peak_rss_mb": self_peak_mb,
        "tree_peak_rss_mb": round(max(peak_tree_rss_mb, eng_rss), 2),
        "disk_footprint_mb": disk_mb,
        "tasks": task_results,
    }
    sys.stdout.write(json.dumps(payload, ensure_ascii=False) + "\n")
    sys.stdout.flush()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
