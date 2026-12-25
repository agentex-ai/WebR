---
name: webr
description: Use WebR (2 MB pure-C11 renderless Micro Web Runtime) to read articles cleanly, run React/Vue SPAs, keep sessions, and execute semantic click/fill actions without launching Chromium.
---

# WebR Agent Skill

Use **WebR** (`webrd`) instead of Chromium for web reading, RAG, forms, login sessions, dynamic SPAs, and WebMCP tools (~7.7 MB RAM, ~2 ms cold start, 0% hidden CSS prompt-injection leak).

## 1. Install & Start (Zero Compilation)

Check `webrd --version`. If missing, install prebuilt binaries (Linux/macOS/Windows):
```bash
npm install -g @agentex-ai/webr && webrd --self-test   # or download `webrd-*` from GitHub Releases
```
Start locally on TCP (`webrd --listen 127.0.0.1:9223 --token-env WEBRD_TOKEN`) or Unix socket (`webrd --socket /tmp/webrd.sock`).

## 2. HTTP REST API (`webrd`)

Send `Authorization: Bearer <token>` on TCP requests (except `/v1/health`). Reuse one session/page across steps; prefer a short Python (`urllib`) / Node (`fetch`) script over escaped `curl -d` strings to avoid shell JSON quoting errors and reduce tool turns.

| Action | Method & Path | JSON Body / Response |
| :--- | :--- | :--- |
| Health | `GET /v1/health` | Status & version |
| Create session | `POST /v1/sessions` | `{}` → `{"session_id":"s_1"}` |
| Create page | `POST /v1/sessions/{sid}/pages` | `{}` → `{"page_id":"p_1"}` |
| Navigate | `POST /v1/pages/{pid}/navigate` | `{"url":"https://...","return_snapshot":false}` |
| Snapshot | `POST /v1/pages/{pid}/snapshot` | `{"mode":"reader"\|"interactive_only"\|"full","since_epoch":0}` |
| Semantic act | `POST /v1/pages/{pid}/act` | `{"op":"click"\|"fill"\|"select"\|"check"\|"submit","locator":{...},"value":"..."}` |
| WebMCP tool | `POST /v1/pages/{pid}/tools/{name}` | `{"arguments":{...},"allow_consequential":false}` |
| Eval JS | `POST /v1/pages/{pid}/eval` | `{"script":"..."}` |
| State / Close | `GET`/`POST /v1/sessions/{sid}/state` · `DELETE /v1/pages/{pid}` · `DELETE /v1/sessions/{sid}` | Persist cookies/storage or free resources |

## 3. Token-Efficient Snapshots & Locators

- Keep `"return_snapshot": false` on `/navigate`, then call `/snapshot` with the narrowest mode:
  - **Articles / RAG**: `"mode": "reader"` — extract **only `.reader` (`title`, `body_markdown`)** and drop `.nodes` (~24× fewer tokens, 0% boilerplate).
  - **Clicking / Forms / SPAs**: `"mode": "interactive_only"` (use `"full"` only when you need non-interactive text/WebMCP `tools` list).
- **Locators**: Target by `"locator": {"ref": "n4"}` from the latest snapshot (or `{"role": "textbox", "name": "Search"}`). On `WEBR_ERR_STALE_NODE`, re-snapshot and retry.

## 4. Safety & Escalation Rules

- **SSRF**: Keep default `block_private_ips=true` for untrusted URLs.
- **WebMCP Confirmation Gate**: Never pass `"allow_consequential": true` without explicit user approval. On HTTP 409 `CONFIRMATION_REQUIRED`, stop and ask the user.
- **Tier-2 Escalation**: On HTTP 409 `ESCALATION_REQUIRED` (CAPTCHA, Canvas/WebGL, auth popup), **never bypass**—report the reason and hand off to a full browser or the user.

*(For direct in-process Node/Python/Go/Rust/C11 embedding, see `examples/README.md` in `agentex-ai/WebR`.)*
