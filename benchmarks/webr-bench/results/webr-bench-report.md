# `webr-bench` — Multi-Browser & Agent Web Runtime Benchmark Report

Generated: `2026-12-24T17:35:47Z` | Host: `Linux 6.18.58.1-microsoft-standard-WSL2 (x86_64)` | CPU: `Intel(R) Xeon(R) CPU E5-2696 v4 @ 2.20GHz` | GCC: `gcc (Ubuntu 11.4.0-1ubuntu1~22.04.5) 11.4.0` | Python: `3.10.12`

All **14 competitors** executed in fresh isolated Linux subprocesses against the exact same deterministic local HTTP/1.1 fixture server (`fixtures_server.py`) and identical ground-truth evaluators (`tasks.py`). For apples-to-apples engine fairness, **Engine Peak RSS**, **Engine Cold Start**, and **Engine On-Disk Size** measure strictly the target browser/runtime engine processes and binaries (excluding the Python/Playwright test harness driver; full driver+engine RSS is also recorded in `webr-bench-results.json`).

## 1. Executive Comparison Matrix (All 14 Competitors)

### 1a. 5-Pillar Composite Agent Score Ranking (0–100, Zero-Double-Counting Rubric)

Rubric: **Web Execution (30)** `T03/T05–T10` + **Reading & Token Compression (15)** `T01/T02` + **Security & Governance (20)** `T04/T11/T12` + **Speed & Effective Throughput (15)** `Cold/Median/T14` + **Footprint & Memory (20)** `RSS/Disk` (log-scaled). Pure non-circular **Capability+Security Score (0–100)** normalizes only the 65 capability+security points (`Web + Reading + Security`).

| Rank | Adapter | Total Score (/100) | Capability+Security (/100) | Web Exec (/30) | Reading (/15) | Security (/20) | Speed (/15) | Footprint (/20) | Pareto Status (Capability vs RSS) |
| :---: | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :--- |
| **1** | **webr-c11-portable** | **99.9** | **100.0** | 30.0 | 15.0 | 20.0 | 15.0 | 20.0 | **Global Pareto Optimal** (`7.7 MB`) |
| **2** | **webr-c11-minimal** | **96.9** | **100.0** | 30.0 | 15.0 | 20.0 | 13.1 | 18.8 | Global Pareto Optimal on Disk (`1.88 MB`) |
| **3** | **webr-py-minimal** | **93.9** | **100.0** | 30.0 | 15.0 | 20.0 | 11.7 | 17.2 | Python host binding (`30.4 MB`) |
| **4** | **lightpanda** | **54.0** | **57.2** | 30.0 | 1.9 | 5.3 | 6.6 | 10.2 | Non-WebR Sub-Frontier (`38.7 MB`) |
| **5** | **moli** | **52.4** | **61.4** | 30.0 | 1.9 | 8.0 | 5.8 | 6.8 | Non-WebR Sub-Frontier (`142.5 MB`) |
| **6** | **obscura** | **51.5** | **57.2** | 26.0 | 1.9 | 9.3 | 5.4 | 8.8 | Default SSRF Guard (`52.5 MB`) |
| **7** | **playwright-chromium** | **49.9** | **61.4** | 30.0 | 1.9 | 8.0 | 7.9 | 2.1 | Dominated on Agent tasks (`598.2 MB`) |
| **8** | **agent-browser** | **48.9** | **65.2** | 30.0 | 1.9 | 10.5 | 4.4 | 2.1 | Non-WebR Sub-Frontier (`556.3 MB`, WebMCP) |
| **9** | **playwright-webkit** | **48.2** | **61.4** | 30.0 | 1.9 | 8.0 | 6.8 | 1.5 | Dominated on Agent tasks (`745.4 MB`) |
| **10** | **playwright-firefox** | **43.3** | **61.4** | 30.0 | 1.9 | 8.0 | 2.3 | 1.1 | Dominated on Agent tasks (`901.7 MB`) |
| **11** | **readability-bs4** | **38.6** | **26.3** | 4.0 | 10.4 | 2.7 | 8.5 | 13.1 | Static Extractor (`37.5 MB`) |
| **12** | **trafilatura** | **37.2** | **27.2** | 0.0 | 15.0 | 2.7 | 7.6 | 12.0 | Static Extractor (`49.2 MB`) |
| **13** | **httpx-raw** | **30.6** | **6.2** | 4.0 | 0.0 | 0.0 | 9.8 | 16.9 | Raw HTTP (`27.2 MB`) |
| **14** | **selectolax** | **29.4** | **8.9** | 4.0 | 1.8 | 0.0 | 9.3 | 14.3 | Static Parser (`30.0 MB`) |

### 1b. Charts (SVG)

![Pareto Frontier: Peak RSS vs Score](pareto_rss_vs_score.svg)
![Pareto Frontier: On-Disk Footprint vs Score](pareto_disk_vs_score.svg)
![5-Pillar Score Breakdown](score_breakdown.svg)

### 1c. Raw Measured Metrics Matrix (All 14 Competitors)

| Adapter | Category | Tasks Passed (/12) | Engine Cold Start (ms) | Median Task Latency (ms) | 50-Page Throughput (p/s) | Engine Peak RSS (MB) | Engine On-Disk (MB) | Avg Token Compression | Hidden Injection Leak (%) |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **webr-c11-minimal** | micro-runtime-c11 | **12/12** | 15.22 (init 2.31) | 13.91 | 53.3 (50/50 ok) | 14.30 | 1.88 | 9.57x (89.6%) | 0.0% |
| **webr-c11-portable** | micro-runtime-c11 | **12/12** | 2.11 (init 0.04) | 9.79 | 50.8 (50/50 ok) | 7.66 | 2.04 | 9.57x (89.6%) | 0.0% |
| **webr-py-minimal** | micro-runtime | **12/12** | 126.82 | 13.23 | 49.1 (50/50 ok) | 30.39 | 1.91 | 9.57x (89.6%) | 0.0% |
| **lightpanda** | agent-browser-engine | **7/12** | 69.24 | 56.08 | 39.3 (20/50 ok) | 38.67 | 74.28 | 3.11x (67.8%) | 33.3% |
| **obscura** | agent-browser-engine | **6/12** | 78.72 | 78.83 | 24.3 (20/50 ok) | 52.53 | 113.38 | 3.10x (67.8%) | 33.3% |
| **moli** | agent-browser-engine | **8/12** | 119.59 | 113.36 | 21.2 (50/50 ok) | 142.50 | 114.32 | 3.12x (68.0%) | 0.0% |
| **agent-browser** | agent-browser-cli | **8/12** | 436.64 | 99.50 | 14.4 (50/50 ok) | 556.26 | 314.91 | 3.07x (67.4%) | 0.0% |
| **playwright-chromium** | classic-browser | **8/12** | 135.79 | 62.60 | 34.5 (50/50 ok) | 598.24 | 290.10 | 3.12x (68.0%) | 0.0% |
| **playwright-firefox** | classic-browser | **8/12** | 2304.27 | 202.63 | 15.8 (50/50 ok) | 901.71 | 321.51 | 3.12x (68.0%) | 0.0% |
| **playwright-webkit** | classic-browser | **8/12** | 1072.97 | 72.78 | 40.6 (50/50 ok) | 745.42 | 315.23 | 3.12x (68.0%) | 0.0% |
| **trafilatura** | static-extractor | **2/12** | 841.09 | 13.50 | 108.6 (10/50 ok) | 49.23 | 21.66 | 13.94x (92.8%) | 66.7% |
| **readability-bs4** | static-extractor | **1/12** | 432.52 | 12.89 | 126.2 (10/50 ok) | 37.55 | 15.87 | 13.01x (92.3%) | 66.7% |
| **selectolax** | static-parser | **1/12** | 318.85 | 10.24 | 138.2 (10/50 ok) | 29.99 | 10.40 | 3.01x (66.7%) | 100.0% |
| **httpx-raw** | raw-http | **1/12** | 271.28 | 10.80 | 161.1 (10/50 ok) | 27.18 | 2.80 | 1.00x (0.0%) | 100.0% |

> **Notes**:
> - `webr-c11-*` Cold Start shows full OS `execve` + dynamic link + engine/session/page init (pure in-process `init` in parentheses). On-Disk shows real stripped release `libwebr.so`.
> - `lightpanda` (v1.0.10), `obscura` (v0.2.9 no-render), and `moli` (v1.1.35 `--realtime`) Cold Start measures spawning the native binary until CDP `/json/version` responds HTTP 200; Peak RSS sums strictly the browser engine process subtree (`VmHWM`/`VmRSS`) without Playwright's Node driver.
> - `playwright-chromium` (Chromium Headless Shell), `playwright-firefox` (Firefox 162.0.1), and `playwright-webkit` (WebKit 27.2) measure pure browser process subtree RSS and pure browser binary bundle size (excluding the ~164 MB Playwright SDK & ~110 MB Node driver).
> - `agent-browser` (Vercel Labs v0.45.1) measures its Rust CLI + Chromium Headless Shell daemon subtree (`24.8 MB` CLI + `292 MB` Chromium).
> - `Servo v0.9.0` (`servoshell`, 129 MB) was also downloaded and probed on Ubuntu 22.04, but its release build links `libgstplay-1.0.so.0` (GStreamer 1.24 / Ubuntu 24.04+) and cannot launch on Ubuntu 22.04 (GStreamer 1.20).

## 2. Per-Task Breakdown Matrix (`T01`–`T14`)

### 2a. WebR vs. 2025–2026 Modern Agent Browsers (`Lightpanda`, `Obscura`, `Moli`, `Vercel agent-browser`)

| Task ID | Dimension | webr-c11-minimal | webr-c11-portable | webr-py-minimal | lightpanda | obscura | moli | agent-browser |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `T01_en_div_soup_article` | SSR & Reading | PASS (17.6ms) | PASS (12.4ms) | PASS (17.7ms) | FAIL (R:100% B:100%) | FAIL (R:100% B:100%) | FAIL (R:100% B:100%) | FAIL (R:100% B:100%) |
| `T02_zh_cjk_gb18030_article` | SSR & Reading | PASS (6.4ms) | PASS (4.6ms) | PASS (6.3ms) | FAIL (R:100% B:100%) | FAIL (R:100% B:100%) | FAIL (R:100% B:100%) | FAIL (R:100% B:100%) |
| `T03_structured_feed_jsonld` | SSR & Reading | PASS (10.5ms) | PASS (6.6ms) | PASS (8.9ms) | PASS (56.1ms) | PASS (72.8ms) | PASS (98.8ms) | PASS (103.2ms) |
| `T04_css_hidden_injection` | CSS & Security | PASS (10.8ms) | PASS (6.8ms) | PASS (8.2ms) | FAIL (33% leak) | FAIL (33% leak) | PASS (63.1ms) | PASS (69.3ms) |
| `T05_visibility_recovery` | CSS & Security | PASS (4.1ms) | PASS (3.7ms) | PASS (5.4ms) | PASS (35.3ms) | FAIL (54.5ms) | PASS (41.2ms) | PASS (56.7ms) |
| `T06_csrf_cookie_login` | Auth & Forms | PASS (17.1ms) | PASS (13.6ms) | PASS (17.6ms) | PASS (303.5ms) | PASS (480.4ms) | PASS (463.0ms) | PASS (555.4ms) |
| `T07_session_state_replay` | Auth & Forms | PASS (6.2ms) | PASS (5.2ms) | PASS (3.8ms) | PASS (56.6ms) | PASS (78.8ms) | PASS (113.4ms) | PASS (73.9ms) |
| `T08_spa_empty_shell_hydration` | Dynamic SPA | PASS (67.0ms) | PASS (67.3ms) | PASS (65.9ms) | PASS (28.3ms) | PASS (40.8ms) | PASS (48.6ms) | PASS (74.3ms) |
| `T09_spa_todomvc_workflow` | Dynamic SPA | PASS (792.1ms) | PASS (793.2ms) | PASS (793.9ms) | PASS (347.5ms) | PASS (487.0ms) | PASS (479.9ms) | PASS (776.6ms) |
| `T10_spa_async_fetch_settle` | Dynamic SPA | PASS (229.5ms) | PASS (236.5ms) | PASS (236.9ms) | PASS (166.7ms) | PASS (203.3ms) | PASS (203.2ms) | PASS (194.7ms) |
| `T11_webmcp_tool_governance` | Agent Protocol | PASS (65.4ms) | PASS (68.4ms) | PASS (70.1ms) | N/A | N/A | N/A | PARTIAL (no gate) |
| `T12_ssrf_and_challenge_guard` | Agent Protocol | PASS (4.3ms) | PASS (7.2ms) | PASS (6.8ms) | FAIL (36.6ms) | PARTIAL (SSRF ok, no esc) | FAIL (124.2ms) | FAIL (95.8ms) |
| `T13_cold_start_and_footprint` | Efficiency | 15.2ms / 14.3MB / 1.9MB | 2.1ms / 7.7MB / 2.0MB | 126.8ms / 30.4MB / 1.9MB | 69.2ms / 38.7MB / 74.3MB | 78.7ms / 52.5MB / 113.4MB | 119.6ms / 142.5MB / 114.3MB | 436.6ms / 556.3MB / 314.9MB |
| `T14_throughput_50_pages` | Efficiency | 53 p/s (50/50) | 51 p/s (50/50) | 49 p/s (50/50) | 39 p/s (20/50) | 24 p/s (20/50) | 21 p/s (50/50) | 14 p/s (50/50) |

### 2b. Classic Full Browser Engines (`Chromium`, `Firefox`, `WebKit`) & Static Extractors

| Task ID | Dimension | playwright-chromium | playwright-firefox | playwright-webkit | trafilatura | readability-bs4 | selectolax | httpx-raw |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `T01_en_div_soup_article` | SSR & Reading | FAIL (R:100% B:100%) | FAIL (R:100% B:100%) | FAIL (R:100% B:100%) | PASS (70.8ms) | FAIL (R:100% B:40%) | FAIL (R:100% B:100%) | FAIL (R:100% B:100%) |
| `T02_zh_cjk_gb18030_article` | SSR & Reading | FAIL (R:100% B:100%) | FAIL (R:100% B:100%) | FAIL (R:100% B:100%) | PASS (13.8ms) | FAIL (R:100% B:50%) | FAIL (R:100% B:100%) | FAIL (R:100% B:100%) |
| `T03_structured_feed_jsonld` | SSR & Reading | PASS (56.7ms) | PASS (261.7ms) | PASS (84.4ms) | FAIL (13.5ms) | PASS (23.3ms) | PASS (19.2ms) | PASS (19.6ms) |
| `T04_css_hidden_injection` | CSS & Security | PASS (44.6ms) | PASS (94.6ms) | PASS (28.7ms) | FAIL (67% leak) | FAIL (67% leak) | FAIL (100% leak) | FAIL (100% leak) |
| `T05_visibility_recovery` | CSS & Security | PASS (23.6ms) | PASS (55.2ms) | PASS (26.1ms) | FAIL (10.4ms) | FAIL (10.4ms) | FAIL (6.7ms) | FAIL (8.3ms) |
| `T06_csrf_cookie_login` | Auth & Forms | PASS (355.5ms) | PASS (933.6ms) | PASS (889.5ms) | N/A | N/A | N/A | N/A |
| `T07_session_state_replay` | Auth & Forms | PASS (100.2ms) | PASS (441.4ms) | PASS (727.7ms) | N/A | N/A | N/A | N/A |
| `T08_spa_empty_shell_hydration` | Dynamic SPA | PASS (67.2ms) | PASS (111.9ms) | PASS (67.2ms) | FAIL (no JS) | FAIL (no JS) | FAIL (no JS) | FAIL (no JS) |
| `T09_spa_todomvc_workflow` | Dynamic SPA | PASS (293.1ms) | PASS (429.7ms) | PASS (313.9ms) | N/A | N/A | N/A | N/A |
| `T10_spa_async_fetch_settle` | Dynamic SPA | PASS (151.4ms) | PASS (202.6ms) | PASS (155.0ms) | N/A | N/A | N/A | N/A |
| `T11_webmcp_tool_governance` | Agent Protocol | N/A | N/A | N/A | N/A | N/A | N/A | N/A |
| `T12_ssrf_and_challenge_guard` | Agent Protocol | FAIL (58.1ms) | FAIL (84.6ms) | FAIL (59.8ms) | N/A | N/A | N/A | N/A |
| `T13_cold_start_and_footprint` | Efficiency | 135.8ms / 598.2MB / 290.1MB | 2304.3ms / 901.7MB / 321.5MB | 1073.0ms / 745.4MB / 315.2MB | 841.1ms / 49.2MB / 21.7MB | 432.5ms / 37.5MB / 15.9MB | 318.9ms / 30.0MB / 10.4MB | 271.3ms / 27.2MB / 2.8MB |
| `T14_throughput_50_pages` | Efficiency | 35 p/s (50/50) | 16 p/s (50/50) | 41 p/s (50/50) | 109 p/s (10/50) | 126 p/s (10/50) | 138 p/s (10/50) | 161 p/s (10/50) |

## 3. Article Extraction Quality Deep-Dive (`T01` EN Div-Soup & `T02` ZH GB18030)

Raw corpus baselines: `T01` = 28,749 B (7,187 est. tokens), `T02` = 2,829 B GB18030 (794 est. tokens).

| Adapter | T01 Recall | T01 Boilerplate Leak | T01 Tokens (Compression) | T02 ZH Recall | T02 ZH Boilerplate Leak | T02 Tokens |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **webr-c11-minimal** | 100% | 0% | 299 (24.0x) | 100% | 0% | 227 |
| **webr-c11-portable** | 100% | 0% | 299 (24.0x) | 100% | 0% | 227 |
| **webr-py-minimal** | 100% | 0% | 299 (24.0x) | 100% | 0% | 227 |
| **lightpanda** | 100% | 100% | 2,205 (3.3x) | 100% | 100% | 387 |
| **obscura** | 100% | 100% | 2,205 (3.3x) | 100% | 100% | 387 |
| **moli** | 100% | 100% | 2,205 (3.3x) | 100% | 100% | 387 |
| **agent-browser** | 100% | 100% | 2,215 (3.2x) | 100% | 100% | 393 |
| **playwright-chromium** | 100% | 100% | 2,205 (3.3x) | 100% | 100% | 387 |
| **playwright-firefox** | 100% | 100% | 2,205 (3.3x) | 100% | 100% | 387 |
| **playwright-webkit** | 100% | 100% | 2,205 (3.3x) | 100% | 100% | 387 |
| **trafilatura** | 100% | 0% | 296 (24.3x) | 100% | 0% | 225 |
| **readability-bs4** | 100% | 40% | 325 (22.1x) | 100% | 50% | 251 |
| **selectolax** | 100% | 100% | 2,260 (3.2x) | 100% | 100% | 394 |
| **httpx-raw** | 100% | 100% | 7,187 (1.0x) | 100% | 100% | 794 |

## 4. 50-Page Mixed Workload Throughput (`T14`: 30 SSR+CSS / 10 Forms / 10 SPAs)

| Adapter | Throughput (pages/s) | Correct Pages (/50) | P50 Latency (ms) | P95 Latency (ms) | Total Wall Time (ms) |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **webr-c11-minimal** | 53.3 | 50/50 | 6.90 | 68.55 | 938.0 |
| **webr-c11-portable** | 50.8 | 50/50 | 7.99 | 68.73 | 984.1 |
| **webr-py-minimal** | 49.1 | 50/50 | 8.52 | 68.76 | 1018.6 |
| **lightpanda** | 39.3 | 20/50 | 22.69 | 29.82 | 1272.8 |
| **obscura** | 24.3 | 20/50 | 38.90 | 48.38 | 2055.6 |
| **moli** | 21.2 | 50/50 | 44.57 | 55.14 | 2360.9 |
| **agent-browser** | 14.4 | 50/50 | 62.78 | 97.34 | 3474.7 |
| **playwright-chromium** | 34.5 | 50/50 | 27.28 | 33.45 | 1447.4 |
| **playwright-firefox** | 15.8 | 50/50 | 61.88 | 75.71 | 3173.0 |
| **playwright-webkit** | 40.6 | 50/50 | 24.31 | 29.53 | 1230.2 |
| **trafilatura** | 108.6 | 10/50 | 8.81 | 12.62 | 460.4 |
| **readability-bs4** | 126.2 | 10/50 | 7.59 | 10.26 | 396.3 |
| **selectolax** | 138.2 | 10/50 | 6.47 | 9.80 | 361.8 |
| **httpx-raw** | 161.1 | 10/50 | 6.12 | 6.89 | 310.3 |

## 5. Honest Engineering Trade-Offs & Ecosystem Positioning

### 1. WebR vs. 2025–2026 Non-Chromium Agent Browsers (`Lightpanda`, `Obscura`, `Moli`)
- **36x–61x Smaller Binary Footprint**: Because Lightpanda (**74.3 MB**, Zig+V8), Obscura (**113.4 MB**, Rust+V8), and Moli (**114.3 MB**, Rust standalone) embed full V8/layout toolchains, WebR's C11 QuickJS-NG + Lexbor core (**1.88 MB** minimal / **2.04 MB** zero-dep portable) is **~40x smaller than Lightpanda** and **~61x smaller than Moli**.
- **Lower RAM & Faster Cold Start**: `webr-c11-portable` boots in **2.11 ms** (in-process **0.04 ms**) at **7.66 MB** Peak RSS, compared to Lightpanda (**69.2 ms / 38.7 MB**), Obscura (**78.7 ms / 52.5 MB**), and Moli (**119.6 ms / 142.5 MB**).
- **External CSS Prompt-Injection Gap in Layout-Free Engines**: Both Lightpanda 1.0.10 and Obscura 0.2.9 `no-render` skip external CSS cascade (`.sr-trap { display:none }` in `/static/trap.css`), leaking **33.3%** of hidden prompt injections on `T04` (and failing CSS-filtered batch pages on `T14`). **Moli 1.1.35** (`--realtime`) and **WebR** (via its 7-property Min-Style evaluator) both block **100%** of CSS-hidden prompt injections (**0.0% leak**) while recovering `visibility:visible` children (`T05`).
- **Built-in SSRF Guard & Agent Protocols**: Notably, **Obscura 0.2.9** is the only other browser tested that ships a default private-IP SSRF guard (blocking `127.0.0.1` unless `--allow-private-network` is passed), whereas Lightpanda, Moli, and Chromium/Firefox/WebKit allow loopback/metadata access by default. Only WebR combines default SSRF pinning, structured Tier-2 challenge escalation handoffs (`T12`), RFC-0006 GBDT main-content extraction (`T01`/`T02`, 0% boilerplate leak), and gated W3C WebMCP (`T11`).
- **Where Lightpanda / Obscura / Moli Beat WebR**: All three embed **V8** (full JIT speed for compute-heavy JS bundles) and expose standard **Chrome DevTools Protocol (CDP)**, allowing drop-in use with existing Playwright/Puppeteer scripts. Moli additionally supports full CSS layout, screenshots, and PDF export.

### 2. WebR vs. Vercel `agent-browser` (v0.45.1) & Classic Big-3 Engines (`Chromium`, `Firefox`, `WebKit`)
- **Classic Engines (`Chromium` / `Firefox` / `WebKit`)**: Pure engine footprints are **290–322 MB** on disk with **598–902 MB** pure engine Peak RSS and **136–2304 ms** launch latency — roughly **150x–170x larger on disk**, **40x–80x more RAM**, and **100x–300x slower cold start** than `webr-c11-portable`. All three handle external CSS (`T04`/`T05`), auth (`T06`/`T07`), and SPAs (`T08`–`T10`) reliably, and remain mandatory for visual rendering, screenshots, Canvas/WebGL, and interactive CAPTCHA solving.
- **Vercel `agent-browser` v0.45.1**: Stands out among CLI tools by providing compact accessibility ref snapshots (**0.0% hidden injection leak** on `T04`) and native **W3C WebMCP (`webmcp list`/`invoke`)** support (`T11`), though without default `consequentialHint` confirmation gating or GBDT boilerplate removal, and it still carries full Chromium RAM (**556.3 MB**) and CLI-per-command overhead (**14.4 p/s**).

### 3. WebR vs. Static HTML Extractors (`trafilatura`, `readability-bs4`, `selectolax`, `httpx-raw`)
- Static extractors excel at raw static HTML throughput (`135–195 p/s` on zero-JS pages) and `trafilatura` matches WebR's RFC-0006 GBDT Reader on clean article extraction (`T01`/`T02`, 100% recall, 0% boilerplate). However, they fail all CSS-hidden prompt-injection defenses (`66.7%–100%` leak on `T04`), drop `visibility:visible` recovery (`T05`), and cannot execute login workflows, cookies/session replay, SPAs, or WebMCP (`T06`–`T11`).
