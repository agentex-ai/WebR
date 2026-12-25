"use strict";

/**
 * Ergonomic Node.js wrapper for WebR (libwebr C11 ABI v1.0) built over the
 * native C11 N-API addon (`webr_addon.c`).
 *
 * Manages deterministic reverse-order teardown (Page -> Session -> Engine) on
 * `.close()` / `.destroy()` / `using` (`Symbol.dispose`), while the C addon's
 * ref-tracked finalizers also guarantee safe cleanup on garbage collection.
 */

const fs = require("fs");
const path = require("path");

/** Unified WebR status codes matching `webr_status_t` in `include/webr/webr.h`. */
const Status = Object.freeze({
  OK: 0,
  ERR_INVALID_ARG: 1,
  ERR_OOM: 2,
  ERR_RESOURCE_LIMIT: 3,
  ERR_TIMEOUT: 4,
  ERR_CANCELLED: 5,
  ERR_NETWORK: 6,
  ERR_SSRF_BLOCKED: 7,
  ERR_POLICY_DENIED: 8,
  ERR_STALE_NODE: 9,
  ERR_NOT_FOUND: 10,
  ERR_AMBIGUOUS_TARGET: 11,
  ERR_NOT_VISIBLE: 12,
  ERR_DISABLED: 13,
  ERR_JS_EXCEPTION: 14,
  STATUS_CONFIRMATION_REQ: 15,
  STATUS_ESCALATION_REQUIRED: 16,
  ERR_INTERNAL: 255,
});

/** Execution tier scheduling policy matching `webr_tier_policy_t`. */
const TierPolicy = Object.freeze({
  AUTO: 0,
  ZERO_ONLY: 1,
  FORCE_JS: 2,
});

/** Standardized Tier-2 escalation reasons matching `webr_escalation_reason_t`. */
const EscalationReason = Object.freeze({
  NONE: 0,
  CHALLENGE: 1,
  CANVAS_UI: 2,
  AUTH_POPUP: 3,
  MISSING_API: 4,
  JS_CRASH: 5,
});

let _cachedAddon = null;

function _loadNativeAddon() {
  if (_cachedAddon) {
    return _cachedAddon;
  }

  const candidates = [];
  if (process.env.WEBR_NODE_ADDON_PATH) {
    candidates.push(process.env.WEBR_NODE_ADDON_PATH);
  }
  candidates.push(
    path.join(__dirname, "build", "Release", "webr_addon.node"),
    path.join(__dirname, "build", "Debug", "webr_addon.node"),
    path.join(__dirname, "webr_addon.node")
  );

  let lastErr = null;
  for (const cand of candidates) {
    if (fs.existsSync(cand)) {
      try {
        _cachedAddon = require(cand);
        return _cachedAddon;
      } catch (err) {
        lastErr = err;
      }
    }
  }

  const tried = candidates.join(", ");
  const msg =
    `Unable to load native WebR N-API addon (searched: ${tried}). ` +
    "Build it first via `npm run build:linux` inside bindings/node/." +
    (lastErr ? ` Last error: ${lastErr.message}` : "");
  const err = new Error(msg);
  err.code = "WEBR_ADDON_NOT_FOUND";
  throw err;
}

function _toJsonString(value) {
  if (typeof value === "string") {
    return value;
  }
  if (Buffer.isBuffer(value)) {
    return value.toString("utf8");
  }
  return JSON.stringify(value);
}

/**
 * Optionally pre-load a specific `libwebr.so` / `libwebr.dylib` / `webr.dll`.
 * @param {string} [libPath]
 * @returns {string} Resolved library path.
 */
function loadLibrary(libPath) {
  return _loadNativeAddon().loadLibrary(libPath);
}

/**
 * Return the version string reported by `webr_version_string()`.
 * @returns {string}
 */
function version() {
  return _loadNativeAddon().version();
}

/**
 * Owns a `webr_page_t*` handle.
 */
class Page {
  /**
   * @param {Session} session
   */
  constructor(session) {
    if (!(session instanceof Session)) {
      throw new TypeError("Page constructor requires a Session instance");
    }
    this._addon = session._addon;
    this._session = session;
    this._handle = this._addon.createPage(session._requireHandle());
    session._pages.add(this);
  }

  get closed() {
    return this._handle === null;
  }

  _requireHandle() {
    if (this._handle === null) {
      throw new Error("WebR Page is already closed");
    }
    return this._handle;
  }

  /**
   * Load offline HTML directly into the page without network I/O.
   * @param {string|Buffer} html
   * @param {string} [baseUrl="about:blank"]
   */
  loadHtml(html, baseUrl = "about:blank") {
    const str = Buffer.isBuffer(html) ? html.toString("utf8") : String(html);
    this._addon.loadHtml(this._requireHandle(), str, baseUrl);
  }

  /**
   * Navigate to a URL over HTTP/HTTPS.
   * @param {string} url
   * @param {object} [options]
   */
  navigate(url, options) {
    this._addon.navigate(this._requireHandle(), String(url), options);
  }

  /**
   * Capture APIR v1 JSON snapshot as a raw UTF-8 string.
   * @param {object} [options]
   * @returns {string}
   */
  snapshotJson(options) {
    return this._addon.snapshotJson(this._requireHandle(), options);
  }

  /**
   * Capture and parse APIR v1 snapshot as a JS object.
   * @param {object} [options]
   * @returns {object}
   */
  snapshot(options) {
    return JSON.parse(this.snapshotJson(options));
  }

  /**
   * Execute a renderless action (JSON string or object) and return raw result JSON.
   * @param {string|object|Buffer} action
   * @returns {string}
   */
  actJson(action) {
    return this._addon.actJson(this._requireHandle(), _toJsonString(action));
  }

  /**
   * Execute a renderless action and parse the JSON response.
   * @param {string|object|Buffer} action
   * @returns {object}
   */
  act(action) {
    return JSON.parse(this.actJson(action));
  }

  /**
   * Invoke a page-registered W3C WebMCP tool.
   * @param {string} toolName
   * @param {string|object} [args="{}"]
   * @param {boolean} [allowConsequential=false]
   * @returns {string}
   */
  callTool(toolName, args = "{}", allowConsequential = false) {
    return this._addon.callTool(
      this._requireHandle(),
      String(toolName),
      _toJsonString(args),
      Boolean(allowConsequential)
    );
  }

  /**
   * Evaluate controlled JavaScript inside the page's Tier 1 QuickJS-NG context.
   * @param {string|Buffer} script
   * @returns {string} JSON-encoded evaluation result.
   */
  evalJs(script) {
    const src = Buffer.isBuffer(script) ? script.toString("utf8") : String(script);
    return this._addon.evalJs(this._requireHandle(), src);
  }

  /**
   * Export Tier-2 escalation handoff bundle JSON.
   * @param {boolean} [includeSecrets=false]
   * @returns {string}
   */
  exportHandoff(includeSecrets = false) {
    return this._addon.exportHandoff(this._requireHandle(), Boolean(includeSecrets));
  }

  close() {
    if (this._handle !== null) {
      const h = this._handle;
      this._handle = null;
      if (this._session) {
        this._session._pages.delete(this);
      }
      this._addon.destroyPage(h);
    }
  }

  destroy() {
    this.close();
  }
}

/**
 * Owns a `webr_session_t*` handle (isolated cookies, storage, epoll loop).
 */
class Session {
  /**
   * @param {Engine} engine
   */
  constructor(engine) {
    if (!(engine instanceof Engine)) {
      throw new TypeError("Session constructor requires an Engine instance");
    }
    this._addon = engine._addon;
    this._engine = engine;
    this._pages = new Set();
    this._handle = this._addon.createSession(engine._requireHandle());
    engine._sessions.add(this);
  }

  get closed() {
    return this._handle === null;
  }

  _requireHandle() {
    if (this._handle === null) {
      throw new Error("WebR Session is already closed");
    }
    return this._handle;
  }

  newPage() {
    return new Page(this);
  }

  createPage() {
    return this.newPage();
  }

  cancel() {
    this._addon.sessionCancel(this._requireHandle());
  }

  exportState(includeSecrets = false) {
    return this._addon.sessionExportState(this._requireHandle(), Boolean(includeSecrets));
  }

  importState(state) {
    this._addon.sessionImportState(this._requireHandle(), _toJsonString(state));
  }

  addIdentityGrant(grant) {
    this._addon.sessionAddIdentityGrant(this._requireHandle(), _toJsonString(grant));
  }

  lastError() {
    return this._addon.sessionLastError(this._requireHandle());
  }

  close() {
    if (this._handle !== null) {
      for (const page of Array.from(this._pages)) {
        page.close();
      }
      const h = this._handle;
      this._handle = null;
      if (this._engine) {
        this._engine._sessions.delete(this);
      }
      this._addon.destroySession(h);
    }
  }

  destroy() {
    this.close();
  }
}

/**
 * Owns a `webr_engine_t*` handle.
 */
class Engine {
  /**
   * @param {object} [options]
   * @param {string} [options.libPath]
   * @param {string} [options.userAgent]
   * @param {string} [options.caBundlePath]
   * @param {string} [options.proxyUrl]
   * @param {boolean} [options.blockPrivateIps=true]
   * @param {number} [options.defaultJsMemLimit]
   * @param {number} [options.defaultDocMemLimit]
   * @param {number} [options.defaultTimeoutMs]
   */
  constructor(options = {}) {
    this._addon = _loadNativeAddon();
    if (options && options.libPath) {
      this._addon.loadLibrary(options.libPath);
    }
    this._sessions = new Set();
    this._handle = this._addon.createEngine(options);
  }

  get version() {
    return this._addon.version();
  }

  get closed() {
    return this._handle === null;
  }

  _requireHandle() {
    if (this._handle === null) {
      throw new Error("WebR Engine is already closed");
    }
    return this._handle;
  }

  newSession() {
    return new Session(this);
  }

  createSession() {
    return this.newSession();
  }

  close() {
    if (this._handle !== null) {
      for (const session of Array.from(this._sessions)) {
        session.close();
      }
      const h = this._handle;
      this._handle = null;
      this._addon.destroyEngine(h);
    }
  }

  destroy() {
    this.close();
  }
}

if (typeof Symbol.dispose === "symbol") {
  Engine.prototype[Symbol.dispose] = Engine.prototype.close;
  Session.prototype[Symbol.dispose] = Session.prototype.close;
  Page.prototype[Symbol.dispose] = Page.prototype.close;
}

module.exports = {
  Status,
  TierPolicy,
  EscalationReason,
  loadLibrary,
  version,
  Engine,
  Session,
  Page,
};
