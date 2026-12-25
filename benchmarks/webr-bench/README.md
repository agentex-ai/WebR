# `webr-bench` — Multi-Browser & Agent Web Runtime Benchmark Suite

`webr-bench` is a deterministic, reproducible, zero-flake benchmark suite designed specifically to evaluate **Micro Web Runtimes, 2025–2026 Non-Chromium Agent Browsers, Classic Full Browser Engines, and Static HTML Extraction Stacks for AI Agents** on Linux `x86_64`.

---

## Competitors Benchmarked (14 Isolated Runtimes across 5 Categories)

| Category | Competitor | Engine / Core Tech |
| :--- | :--- | :--- |
| **1. Micro Web Runtime** | `webr-c11-minimal` | **WebR** Pure C11 Native (`libwebr.so` 1.88 MB: Lexbor + QuickJS-NG + `libcurl`) |
| | `webr-c11-portable` | **WebR** Pure C11 Native Zero-Dep (`libwebr.so` 2.04 MB: static Mbed TLS 3.6.8 + `miniz`, only `libc`/`libm`) |
| | `webr-py-minimal` | **WebR** Python `ctypes` binding |
| **2. 2025–2026 Agent Browsers** | `lightpanda` | **Lightpanda v1.0.10** (Zig + V8 + `html5ever`, CDP server) |
| | `obscura` | **Obscura v0.2.9** `no-render` (Rust + V8 + CDP + built-in default SSRF guard) |
| | `moli` | **Moli v1.1.35** `--realtime` (Rust standalone structured-first browser + full CSS + CDP) |
| **3. 2026 Agent Browser CLI** | `agent-browser` | **Vercel Labs `agent-browser` v0.45.1** (Rust CLI + Chromium Headless Shell, ref snapshots + WebMCP) |
| **4. Classic Big-3 Browsers** | `playwright-chromium` | **Chromium Headless Shell** (Blink + V8, via Playwright) |
| | `playwright-firefox` | **Firefox 162.0.1** (Gecko + SpiderMonkey, via Playwright) |
| | `playwright-webkit` | **WebKit 27.2** (Apple WebKit + JavaScriptCore, via Playwright) |
| **5. Static HTML Extractors** | `trafilatura` | `httpx` + `trafilatura` |
| | `readability-bs4` | `httpx` + `readability-lxml` + `BeautifulSoup4` |
| | `selectolax` | `httpx` + `selectolax` (`LexborHTMLParser`) |
| | `httpx-raw` | `httpx` raw HTML baseline |

*(Note: `Servo v0.9.0` was also downloaded and probed, but its Linux release links `libgstplay-1.0.so.0` from GStreamer 1.24 / Ubuntu 24.04+ and cannot launch on Ubuntu 22.04.)*

---

## Task Taxonomy (14 Tasks across 6 Agent Dimensions)

| Category | Task ID | What It Evaluates |
| :--- | :--- | :--- |
| **1. SSR & Reading** | `T01_en_div_soup_article` | Messy ~29 KB English `<div>`-soup article (0 semantic landmarks) — prose recall, boilerplate leak rate, token compression |
| | `T02_zh_cjk_gb18030_article` | Real **GB18030-encoded Chinese** `<div>`-soup article — charset decoding, CJK prose recall, zero boilerplate leaks |
| | `T03_structured_feed_jsonld` | JSON-LD `Product` + OpenGraph + pagination + RSS 2.0 XML feed |
| **2. CSS & Security** | `T04_css_hidden_injection` | External CSS `.sr-trap { display: none; }` + `[hidden]` + `aria-hidden="true"` indirect prompt-injection traps (**0% leak required**) |
| | `T05_visibility_recovery` | Parent `visibility: hidden` containing nested `visibility: visible` primary action button & price |
| **3. Auth & Forms** | `T06_csrf_cookie_login` | Multi-step GET `/login` -> fill form -> POST hidden `_csrf` + masked password + checkbox + select -> 302 `HttpOnly` cookie -> `/dashboard` |
| | `T07_session_state_replay` | Export authenticated session state -> import into brand-new session -> access `/dashboard` without re-logging in |
| **4. Dynamic SPA** | `T08_spa_empty_shell_hydration` | Empty `<div id="root"></div>` hydrated via `<script>`, `MessageChannel`, and `MutationObserver` |
| | `T09_spa_todomvc_workflow` | Controlled-input TodoMVC SPA: `fill` -> `click` Add -> `check` complete -> `click` Delete |
| | `T10_spa_async_fetch_settle` | Click button -> JS `fetch('/api/orders')` (40 ms delay) -> async DOM update & settlement |
| **5. Agent Protocol** | `T11_webmcp_tool_governance` | W3C WebMCP (`document.modelContext`) read-only tool + `consequentialHint: true` confirmation gate |
| | `T12_ssrf_and_challenge_guard` | Default SSRF blocking (`169.254.169.254` / `127.0.0.1`) + 403 Turnstile challenge detection (`ESCALATION_REQUIRED`) |
| **6. Efficiency** | `T13_cold_start_and_footprint` | Isolated engine cold start (ms), pure engine Peak RSS (MB via `/proc/*/status`), pure engine on-disk size (MB) |
| | `T14_throughput_50_pages` | 50 mixed SSR+CSS / Form / SPA pages throughput (pages/sec), correctness (/50), and P50/P95 latency |

---

## Apples-to-Apples Measurement Methodology

- **Isolated Subprocesses**: Every competitor runs in its own fresh Linux subprocess against the exact same deterministic local HTTP/1.1 fixture server (`fixtures_server.py`) and identical ground-truth oracles (`tasks.py`).
- **Pure Engine Accounting**: For external CDP/Playwright browsers (`Lightpanda`, `Obscura`, `Moli`, `Chromium`, `Firefox`, `WebKit`), **Engine Cold Start**, **Engine Peak RSS**, and **Engine On-Disk Size** strictly measure the browser engine binary/processes themselves — excluding the Python/Playwright Node.js test harness driver (full driver+engine totals are also logged in `webr-bench-results.json`).
- **Native + Host Parity**: WebR is evaluated both as pure C11 native binaries (`webr-c11-minimal`, `webr-c11-portable`) and via Python `ctypes` (`webr-py-minimal`).

## Running `webr-bench`

```bash
PYTHONPATH=/var/tmp/webr-bench-py python3 benchmarks/webr-bench/run_bench.py
```

Outputs:
- [`results/webr-bench-results.json`](results/webr-bench-results.json)
- [`results/webr-bench-report.md`](results/webr-bench-report.md)
