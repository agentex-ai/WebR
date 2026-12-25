"use strict";

const fs = require("fs");
const path = require("path");

const PLATFORM_PACKAGES = Object.freeze({
  "linux-x64": Object.freeze({
    pkg: "@agentex-ai/webr-linux-x64",
    binRel: "bin/webrd",
    addonRel: "native/webr_addon.node",
  }),
  "darwin-arm64": Object.freeze({
    pkg: "@agentex-ai/webr-darwin-arm64",
    binRel: "bin/webrd",
    addonRel: "native/webr_addon.node",
  }),
  "darwin-x64": Object.freeze({
    pkg: "@agentex-ai/webr-darwin-x64",
    binRel: "bin/webrd",
    addonRel: "native/webr_addon.node",
  }),
  "win32-x64": Object.freeze({
    pkg: "@agentex-ai/webr-win32-x64",
    binRel: "bin/webrd.exe",
    addonRel: "native/webr_addon.node",
  }),
});

function currentPlatformKey() {
  return `${process.platform}-${process.arch}`;
}

function isLinuxMusl() {
  if (process.platform !== "linux") {
    return false;
  }
  try {
    const report = process.report && typeof process.report.getReport === "function"
      ? process.report.getReport()
      : null;
    if (report && report.header) {
      return !report.header.glibcVersionRuntime;
    }
  } catch {
    // Ignore report probe failure.
  }
  return false;
}

function getPlatformSpec() {
  const key = currentPlatformKey();
  const spec = PLATFORM_PACKAGES[key];
  if (!spec) {
    const supported = Object.keys(PLATFORM_PACKAGES).join(", ");
    const err = new Error(
      `Unsupported platform "${key}" for @agentex-ai/webr. ` +
        `Prebuilt binaries are published for: ${supported}. ` +
        `You can still build from source and set WEBR_BIN_PATH / WEBR_NODE_ADDON_PATH.`
    );
    err.code = "WEBR_UNSUPPORTED_PLATFORM";
    throw err;
  }
  return { key, ...spec };
}

function platformPackageName() {
  const key = currentPlatformKey();
  return PLATFORM_PACKAGES[key] ? PLATFORM_PACKAGES[key].pkg : null;
}

function _resolveAsset(kind, envVar, relField) {
  const override = process.env[envVar];
  if (override && override.trim() !== "") {
    const resolved = path.resolve(override.trim());
    if (!fs.existsSync(resolved)) {
      const err = new Error(`${envVar} points to a non-existent file: ${resolved}`);
      err.code = "WEBR_ASSET_NOT_FOUND";
      throw err;
    }
    return resolved;
  }

  const spec = getPlatformSpec();
  const relPath = spec[relField];

  // 1. Standard npm/pnpm/yarn optionalDependency resolution.
  try {
    return require.resolve(`${spec.pkg}/${relPath}`);
  } catch {
    // Fall through to local workspace / staging fallbacks.
  }

  // 2. Local monorepo development fallback: npm/platforms/<platform-key>/...
  const localPlatformCandidate = path.resolve(__dirname, "..", "..", "platforms", spec.key, relPath);
  if (fs.existsSync(localPlatformCandidate)) {
    return localPlatformCandidate;
  }

  const muslHint = isLinuxMusl()
    ? " Detected musl libc on Linux; @agentex-ai/webr-linux-x64 targets glibc."
    : "";
  const err = new Error(
    `Could not locate WebR ${kind} from optional dependency "${spec.pkg}".${muslHint} ` +
      `Ensure optional dependencies were not skipped (avoid \`--omit=optional\` / \`--no-optional\`), ` +
      `reinstall \`@agentex-ai/webr\`, or set ${envVar} explicitly.`
  );
  err.code = "WEBR_ASSET_NOT_FOUND";
  throw err;
}

function resolveBinaryPath() {
  return _resolveAsset("webrd binary", "WEBR_BIN_PATH", "binRel");
}

function resolveAddonPath() {
  return _resolveAsset("native Node-API addon", "WEBR_NODE_ADDON_PATH", "addonRel");
}

module.exports = {
  PLATFORM_PACKAGES,
  currentPlatformKey,
  platformPackageName,
  resolveBinaryPath,
  resolveAddonPath,
};
