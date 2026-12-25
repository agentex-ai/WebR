"use strict";

/**
 * @agentex-ai/webr — Node.js in-process native SDK & CLI runtime for WebR.
 *
 * Wraps the prebuilt self-contained Node-API v8 native addon shipped in the
 * matching `@agentex-ai/webr-<os>-<arch>` optionalDependency package.
 */

const {
  platformPackageName,
  resolveAddonPath,
  resolveBinaryPath,
} = require("./platform.cjs");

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
let _cachedAddonPath = null;

function _loadNativeAddon() {
  if (_cachedAddon) {
    return _cachedAddon;
  }
  const resolved = resolveAddonPath();
  _cachedAddon = require(resolved);
  _cachedAddonPath = resolved;
  return _cachedAddon;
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

/** Return the resolved filesystem path to the prebuilt `webrd` / `webrd.exe` executable. */
function binaryPath() {
  return resolveBinaryPath();
}

/** Return the resolved filesystem path to the prebuilt `webr_addon.node` native module. */
function addonPath() {
  if (_cachedAddonPath) {
    return _cachedAddonPath;
  }
  return resolveAddonPath();
}

/** Optionally pre-load a specific `libwebr` shared library (no-op for statically linked prebuilds). */
function loadLibrary(libPath) {
  return _loadNativeAddon().loadLibrary(libPath);
}

/** Return the WebR runtime version string reported by `webr_version_string()`. */
function version() {
  return _loadNativeAddon().version();
}

class Page {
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

  loadHtml(html, baseUrl = "about:blank") {
    const str = Buffer.isBuffer(html) ? html.toString("utf8") : String(html);
    this._addon.loadHtml(this._requireHandle(), str, baseUrl);
  }

  navigate(url, options) {
    this._addon.navigate(this._requireHandle(), String(url), options);
  }

  snapshotJson(options) {
    return this._addon.snapshotJson(this._requireHandle(), options);
  }

  snapshot(options) {
    return JSON.parse(this.snapshotJson(options));
  }

  actJson(action) {
    return this._addon.actJson(this._requireHandle(), _toJsonString(action));
  }

  act(action) {
    return JSON.parse(this.actJson(action));
  }

  callTool(toolName, args = "{}", allowConsequential = false) {
    return this._addon.callTool(
      this._requireHandle(),
      String(toolName),
      _toJsonString(args),
      Boolean(allowConsequential)
    );
  }

  evalJs(script) {
    const src = Buffer.isBuffer(script) ? script.toString("utf8") : String(script);
    return this._addon.evalJs(this._requireHandle(), src);
  }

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

class Session {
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

class Engine {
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
  Engine,
  Session,
  Page,
  version,
  loadLibrary,
  binaryPath,
  addonPath,
  platformPackageName,
};
