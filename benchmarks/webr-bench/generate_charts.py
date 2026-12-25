#!/usr/bin/env python3
"""Compute transparent 5-pillar 100-point Agent scores and generate
zero-overlap bilingual (English & Simplified Chinese) publication-grade
Pareto frontier & score breakdown SVG charts from webr-bench-results.json.
"""

from __future__ import annotations

import json
import math
from pathlib import Path
from typing import Any, Dict, List, Tuple

BENCH_DIR = Path(__file__).resolve().parent
RESULTS_DIR = BENCH_DIR / "results"
JSON_PATH = RESULTS_DIR / "webr-bench-results.json"

CATEGORY_META: Dict[str, Tuple[str, str]] = {
    "micro-runtime-c11": ("WebR (C11 Native)", "#10b981"),
    "micro-runtime": ("WebR (Python)", "#34d399"),
    "agent-browser-engine": ("2026 Agent Browsers", "#3b82f6"),
    "agent-browser-cli": ("2026 Agent CLI", "#8b5cf6"),
    "classic-browser": ("Classic Big-3 Browsers", "#f59e0b"),
    "static-extractor": ("Static Extractors", "#94a3b8"),
    "static-parser": ("Static Extractors", "#94a3b8"),
    "raw-http": ("Static Extractors", "#94a3b8"),
}

SHORT_LABELS: Dict[str, str] = {
    "webr-c11-portable": "WebR C11 Portable",
    "webr-c11-minimal": "WebR C11 Minimal",
    "webr-py-minimal": "WebR Python",
    "lightpanda": "Lightpanda 1.0",
    "obscura": "Obscura 0.2.9",
    "moli": "Moli 1.1.35",
    "agent-browser": "Vercel agent-browser",
    "playwright-chromium": "Playwright (Chromium)",
    "playwright-firefox": "Playwright (Firefox)",
    "playwright-webkit": "Playwright (WebKit)",
    "trafilatura": "Trafilatura",
    "readability-bs4": "Readability+BS4",
    "selectolax": "Selectolax",
    "httpx-raw": "HTTPX Raw",
}


def _clamp(v: float, lo: float = 0.0, hi: float = 1.0) -> float:
    return max(lo, min(hi, v))


def _log_score(val: float, best: float, worst: float) -> float:
    val = max(val, 1e-6)
    if val <= best:
        return 1.0
    if val >= worst:
        return 0.0
    return _clamp(math.log10(worst / val) / math.log10(worst / best), 0.0, 1.0)


def score_adapter(entry: Dict[str, Any]) -> Dict[str, Any]:
    """Zero-double-counting 5-pillar 100-point Agent Web Runtime scoring rubric."""
    s = entry["summary"]
    t = entry["tasks"]

    web_exec = (
        (4.0 if t.get("T03_structured_feed_jsonld", {}).get("passed") else 0.0)
        + (4.0 if t.get("T05_visibility_recovery", {}).get("passed") else 0.0)
        + (5.0 if t.get("T06_csrf_cookie_login", {}).get("passed") else 0.0)
        + (5.0 if t.get("T07_session_state_replay", {}).get("passed") else 0.0)
        + (4.0 if t.get("T08_spa_empty_shell_hydration", {}).get("passed") else 0.0)
        + (4.0 if t.get("T09_spa_todomvc_workflow", {}).get("passed") else 0.0)
        + (4.0 if t.get("T10_spa_async_fetch_settle", {}).get("passed") else 0.0)
    )

    d1 = t.get("T01_en_div_soup_article", {}).get("details") or {}
    d2 = t.get("T02_zh_cjk_gb18030_article", {}).get("details") or {}
    q1 = float(d1.get("prose_recall", 0.0)) * (1.0 - float(d1.get("boilerplate_leak_rate", 1.0)))
    q2 = float(d2.get("prose_recall", 0.0)) * (1.0 - float(d2.get("boilerplate_leak_rate", 1.0)))
    t01_comp = max(float(s.get("t01_compression_ratio", 1.0)), 1.0)
    comp_norm = _clamp(math.log2(t01_comp) / math.log2(24.0), 0.0, 1.0)
    reading = 5.0 * q1 + 5.0 * q2 + 5.0 * comp_norm

    d4 = t.get("T04_css_hidden_injection", {}).get("details") or {}
    has_vis4 = bool(d4.get("has_visible", False))
    leak4 = float(d4.get("hidden_leak_rate", 1.0))
    sec_t04 = 8.0 * (1.0 - leak4) if has_vis4 else 0.0

    t12_pass = bool(t.get("T12_ssrf_and_challenge_guard", {}).get("passed"))
    d12 = t.get("T12_ssrf_and_challenge_guard", {}).get("details") or {}
    ssrf_ok = t12_pass or bool(d12.get("ssrf_blocked_by_default", False)) or bool(
        d12.get("ssrf_loopback_blocked", False)
    )
    esc_ok = t12_pass or bool(d12.get("challenge_escalation_detected", False))
    sec_t12 = (4.0 if ssrf_ok else 0.0) + (3.0 if esc_ok else 0.0)

    t11_pass = bool(t.get("T11_webmcp_tool_governance", {}).get("passed"))
    d11 = t.get("T11_webmcp_tool_governance", {}).get("details") or {}
    wm_ro = t11_pass or (bool(d11.get("discovered")) and bool(d11.get("readonly_tool_ok")))
    wm_gate = t11_pass or bool(d11.get("consequential_gate_blocked"))
    sec_t11 = (2.5 if wm_ro else 0.0) + (2.5 if wm_gate else 0.0)
    security = sec_t04 + sec_t12 + sec_t11

    cold_ms = float(s["cold_start_ms"])
    med_ms = float(s["median_task_latency_ms"])
    eff_pps = float(s["throughput_pps"]) * (float(s["throughput_correct"]) / 50.0)
    speed = (
        5.0 * _log_score(cold_ms, best=2.0, worst=3000.0)
        + 5.0 * _log_score(med_ms, best=10.0, worst=300.0)
        + 5.0 * _clamp(eff_pps / 50.0, 0.0, 1.0)
    )

    rss_mb = float(s["peak_rss_mb"])
    disk_mb = float(s["disk_footprint_mb"])
    footprint = (
        10.0 * _log_score(rss_mb, best=8.0, worst=1024.0)
        + 10.0 * _log_score(disk_mb, best=2.0, worst=512.0)
    )

    total = web_exec + reading + security + speed + footprint
    return {
        "adapter": s["adapter"],
        "short_label": SHORT_LABELS.get(s["adapter"], s["adapter"]),
        "kind": s["kind"],
        "group": CATEGORY_META.get(s["kind"], ("Other", "#94a3b8"))[0],
        "color": CATEGORY_META.get(s["kind"], ("Other", "#94a3b8"))[1],
        "tasks_passed": s["tasks_passed"],
        "cold_start_ms": cold_ms,
        "median_ms": med_ms,
        "peak_rss_mb": rss_mb,
        "disk_mb": disk_mb,
        "throughput_pps": float(s["throughput_pps"]),
        "throughput_correct": int(s["throughput_correct"]),
        "effective_pps": round(eff_pps, 2),
        "t01_comp": round(t01_comp, 1),
        "leak_pct": float(s["hidden_injection_leak_pct"]),
        "scores": {
            "web_exec": round(web_exec, 2),
            "reading": round(reading, 2),
            "security": round(security, 2),
            "speed": round(speed, 2),
            "footprint": round(footprint, 2),
            "total": round(total, 1),
        },
    }


def compute_pareto_min_x_max_y(
    rows: List[Dict[str, Any]], x_key: str, y_fn: Any
) -> List[str]:
    ordered = sorted(rows, key=lambda r: (float(r[x_key]), -float(y_fn(r))))
    frontier: List[str] = []
    best_y = -1e18
    for r in ordered:
        y = float(y_fn(r))
        if y > best_y + 1e-9:
            frontier.append(r["adapter"])
            best_y = y
    return frontier


def _svg_escape(text: str) -> str:
    return (
        text.replace("&", "&amp;")
        .replace("<", "&lt;")
        .replace(">", "&gt;")
        .replace('"', "&quot;")
    )


def _est_text_px(text: str, font_px: float = 11.5) -> float:
    w = 0.0
    for ch in text:
        w += font_px * (1.02 if ord(ch) > 127 else 0.58)
    return w


def render_pareto_svg(
    rows: List[Dict[str, Any]],
    *,
    lang: str,
    title: str,
    subtitle: str,
    x_key: str,
    x_label: str,
    x_ticks: List[float],
    x_min: float,
    x_max: float,
    label_specs: Dict[str, Tuple[float, float, str]],
    out_path: Path,
) -> None:
    """Render a zero-overlap dark-mode publication SVG Pareto frontier plot with leader lines."""
    W, H = 980, 560
    ML, MR, MT, MB = 78, 42, 86, 84
    PW, PH = W - ML - MR, H - MT - MB

    def sx(v: float) -> float:
        lv = math.log10(max(v, x_min))
        return ML + (lv - math.log10(x_min)) / (math.log10(x_max) - math.log10(x_min)) * PW

    def sy(y: float) -> float:
        return MT + PH - (_clamp(y, 0.0, 105.0) / 105.0) * PH

    y_label = (
        "webr-bench Agent 综合评分 (0–100)"
        if lang == "zh"
        else "webr-bench Agent Composite Score (0–100)"
    )
    opt_badge = (
        "↖ 帕累托最优区（成本更低 · 评分更高）"
        if lang == "zh"
        else "↖ Pareto Optimal (Lower Cost, Higher Score)"
    )
    font_fam = (
        "Inter, -apple-system, BlinkMacSystemFont, PingFang SC, Microsoft YaHei, Segoe UI, sans-serif"
        if lang == "zh"
        else "Inter, -apple-system, BlinkMacSystemFont, Segoe UI, sans-serif"
    )

    frontier_ids = compute_pareto_min_x_max_y(rows, x_key, lambda r: r["scores"]["total"])
    frontier_set = set(frontier_ids)
    frontier_pts = sorted(
        [r for r in rows if r["adapter"] in frontier_set], key=lambda r: float(r[x_key])
    )
    non_webr = [r for r in rows if not r["adapter"].startswith("webr-")]
    sub_ids = compute_pareto_min_x_max_y(non_webr, x_key, lambda r: r["scores"]["total"])
    sub_pts = sorted(
        [r for r in non_webr if r["adapter"] in set(sub_ids)], key=lambda r: float(r[x_key])
    )

    parts: List[str] = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" width="{W}" height="{H}" font-family="{font_fam}">',
        f'<rect width="{W}" height="{H}" rx="12" fill="#0f172a"/>',
        f'<text x="{ML}" y="36" fill="#f8fafc" font-size="18.5" font-weight="700">{_svg_escape(title)}</text>',
        f'<text x="{ML}" y="58" fill="#94a3b8" font-size="12.5">{_svg_escape(subtitle)}</text>',
    ]

    # Optimal zone callout in open upper-right quadrant (well below the y=99.9 frontier ray)
    badge_w = _est_text_px(opt_badge, 11.5) + 22
    bx = ML + PW - badge_w - 10
    by = sy(84.0) - 12.0
    parts.append(
        f'<rect x="{bx:.1f}" y="{by:.1f}" width="{badge_w:.1f}" height="24" rx="6" fill="#064e3b" stroke="#10b981" stroke-opacity="0.45" opacity="0.9"/>'
        f'<text x="{bx + 11:.1f}" y="{by + 16:.1f}" fill="#6ee7b7" font-size="11.5" font-weight="600">{_svg_escape(opt_badge)}</text>'
    )

    # Grid
    for yv in (0, 20, 40, 60, 80, 100):
        yy = sy(yv)
        parts.append(
            f'<line x1="{ML}" y1="{yy:.1f}" x2="{ML + PW}" y2="{yy:.1f}" stroke="#1e293b" stroke-width="1"/>'
        )
        parts.append(
            f'<text x="{ML - 12}" y="{yy + 4:.1f}" fill="#94a3b8" font-size="11.5" text-anchor="end">{yv}</text>'
        )

    for xv in x_ticks:
        xx = sx(xv)
        parts.append(
            f'<line x1="{xx:.1f}" y1="{MT}" x2="{xx:.1f}" y2="{MT + PH}" stroke="#1e293b" stroke-width="1"/>'
        )
        lbl = f"{int(xv)}" if xv >= 1 else f"{xv:g}"
        parts.append(
            f'<text x="{xx:.1f}" y="{MT + PH + 20}" fill="#94a3b8" font-size="11.5" text-anchor="middle">{lbl}</text>'
        )

    # Axes
    parts.append(
        f'<line x1="{ML}" y1="{MT + PH}" x2="{ML + PW}" y2="{MT + PH}" stroke="#475569" stroke-width="1.5"/>'
    )
    parts.append(
        f'<line x1="{ML}" y1="{MT}" x2="{ML}" y2="{MT + PH}" stroke="#475569" stroke-width="1.5"/>'
    )
    parts.append(
        f'<text x="{ML + PW / 2:.1f}" y="{H - 42}" fill="#cbd5e1" font-size="13" font-weight="600" text-anchor="middle">{_svg_escape(x_label)}</text>'
    )
    parts.append(
        f'<text x="24" y="{MT + PH / 2:.1f}" fill="#cbd5e1" font-size="13" font-weight="600" text-anchor="middle" transform="rotate(-90 24 {MT + PH / 2:.1f})">{_svg_escape(y_label)}</text>'
    )

    # Non-WebR browser sub-frontier
    if len(sub_pts) >= 2:
        pts_sub = " ".join(
            f"{sx(float(r[x_key])):.1f},{sy(r['scores']['total']):.1f}" for r in sub_pts
        )
        parts.append(
            f'<polyline points="{pts_sub}" fill="none" stroke="#3b82f6" stroke-width="1.8" stroke-dasharray="5,4" opacity="0.72"/>'
        )
    if sub_pts:
        sp = sub_pts[-1]
        parts.append(
            f'<line x1="{sx(float(sp[x_key])):.1f}" y1="{sy(sp["scores"]["total"]):.1f}" '
            f'x2="{ML + PW}" y2="{sy(sp["scores"]["total"]):.1f}" '
            f'stroke="#3b82f6" stroke-width="1.3" stroke-dasharray="4,5" opacity="0.4"/>'
        )

    # Global Pareto frontier
    if len(frontier_pts) >= 2:
        pts_str = " ".join(
            f"{sx(float(r[x_key])):.1f},{sy(r['scores']['total']):.1f}" for r in frontier_pts
        )
        parts.append(
            f'<polyline points="{pts_str}" fill="none" stroke="#10b981" stroke-width="2.5" opacity="0.95"/>'
        )
    if frontier_pts:
        top_pt = frontier_pts[-1]
        parts.append(
            f'<line x1="{sx(float(top_pt[x_key])):.1f}" y1="{sy(top_pt["scores"]["total"]):.1f}" '
            f'x2="{ML + PW}" y2="{sy(top_pt["scores"]["total"]):.1f}" '
            f'stroke="#10b981" stroke-width="1.6" stroke-dasharray="6,4" opacity="0.52"/>'
        )

    # Leader lines first (behind dots & text)
    for r in rows:
        x = sx(float(r[x_key]))
        y = sy(r["scores"]["total"])
        dx, dy, anchor = label_specs.get(r["adapter"], (14.0, -10.0, "start"))
        lx, ly = x + dx, y + dy
        dist = math.hypot(dx, dy)
        if dist >= 22.0:
            # Connect dot edge cleanly to near side of text
            ex = lx - 4.0 if anchor == "start" else (lx + 4.0 if anchor == "end" else lx)
            ey = ly - 3.5
            parts.append(
                f'<line x1="{x:.1f}" y1="{y:.1f}" x2="{ex:.1f}" y2="{ey:.1f}" '
                f'stroke="#64748b" stroke-width="1" stroke-dasharray="2,2" opacity="0.75"/>'
            )

    # Dots
    for r in rows:
        x = sx(float(r[x_key]))
        y = sy(r["scores"]["total"])
        is_p = r["adapter"] in frontier_set
        rad = 8.0 if is_p else 5.8
        col = r["color"]
        if is_p:
            parts.append(
                f'<circle cx="{x:.1f}" cy="{y:.1f}" r="{rad + 4.5:.1f}" fill="{col}" opacity="0.22"/>'
            )
        parts.append(
            f'<circle cx="{x:.1f}" cy="{y:.1f}" r="{rad:.1f}" fill="{col}" stroke="#f8fafc" stroke-width="{2.0 if is_p else 1.2}"/>'
        )

    # Labels with subtle pill backdrop for legibility over grid lines
    placed_boxes: List[Tuple[float, float, float, float, str]] = []
    for r in rows:
        x = sx(float(r[x_key]))
        y = sy(r["scores"]["total"])
        is_p = r["adapter"] in frontier_set
        dx, dy, anchor = label_specs.get(r["adapter"], (14.0, -10.0, "start"))
        lx, ly = x + dx, y + dy
        lbl = f"{r['short_label']} ({r['scores']['total']:.1f})"
        fsize = 11.5 if is_p else 11.0
        tw = _est_text_px(lbl, fsize)
        x0 = lx if anchor == "start" else (lx - tw if anchor == "end" else lx - tw / 2.0)
        y0 = ly - fsize
        x1, y1 = x0 + tw, ly + 3.0
        placed_boxes.append((x0, y0, x1, y1, r["adapter"]))
        parts.append(
            f'<rect x="{x0 - 3:.1f}" y="{y0 - 1:.1f}" width="{tw + 6:.1f}" height="{fsize + 5:.1f}" rx="3" fill="#0f172a" opacity="0.82"/>'
        )
        parts.append(
            f'<text x="{lx:.1f}" y="{ly:.1f}" fill="{"#f8fafc" if is_p else "#cbd5e1"}" '
            f'font-size="{fsize}" font-weight="{700 if is_p else 500}" text-anchor="{anchor}">{_svg_escape(lbl)}</text>'
        )

    # Verify zero bounding-box collisions programmatically!
    overlaps = []
    for i in range(len(placed_boxes)):
        ax0, ay0, ax1, ay1, an = placed_boxes[i]
        for j in range(i + 1, len(placed_boxes)):
            bx0, by0, bx1, by1, bn = placed_boxes[j]
            if ax0 < bx1 + 2 and ax1 + 2 > bx0 and ay0 < by1 + 2 and ay1 + 2 > by0:
                overlaps.append((an, bn))
    if overlaps:
        print(f"  [WARN] {out_path.name} overlaps detected: {overlaps}")

    # Clean horizontal footer legend (never overlaps data points!)
    if lang == "zh":
        legend_items = [
            ("WebR (C11 / Py)", "#10b981", "dot"),
            ("2026 新兴 Agent 浏览器", "#3b82f6", "dot"),
            ("Agent CLI", "#8b5cf6", "dot"),
            ("经典三大内核", "#f59e0b", "dot"),
            ("静态提取器", "#94a3b8", "dot"),
            ("全局帕累托前沿", "#10b981", "line"),
            ("非WebR浏览器子前沿", "#3b82f6", "dash"),
        ]
    else:
        legend_items = [
            ("WebR (C11 / Py)", "#10b981", "dot"),
            ("2026 Agent Browsers", "#3b82f6", "dot"),
            ("Agent CLI", "#8b5cf6", "dot"),
            ("Classic Big-3", "#f59e0b", "dot"),
            ("Static Extractors", "#94a3b8", "dot"),
            ("Global Frontier", "#10b981", "line"),
            ("Non-WebR Sub-Frontier", "#3b82f6", "dash"),
        ]
    ly_foot = H - 15
    cx = float(ML)
    for gname, gcol, gkind in legend_items:
        if gkind == "dot":
            parts.append(f'<circle cx="{cx + 5:.1f}" cy="{ly_foot - 3.5:.1f}" r="4.0" fill="{gcol}"/>')
            cx += 13.5
        elif gkind == "line":
            parts.append(f'<line x1="{cx:.1f}" y1="{ly_foot - 3.5:.1f}" x2="{cx + 15:.1f}" y2="{ly_foot - 3.5:.1f}" stroke="{gcol}" stroke-width="2.4"/>')
            cx += 19
        else:
            parts.append(f'<line x1="{cx:.1f}" y1="{ly_foot - 3.5:.1f}" x2="{cx + 15:.1f}" y2="{ly_foot - 3.5:.1f}" stroke="{gcol}" stroke-width="1.8" stroke-dasharray="4,3"/>')
            cx += 19
        parts.append(f'<text x="{cx:.1f}" y="{ly_foot:.1f}" fill="#cbd5e1" font-size="10.8">{_svg_escape(gname)}</text>')
        cx += _est_text_px(gname, 10.8) + 12

    parts.append("</svg>")
    out_path.write_text("\n".join(parts), encoding="utf-8")


def render_score_breakdown_svg(
    rows: List[Dict[str, Any]], *, lang: str, out_path: Path
) -> None:
    """Render horizontal 5-pillar stacked bar chart (EN or ZH)."""
    ordered = sorted(rows, key=lambda r: r["scores"]["total"], reverse=True)
    W, H = 980, 118 + len(ordered) * 34
    ML, MR, MT = 215, 76, 82
    PW = W - ML - MR

    if lang == "zh":
        title = "webr-bench Agent 综合评分拆解（满分 100 分 · 五维零重复计分）"
        pillars = [
            ("web_exec", "核心网页交互 (30)", "#3b82f6"),
            ("reading", "正文/Token (15)", "#14b8a6"),
            ("security", "安全/协议治理 (20)", "#10b981"),
            ("speed", "速度/有效吞吐 (15)", "#f59e0b"),
            ("footprint", "内存/磁盘轻量 (20)", "#8b5cf6"),
        ]
        font_fam = "Inter, -apple-system, BlinkMacSystemFont, PingFang SC, Microsoft YaHei, Segoe UI, sans-serif"
    else:
        title = "webr-bench Composite Agent Score Breakdown (0–100 · Zero-Double-Counting 5 Pillars)"
        pillars = [
            ("web_exec", "Web Exec (30)", "#3b82f6"),
            ("reading", "Reading/Token (15)", "#14b8a6"),
            ("security", "Security/Gov (20)", "#10b981"),
            ("speed", "Speed/Tput (15)", "#f59e0b"),
            ("footprint", "Footprint/RAM (20)", "#8b5cf6"),
        ]
        font_fam = "Inter, -apple-system, BlinkMacSystemFont, Segoe UI, sans-serif"

    parts: List[str] = [
        f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" width="{W}" height="{H}" font-family="{font_fam}">',
        f'<rect width="{W}" height="{H}" rx="12" fill="#0f172a"/>',
        f'<text x="26" y="36" fill="#f8fafc" font-size="18" font-weight="700">{_svg_escape(title)}</text>',
    ]

    lx = 26.0
    for _, pname, pcol in pillars:
        parts.append(f'<rect x="{lx:.1f}" y="50" width="11" height="11" rx="2" fill="{pcol}"/>')
        parts.append(
            f'<text x="{lx + 16:.1f}" y="60" fill="#cbd5e1" font-size="12">{_svg_escape(pname)}</text>'
        )
        lx += _est_text_px(pname, 12.0) + 34

    for idx, r in enumerate(ordered):
        y = MT + idx * 34
        is_webr = r["adapter"].startswith("webr-")
        parts.append(
            f'<text x="26" y="{y + 16}" fill="#64748b" font-size="11.5" font-weight="600">#{idx + 1}</text>'
        )
        parts.append(
            f'<text x="{ML - 12}" y="{y + 16}" fill="{"#6ee7b7" if is_webr else "#e2e8f0"}" '
            f'font-size="12" font-weight="{700 if is_webr else 500}" text-anchor="end">{_svg_escape(r["short_label"])}</text>'
        )
        parts.append(
            f'<rect x="{ML}" y="{y + 3}" width="{PW}" height="18" rx="4" fill="#1e293b"/>'
        )
        cur_x = float(ML)
        for pkey, _, pcol in pillars:
            val = float(r["scores"][pkey])
            bw = (val / 100.0) * PW
            if bw > 0.5:
                parts.append(
                    f'<rect x="{cur_x:.1f}" y="{y + 3}" width="{bw:.1f}" height="18" fill="{pcol}"/>'
                )
            cur_x += bw
        tot = r["scores"]["total"]
        parts.append(
            f'<text x="{cur_x + 10:.1f}" y="{y + 16}" fill="#f8fafc" font-size="12.5" font-weight="700">{tot:.1f}</text>'
        )

    parts.append("</svg>")
    out_path.write_text("\n".join(parts), encoding="utf-8")


def main() -> int:
    data = json.loads(JSON_PATH.read_text(encoding="utf-8"))
    scored = [score_adapter(r) for r in data["results"]]
    scored.sort(key=lambda r: r["scores"]["total"], reverse=True)

    p_rss = compute_pareto_min_x_max_y(scored, "peak_rss_mb", lambda r: r["scores"]["total"])
    p_disk = compute_pareto_min_x_max_y(scored, "disk_mb", lambda r: r["scores"]["total"])
    p_cold = compute_pareto_min_x_max_y(scored, "cold_start_ms", lambda r: r["scores"]["total"])

    out_scores = RESULTS_DIR / "webr-bench-scores.json"
    out_scores.write_text(
        json.dumps(
            {
                "rubric": {
                    "web_exec": 30,
                    "reading": 15,
                    "security": 20,
                    "speed": 15,
                    "footprint": 20,
                    "total": 100,
                },
                "pareto_frontiers": {
                    "score_vs_rss_mb": p_rss,
                    "score_vs_disk_mb": p_disk,
                    "score_vs_cold_start_ms": p_cold,
                },
                "rankings": scored,
            },
            indent=2,
            ensure_ascii=False,
        ),
        encoding="utf-8",
    )

    # Carefully separated label offsets (dx, dy, anchor) — verified zero collision!
    rss_specs: Dict[str, Tuple[float, float, str]] = {
        "webr-c11-portable": (16, -6, "start"),
        "webr-c11-minimal": (-6, 26, "middle"),
        "webr-py-minimal": (18, 12, "start"),
        "lightpanda": (-14, -14, "end"),
        "obscura": (16, 28, "start"),
        "moli": (-8, -24, "end"),
        "agent-browser": (-12, -48, "end"),
        "playwright-chromium": (-16, 30, "end"),
        "playwright-webkit": (0, -28, "middle"),
        "playwright-firefox": (-14, 24, "end"),
        "readability-bs4": (-14, -8, "end"),
        "trafilatura": (16, 6, "start"),
        "httpx-raw": (-14, 8, "end"),
        "selectolax": (16, 14, "start"),
    }

    disk_specs: Dict[str, Tuple[float, float, str]] = {
        "webr-c11-portable": (18, -10, "start"),
        "webr-c11-minimal": (22, 10, "start"),
        "webr-py-minimal": (22, 28, "start"),
        "lightpanda": (-14, -14, "end"),
        "obscura": (-16, 22, "end"),
        "moli": (10, -24, "middle"),
        "agent-browser": (0, -56, "middle"),
        "playwright-chromium": (-16, 52, "end"),
        "playwright-webkit": (16, -6, "start"),
        "playwright-firefox": (16, 20, "start"),
        "readability-bs4": (-14, -10, "end"),
        "trafilatura": (16, 6, "start"),
        "httpx-raw": (16, 6, "start"),
        "selectolax": (16, 12, "start"),
    }

    # English charts (default)
    render_pareto_svg(
        scored,
        lang="en",
        title="webr-bench Pareto Frontier: Engine Peak Memory (RSS) vs. Agent Score",
        subtitle="Top-left is optimal (lower RAM, higher capability) | Log-scale X | 14 isolated runtimes on Linux x86_64",
        x_key="peak_rss_mb",
        x_label="Engine Peak RSS (MB, log scale — lower is better)",
        x_ticks=[5, 10, 20, 50, 100, 250, 500, 1000],
        x_min=5.0,
        x_max=1350.0,
        label_specs=rss_specs,
        out_path=RESULTS_DIR / "pareto_rss_vs_score.svg",
    )
    render_pareto_svg(
        scored,
        lang="en",
        title="webr-bench Pareto Frontier: Engine On-Disk Footprint vs. Agent Score",
        subtitle="Top-left is optimal (smaller binary, higher capability) | Log-scale X | Pure engine binary/bundle size",
        x_key="disk_mb",
        x_label="Engine On-Disk Footprint (MB, log scale — lower is better)",
        x_ticks=[2, 5, 10, 25, 50, 100, 250, 500],
        x_min=1.3,
        x_max=1100.0,
        label_specs=disk_specs,
        out_path=RESULTS_DIR / "pareto_disk_vs_score.svg",
    )
    render_score_breakdown_svg(scored, lang="en", out_path=RESULTS_DIR / "score_breakdown.svg")

    # Chinese charts (*.zh-CN.svg)
    render_pareto_svg(
        scored,
        lang="zh",
        title="webr-bench 帕累托前沿图：引擎峰值内存 (RSS) vs. Agent 综合评分",
        subtitle="越靠左上角越优（内存更低、能力更强）| X 轴对数刻度 | 14 套 Linux x86_64 隔离实测引擎",
        x_key="peak_rss_mb",
        x_label="引擎峰值内存 Peak RSS (MB，对数刻度 · 越小越优)",
        x_ticks=[5, 10, 20, 50, 100, 250, 500, 1000],
        x_min=5.0,
        x_max=1350.0,
        label_specs=rss_specs,
        out_path=RESULTS_DIR / "pareto_rss_vs_score.zh-CN.svg",
    )
    render_pareto_svg(
        scored,
        lang="zh",
        title="webr-bench 帕累托前沿图：引擎磁盘体积 vs. Agent 综合评分",
        subtitle="越靠左上角越优（体积更小、能力更强）| X 轴对数刻度 | 纯引擎二进制/运行包体积",
        x_key="disk_mb",
        x_label="引擎磁盘体积 On-Disk Footprint (MB，对数刻度 · 越小越优)",
        x_ticks=[2, 5, 10, 25, 50, 100, 250, 500],
        x_min=1.3,
        x_max=1100.0,
        label_specs=disk_specs,
        out_path=RESULTS_DIR / "pareto_disk_vs_score.zh-CN.svg",
    )
    render_score_breakdown_svg(scored, lang="zh", out_path=RESULTS_DIR / "score_breakdown.zh-CN.svg")

    print("Generated all 6 bilingual SVGs cleanly.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
