---
name: webr
description: Use WebR — a 2 MB pure-C11 renderless Micro Web Runtime — to browse websites, extract boilerplate-free articles (24x fewer LLM tokens), defeat hidden CSS prompt injections (0% leak), keep authenticated sessions, execute React/Vue SPAs, and run semantic click/fill actions without launching Chromium.
---

# WebR Agent Skill

Use **WebR** as your default lightweight web runtime for reading pages, filling forms, maintaining cookies/sessions, and interacting with standard SSR or React/Vue SPAs. It uses ~7.7 MB RAM and starts in ~2 ms instead of launching a 300 MB / 600 MB-RAM Chromium browser.

## 1. When to Use WebR vs Full Browser

- **Use WebR** for: web reading & RAG, multi-step form/login workflows, dynamic SPAs (`fetch`, `MutationObserver`, ES modules), structured data / JSON-LD / RSS extraction, WebMCP tool calls, and high-concurrency browsing.
- **Escalate to a full browser (Chromium/Playwright)** when: you need visual screenshots/pixel diffs, PDF rendering, Canvas/WebGL apps, or WebR returns `WEBR_STATUS_ESCALATION_REQUIRED` (e.g., CAPTCHA or interactive auth popup). **Never bypass CAPTCHAs or access controls.**

## 2. One-Command Installation (Zero Compilation)

Supports **Linux (`x64`)**, **macOS (`arm64` / `x64`)**, and **Windows (`x64`)**.

1. Check if `webrd` is already installed:
   ```bash
   webrd --version
   ```
2. If missing, install via npm (recommended — ships prebuilt ~2 MB `webrd` CLI + zero-compile Node-API v8 SDK):
   ```bash
   npm install -g @agentex-ai/webr
   webrd --self-test
   ```
   Or run without global install via `npx @agentex-ai/webr --self-test`.
   If Node.js is unavailable, download the standalone 2 MB `webrd-<ver>-<platform>` archive from:
   `https://github.com/agentex-ai/WebR/releases/latest`

## 3. Running WebR as a Local Agent Service (`webrd`)

Start the daemon bound to localhost with a Bearer token (or a `chmod 0600` Unix socket on Linux/macOS):

```bash
# TCP loopback (Linux / macOS / Windows)
export WEBRD_TOKEN="$(openssl rand -hex 16 2>/dev/null || echo dev-local-token)"
webrd --listen 127.0.0.1:9223 --token-env WEBRD_TOKEN

# Or Unix Domain Socket (Linux / macOS, no token needed)
webrd --socket /tmp/webrd.sock
```

### HTTP REST API Cheat Sheet

Pass `-H "Authorization: Bearer $WEBRD_TOKEN"` on TCP requests (except `/v1/health`):

| Operation | Method & Path | JSON Body / Notes |
| :--- | :--- | :--- |
| Health check | `GET /v1/health` | Returns status, version, profile |
| Create session | `POST /v1/sessions` | Returns `{"session_id":"s1"}` (isolated cookies/storage) |
| Export/Import state | `GET`/`POST /v1/sessions/{sid}/state` | Persist & restore session cookies/localStorage |
| Create page | `POST /v1/sessions/{sid}/pages` | Returns `{"page_id":"p1"}` |
| Navigate URL | `POST /v1/pages/{pid}/navigate` | `{"url":"https://...","return_snapshot":true}` |
| Semantic snapshot | `POST /v1/pages/{pid}/snapshot` | `{"mode":"reader"\|"interactive_only"\|"full","since_epoch":0}` |
| Semantic action | `POST /v1/pages/{pid}/act` | `{"op":"click"\|"fill"\|"select"\|"check"\|"submit","locator":{...},"value":"..."}` |
| Call WebMCP tool | `POST /v1/pages/{pid}/tools/{name}` | `{"arguments":{...},"allow_consequential":false}` |
| Evaluate JS | `POST /v1/pages/{pid}/eval` | `{"script":"document.title"}` |
| WebSocket RPC | `GET /v1/ws` | JSON-RPC methods: `page.navigate`, `page.snapshot`, `page.act`, etc. |
| Close page/session | `DELETE /v1/pages/{pid}` / `/v1/sessions/{sid}` | Releases memory immediately |

## 4. Choosing Snapshot Modes (Save 90%+ Context Tokens)

Always choose the narrowest snapshot mode for your task:

- **`"mode": "reader"`** — Best for reading articles, docs, news, and RAG. Runs WebR's 17 KB quantized GBDT reader to strip navbars, cookie banners, and boilerplate (~24× token compression, 100% prose recall).
- **`"mode": "interactive_only"`** — Best for clicking buttons, filling forms, and navigating menus. Returns only interactive semantic nodes (`ref`, `role`, `name`, `actions`, `states`).
- **`"mode": "full"`** — Full APIR semantic tree (still strips `display:none` / `visibility:hidden` / `opacity:0` hidden CSS prompt injections).
- **`"since_epoch": <last_dom_epoch>`** — Delta snapshot returning only DOM changes since your last step.

## 5. Executing Reliable Semantic Actions

Target elements by **`ref`** from the latest snapshot (fastest, unambiguous) or by **`role` + `name`** — avoid guessing brittle CSS selectors or x/y coordinates:

```json
{"op": "fill",  "locator": {"role": "textbox", "name": "Search"}, "value": "WebR"}
{"op": "click", "locator": {"ref": "n4"}}
```

If an action returns `WEBR_ERR_STALE_NODE`, take a fresh snapshot and retry with the updated `ref`.

## 6. Direct In-Process Embedding (Optional — Zero IPC)

- **Node.js / TypeScript** (`npm install @agentex-ai/webr`):
  ```ts
  import { Engine } from "@agentex-ai/webr";
  const engine = new Engine({ blockPrivateIps: true });
  try {
    const page = engine.newSession().newPage();
    page.navigate("https://example.com");
    console.log(page.snapshot({ mode: "reader" }));
  } finally {
    engine.close();
  }
  ```
- **Python** (`bindings/python/webr.py` + `libwebr` shared library, zero pip deps) & **Go** (`bindings/go/webr`, `purego`, `CGO_ENABLED=0`) are also available in the repository under `examples/`.

## 7. Security & Safety Guardrails

- **SSRF Protection (`block_private_ips=true` by default)**: Never disable private-IP blocking when fetching untrusted URLs.
- **Consequential WebMCP Tools**: If `call_tool` returns `WEBR_STATUS_CONFIRMATION_REQ`, ask the user for explicit confirmation before retrying with `allow_consequential: true`.
- **Tier-2 Escalation**: If navigation/action returns `WEBR_STATUS_ESCALATION_REQUIRED`, report the escalation reason (e.g., CAPTCHA or Canvas UI) and hand off to a full browser or the user rather than attempting to bypass it.
