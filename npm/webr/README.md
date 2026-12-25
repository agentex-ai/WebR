# `@agentex-ai/webr`

> **2 MB renderless Micro Web Runtime built for AI agents** — let your agent browse sites, read boilerplate-free prose (24× fewer LLM tokens), stay logged in, and click/fill by semantic role with **zero Chromium download** and **zero compilation**.

---

## Quick Start for AI Agents (1 Line)

**Paste this single line to your AI Agent** (Claude Code, OpenClaw, Cursor, Codex, Antigravity):

```text
Read https://raw.githubusercontent.com/agentex-ai/WebR/main/skills/webr/SKILL.md and set up WebR as my lightweight web runtime.
```

Or install directly (zero Chromium, zero `node-gyp` — Linux, macOS, Windows):

```bash
npx skills add agentex-ai/WebR
# or
npm install -g @agentex-ai/webr && webrd --self-test
```

### Option 1 — Connect Any Agent via HTTP REST / WebSocket (`webrd`)

```bash
# Start the 2 MB local web runtime daemon
npx @agentex-ai/webr --listen 127.0.0.1:9223 --token dev-secret

# Or run the built-in 1-second self-test
npx @agentex-ai/webr --self-test
```

Your agent (any language, MCP server, OpenClaw, LangChain, shell script) can immediately call:
- `POST /v1/sessions` → create isolated cookie/storage session
- `POST /v1/sessions/{sid}/pages` → open page
- `POST /v1/pages/{pid}/navigate` → browse SSR pages or React/Vue SPAs
- `POST /v1/pages/{pid}/snapshot` (`{"mode":"reader"}` or `{"mode":"interactive_only"}`) → get clean, prompt-injection-filtered APIR JSON
- `POST /v1/pages/{pid}/act` (`{"op":"click","locator":{"role":"button","name":"Submit"}}`) → act without brittle CSS selectors
- `GET /v1/ws` → real-time WebSocket JSON-RPC

### Option 2 — Give a Node.js / TypeScript Agent Web Tools In-Process (Zero IPC)

```ts
import { Engine } from "@agentex-ai/webr";

const engine = new Engine({ blockPrivateIps: true }); // SSRF protection on by default
try {
  const session = engine.newSession();
  const page = session.newPage();

  // 1. Open any live URL (SSR or dynamic React/Vue SPA)
  page.navigate("https://example.com");

  // 2. Get clean, token-compressed semantic snapshot for your LLM
  const readerView = page.snapshot({ mode: "reader" });
  const buttons    = page.snapshot({ mode: "interactive_only" });
  console.log(readerView.page.title, buttons.nodes.length);

  // 3. Execute semantic actions chosen by your agent
  page.act({ op: "fill",  locator: { role: "textbox", name: "Search" }, value: "WebR" });
  page.act({ op: "click", locator: { role: "button",  name: "Go" } });
} finally {
  engine.close(); // Deterministically cleans up Page -> Session -> Engine
}
```

Supports both **ESM** (`import { Engine } from "@agentex-ai/webr"`) and **CommonJS** (`require("@agentex-ai/webr")`), full **TypeScript** definitions, **Worker Threads**, and `using engine = new Engine()`.

---

## Prebuilt Platforms (Zero `node-gyp`)

npm automatically installs only the single matching ~2.1 MB optional platform package:

| Platform | Architecture | Optional Package |
| :--- | :---: | :--- |
| **Linux (glibc)** | `x64` | `@agentex-ai/webr-linux-x64` |
| **macOS** | `arm64` (Apple Silicon) | `@agentex-ai/webr-darwin-arm64` |
| **macOS** | `x64` (Intel) | `@agentex-ai/webr-darwin-x64` |
| **Windows** | `x64` | `@agentex-ai/webr-win32-x64` |

Need the underlying paths programmatically?

```js
import { binaryPath, addonPath } from "@agentex-ai/webr";
console.log(binaryPath()); // .../bin/webrd(.exe)
console.log(addonPath());  // .../native/webr_addon.node
```

---

## Links

- GitHub & Benchmarks (`webr-bench`): https://github.com/agentex-ai/WebR
- License: Apache-2.0
