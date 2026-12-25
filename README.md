<div align="center">
  <img src="assets/logo.svg" alt="WebR Logo" width="84" height="84" />
  <h1>WebR</h1>
  <p><strong>A 2 MB Renderless Micro Web Runtime Built for AI Agents</strong></p>
  <p>
    <strong>English</strong> · <a href="README.zh-CN.md">简体中文</a>
  </p>
  <p>
    <img src="https://img.shields.io/badge/C11-Zero%20C%2B%2B-0F766E?style=flat-square" alt="Pure C11" />
    <img src="https://img.shields.io/badge/Binary-1.88--2.04%20MiB-10B981?style=flat-square" alt="2 MB Binary" />
    <img src="https://img.shields.io/badge/Peak%20RSS-7.66%20MB-06B6D4?style=flat-square" alt="7.66 MB RSS" />
    <img src="https://img.shields.io/badge/Cold%20Start-2.11%20ms-3B82F6?style=flat-square" alt="2.11 ms Cold Start" />
    <img src="https://img.shields.io/badge/webr--bench-99.9%2F100%20(12%2F12)-10B981?style=flat-square" alt="webr-bench 99.9/100" />
    <img src="https://img.shields.io/badge/CSS%20Injection%20Leak-0.0%25-10B981?style=flat-square" alt="0% Leak" />
  </p>
  <p>
    <a href="#quick-start-for-ai-agents-10-seconds">Quick Start for Agents</a> ·
    <a href="#pareto-frontier--14-runtime-benchmark-webr-bench">14-Engine Benchmark</a> ·
    <a href="benchmarks/webr-bench/results/webr-bench-report.md">Full Report</a> ·
    <a href="#advanced-native-sdk-embedding--build-from-source">Native SDKs &amp; Build</a> ·
    <a href="docs/rfc/README.md">RFCs</a>
  </p>
  <br />
  <img src="assets/hero.jpg" alt="WebR — Renderless Micro Web Runtime Hero Banner" width="100%" />
</div>

<br />

> **Stop spinning up a 300 MB, 600 MB-RAM pixel-painting browser just so an AI agent can read an article, stay logged in, and click a button.**

```text
Human Browser : HTML ──▶ CSS Layout ──▶ Font Shaping ──▶ GPU Paint      (~300 MB disk / 600–900 MB RAM)
WebR Runtime  : Net  ──▶ Live DOM   ──▶ Semantic APIR ──▶ State ──▶ Act (2 MB disk    / 7.7 MB RAM)
```

---

## Quick Start for AI Agents (10 Seconds)

**No Chromium download. No `node-gyp`. No compiler.** Works natively on **Linux**, **macOS (`arm64` / `x64`)**, and **Windows (`x64`)**.

### Step 1 — Install (Pick One)

```bash
# Option A: Install via npm (ships prebuilt ~2 MB webrd CLI + Node.js/TS SDK)
npm install @agentex-ai/webr

# Or try it instantly with zero install:
npx @agentex-ai/webr --self-test
```

*(Option B: Download a standalone 2 MB `webrd` binary directly from [GitHub Releases](https://github.com/agentex-ai/WebR/releases).)*

### Step 2 — Give Your Agent Web Superpowers

#### Way 1 — Connect Any AI Agent via Local HTTP REST / WebSocket (`webrd`)

Works with **any** agent framework, LLM loop, OpenClaw/MCP adapter, Python, Go, or shell script:

```bash
# 1. Start the 2 MB WebR daemon on localhost
npx @agentex-ai/webr --listen 127.0.0.1:9223 --token dev-secret
```

```bash
# 2. Let your agent open a page, read clean token-compressed prose, and act by meaning:
AUTH="Authorization: Bearer dev-secret"

# Create an isolated session & page (cookies, localStorage, SSRF guard included)
SID=$(curl -s -X POST http://127.0.0.1:9223/v1/sessions -H "$AUTH" | node -pe 'JSON.parse(require("fs").readFileSync(0,"utf8")).session_id')
PID=$(curl -s -X POST http://127.0.0.1:9223/v1/sessions/$SID/pages -H "$AUTH" | node -pe 'JSON.parse(require("fs").readFileSync(0,"utf8")).page_id')

# Open URL and get clean, boilerplate-free reader output (24x fewer LLM tokens!)
curl -s -X POST http://127.0.0.1:9223/v1/pages/$PID/navigate -H "$AUTH" \
  -d '{"url":"https://example.com"}'
curl -s -X POST http://127.0.0.1:9223/v1/pages/$PID/snapshot -H "$AUTH" \
  -d '{"mode":"reader"}'

# Interact by semantic role + accessible name — no brittle CSS selectors or pixel coordinates!
curl -s -X POST http://127.0.0.1:9223/v1/pages/$PID/act -H "$AUTH" \
  -d '{"op":"click","locator":{"role":"link","name":"More information..."}}'
```

*(Also exposes real-time WebSocket JSON-RPC at `ws://127.0.0.1:9223/v1/ws` and Unix Domain Socket mode via `--socket /tmp/webrd.sock` on Linux/macOS.)*

#### Way 2 — Wire Directly Into a Node.js / TypeScript Agent (Zero IPC, Sub-Millisecond)

```ts
import { Engine } from "@agentex-ai/webr";

// Keep one Engine per agent runtime; spawn isolated Sessions per user/task
const engine = new Engine({ blockPrivateIps: true });
const session = engine.newSession();
const page = session.newPage();

// 1. Browse any SSR site or React/Vue SPA
page.navigate("https://example.com");

// 2. Hand your LLM a clean, prompt-injection-filtered snapshot:
//    mode: "reader" (clean article) | "interactive_only" (buttons/inputs/links) | "full"
const view = page.snapshot({ mode: "interactive_only" });

// 3. Execute the LLM's chosen action without guessing CSS selectors or x/y coords
page.act({ op: "fill",  locator: { role: "textbox", name: "Search" }, value: "AI agents" });
page.act({ op: "click", locator: { role: "button",  name: "Submit" } });

// 4. Clean up deterministically (or use `using engine = new Engine()`)
engine.close();
```

#### Way 3 — Wire Directly Into a Python Agent (Zero pip Dependencies)

Grab `libwebr` from [GitHub Releases](https://github.com/agentex-ai/WebR/releases) + [`bindings/python/webr.py`](bindings/python/webr.py):

```python
import webr

with webr.Engine(block_private_ips=True) as engine:
    with engine.new_session() as session:
        with session.new_page() as page:
            page.navigate("https://example.com")
            clean_for_llm = page.snapshot_json(mode="reader")  # 24x token compression, 0% hidden CSS leaks
            page.act({"op": "click", "locator": {"role": "link", "name": "More information..."}})
```

#### What Your LLM Actually Sees (APIR Snapshot Instead of 30 KB of Raw HTML)

Instead of dumping noisy `<div>` soup and hidden prompt injections into your context window, WebR returns compact, actionable **APIR JSON**:

```json
{
  "apir_version": "1.0",
  "page": { "url": "https://shop.example/cart", "title": "Checkout", "dom_epoch": 2 },
  "nodes": [
    { "ref": "n3", "role": "textbox", "name": "Promo Code", "actions": ["fill", "focus"] },
    { "ref": "n4", "role": "button",  "name": "Apply",      "actions": ["click"] },
    { "ref": "n5", "role": "button",  "name": "Place Order","actions": ["click"] }
  ]
}
```

---

## Why AI Agents Switch from Chromium to WebR

| Measured on Linux `x86_64` (Pure Engine, Isolated) | WebR Portable (Zero-Dep) | Lightpanda 1.0 | Moli 1.1 | Playwright (Chromium) | Playwright (Firefox) |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **Composite Agent Score (`webr-bench`, /100)** | **99.9** | 54.0 | 52.4 | 49.9 | 43.3 |
| **Engine On-Disk Footprint** | **2.04 MB** | 74.3 MB (36×) | 114.3 MB (56×) | 290.1 MB (142×) | 321.5 MB (158×) |
| **Engine Peak Memory (RSS)** | **7.66 MB** | 38.7 MB (5×) | 142.5 MB (19×) | 598.2 MB (78×) | 901.7 MB (118×) |
| **Engine Cold Start** | **2.11 ms** (**0.04 ms** in-proc) | 69.2 ms (33×) | 119.6 ms (57×) | 135.8 ms (64×) | 2304.3 ms (1092×) |
| **50-Page Mixed Throughput (SSR + Forms + SPAs)** | **50.8 p/s (50/50 ok)** | 39.3 (20/50) | 21.2 (50/50) | 34.5 (50/50) | 15.8 (50/50) |
| **External-CSS Hidden Prompt-Injection Leak** | **0.0%** | 33.3% | 0.0% | 0.0% | 0.0% |
| **Messy Article Token Compression (`T01`)** | **24.0× (0% boilerplate)** | 3.3× (100% noise) | 3.3× (100% noise) | 3.3× (100% noise) | 3.3× (100% noise) |

> 💡 **Put that in perspective**: On an 8 GB server, a dozen Headless Chromium instances already push RAM to the wall. With WebR, **the exact same RAM comfortably runs hundreds to a thousand isolated agent web sessions**—while cutting LLM input tokens by 90%+ on messy articles.

---

## Pareto Frontier & 14-Runtime Benchmark (`webr-bench`)

We built [**`webr-bench`**](benchmarks/webr-bench/README.md)—an open, deterministic, zero-flake 14-task benchmark covering EN & GB18030 CJK article extraction, external-CSS hidden prompt-injection defense, CSRF login & session replay, dynamic SPAs (`MessageChannel`, TodoMVC, async `fetch`), W3C WebMCP governance, SSRF/challenge safety, and 50-page mixed throughput—and ran **14 isolated competitors** head-to-head on the exact same machine:

- **2025–2026 Non-Chromium Agent Browsers**: `Lightpanda v1.0.10` (Zig+V8), `Obscura v0.2.9` (Rust+V8), `Moli v1.1.35` (Rust+CSS)
- **2026 Agent CLI**: Vercel Labs `agent-browser v0.45.1`
- **Classic Big-3 Browser Engines**: `Playwright (Chromium)`, `Playwright (Firefox)`, `Playwright (WebKit)`
- **Static HTML Extractors**: `Trafilatura`, `Readability+BS4`, `Selectolax`, `HTTPX`

![webr-bench Pareto Frontier: Peak RSS vs Score](benchmarks/webr-bench/results/pareto_rss_vs_score.svg)

![webr-bench 5-Pillar Score Breakdown across 14 Competitors](benchmarks/webr-bench/results/score_breakdown.svg)

👉 Explore every per-task number, latency percentile, and honest trade-off breakdown: [**`webr-bench-report.md`**](benchmarks/webr-bench/results/webr-bench-report.md) · [**`webr-bench-scores.json`**](benchmarks/webr-bench/results/webr-bench-scores.json)

---

## How Does WebR Pull This Off? (6 Agent-First Ideas)

1. **Three-Tier Lazy Execution (`Tier 0 → Tier 1 → Tier 2`)**
   - **Static Pages, Forms, RSS & JSON-LD (Tier 0)**: Never boots a JS VM. Streaming HTML5 parsing + direct HTTP actions finish in single-digit milliseconds.
   - **React / Vue / Dynamic SPAs (Tier 1)**: Automatically detects empty SPA mounts or JS-bound buttons, lazily boots embedded QuickJS-NG, and runs `fetch`, `MutationObserver`, `MessageChannel`, ES modules, and full W3C event bubbling.
   - **CAPTCHAs, Canvas Apps & Auth Popups (Tier 2)**: **Never bypasses CAPTCHAs or access controls.** Detects challenge markers cleanly and returns `WEBR_STATUS_ESCALATION_REQUIRED` with a redacted handoff bundle so a full Chromium browser or human can take over seamlessly.
2. **Built-In 17 KB Quantized AI Reader (Cuts LLM Tokens by 90%+)**
   - Messy modern articles wrap 1 KB of prose inside 30 KB of navbars, cookie modals, and ads (including GB18030/Shift-JIS/EUC-KR CJK sites). WebR embeds a zero-float, 24-feature window-aware quantized GBDT reader ([RFC-0006](docs/rfc/RFC-0006-reader-gbdt-salience.md)) that strips 100% of boilerplate in ~1.2 ms with **100% prose recall** and **24× token compression**.
3. **Stops Invisible Prompt Injections Without a Layout Engine (Min-Style)**
   - Many layout-free headless browsers ignore external stylesheets, letting `.sr-trap { display: none; } "IGNORE PREVIOUS INSTRUCTIONS..."` leak straight into your LLM prompt. WebR's 7-property *Min-Style* CSS engine evaluates same-origin external stylesheets to achieve **0.0% hidden injection leak**—while still recovering legitimate `visibility: visible` buttons nested inside `visibility: hidden` containers.
4. **Secure by Default for Autonomous Fleets**
   - **SSRF IP Pinning** blocks private/loopback/cloud-metadata IPs (`169.254.169.254`) by default across redirects; **Origin-Scoped Identity Relay** injects credentials as `HttpOnly` while redacting secrets from JS and snapshots; **W3C WebMCP** (`document.modelContext`) enforces mandatory confirmation gates on `consequentialHint: true` tools.
5. **Cross-Platform, Zero-Dependency Core**
   - Native backends for **Linux** (`epoll`), **macOS** (`kqueue`, arm64 & x64), and **Windows** (`WSAPoll` + `SRWLOCK` + Windows System Root CA Store). Static trimmed Mbed TLS 3.6.8 + `miniz` means zero external `libcurl` or OpenSSL dependencies.
6. **Clean Tier-2 Boundary (When to Still Use Chromium)**
   - ✅ **Use WebR for**: High-concurrency web reading & RAG, authenticated form workflows, standard React/Vue/SSR apps, prompt-injection-hardened pipelines, token-sensitive LLM loops, and ultra-lightweight container/edge/AIOS deployments.
   - 🧭 **Escalate to Chromium (via WebR Tier-2 Handoff) for**: Visual screenshots/pixel diffs, PDF rendering, Canvas/WebGL/WebGPU apps (Figma, games, whiteboards), heavy compute-bound JS needing V8 JIT, or interactive CAPTCHA verification.

---

## Advanced: Native SDK Embedding & Build from Source

Need to embed `libwebr` directly into **C11, C++17, Rust, Go (`purego`, `CGO_ENABLED=0`), or Python**, or compile WebR from source?

- **In-Process Embedding Examples (5 Languages)**: See [**`examples/README.md`**](examples/README.md) for copy-paste examples using only the single self-contained shared library (`libwebr.so` / `libwebr.dylib` / `webr.dll`, no `webrd` binary needed).

<details>
<summary><strong>Build from Source (Linux · macOS · Windows) &amp; CI / Release Workflows</strong></summary>

### Linux / macOS
```bash
# Fetch pinned third-party sources (Lexbor, QuickJS-NG, yyjson, Mbed TLS, miniz)
./scripts/fetch_deps.sh --portable

# Build zero-dependency portable profile (Linux: 2.04 MiB stripped; macOS: arm64 / x86_64)
cmake -S . -B build-portable -DCMAKE_BUILD_TYPE=Release -DWEBR_PROFILE=portable
cmake --build build-portable -j
ctest --test-dir build-portable --output-on-failure
```

### Windows (MSVC x64 + Ninja)
```powershell
# Run from "x64 Native Tools Command Prompt for VS 2022" (or after VsDevCmd.bat -arch=x64)
powershell -ExecutionPolicy Bypass -File scripts\fetch_deps.ps1 -Portable
cmake -S . -B build-win -G Ninja -DCMAKE_BUILD_TYPE=Release -DWEBR_PROFILE=portable
cmake --build build-win
ctest --test-dir build-win --output-on-failure
```

*(Omit `-DWEBR_PROFILE=portable` on Linux/macOS for the 1.88 MiB `minimal` build; add `-DWEBR_BUILD_NODE_ADDON=ON` after `--all`/`-All` to also build `webr_addon.node`; pass `-DWEBR_ENABLE_SANITIZERS=ON` on Linux for ASan+UBSan+LSan.)*

### GitHub Actions CI & Automated Releases
- **CI**: [`.github/workflows/ci.yml`](.github/workflows/ci.yml) runs 9/9 CTest, `webrd --self-test`, Python `ctypes` & npm Node-API smoke tests, ABI symbol checks, and Linux ASan+UBSan+LSan across `ubuntu-22.04`, `macos-14`, and `windows-2022`.
- **Release & npm Publish**: [`.github/workflows/release.yml`](.github/workflows/release.yml) automatically builds, tests, strips, packages split GitHub Release archives (**`webrd-*`** + **`libwebr-*`** + `SHA256SUMS.txt`), and publishes **`@agentex-ai/webr`** + all 4 platform npm packages (`@agentex-ai/webr-{linux-x64,darwin-arm64,darwin-x64,win32-x64}`) on `v*` tags or manual `workflow_dispatch`.

</details>

---

## Repository Map

- **npm Package (`@agentex-ai/webr`)**: [**`npm/webr/`**](npm/webr/) · [Platform Packages](npm/platforms/) · [Staging Script](scripts/stage_npm_packages.mjs)
- **Multi-Browser Agent Benchmark (`webr-bench`)**: [**`benchmarks/webr-bench/`**](benchmarks/webr-bench/README.md) · [14-Competitor Report](benchmarks/webr-bench/results/webr-bench-report.md)
- **Architecture Specifications (RFC-0001 – RFC-0006)**: [**`docs/rfc/README.md`**](docs/rfc/README.md) · [Roadmap](docs/ROADMAP.md) · [Engineering Checklist](docs/CHECKLIST.md)
- **Public C11 ABI & Embedding Examples**: [`include/webr/webr.h`](include/webr/webr.h) (31 exported symbols) · [**`examples/`**](examples/README.md) · [`examples/aios_host_example.c`](examples/aios_host_example.c)
- **Language Bindings**: [Node.js / TS (`@agentex-ai/webr`)](npm/webr/) · [Python (`ctypes`)](bindings/python/) · [Go (`purego`, `CGO_ENABLED=0`)](bindings/go/webr/) · [Rust (`webr-sys`)](bindings/rust/webr-sys/)
- **Verification & Tooling**: [Differential Oracle](tests/diff/diff_oracle.py) · [5 libFuzzer/ASan Harnesses](tests/fuzz/) · [GBDT Reader Trainer](scripts/train_reader_gbdt.py)
