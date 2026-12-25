#!/usr/bin/env node
/**
 * Stages publish-ready npm packages for `@agentex-ai/webr` and its platform
 * optionalDependencies (`@agentex-ai/webr-{linux-x64,darwin-arm64,darwin-x64,win32-x64}`).
 *
 * Usage:
 *   node scripts/stage_npm_packages.mjs \
 *     --version v0.1.0 \
 *     --input-dir npm-binaries \
 *     --out-dir dist-npm \
 *     [--only win32-x64]
 *
 * Expected `--input-dir` layout (produced by CI build matrix or local build):
 *   <input-dir>/
 *     linux-x64/    webrd       webr_addon.node
 *     darwin-arm64/ webrd       webr_addon.node
 *     darwin-x64/   webrd       webr_addon.node
 *     win32-x64/    webrd.exe   webr_addon.node
 */

import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const REPO_ROOT = path.resolve(__dirname, "..");

const PLATFORMS = [
  { key: "linux-x64", pkg: "@agentex-ai/webr-linux-x64", bin: "webrd", label: "Linux x64 (glibc)" },
  { key: "darwin-arm64", pkg: "@agentex-ai/webr-darwin-arm64", bin: "webrd", label: "macOS arm64 (Apple Silicon)" },
  { key: "darwin-x64", pkg: "@agentex-ai/webr-darwin-x64", bin: "webrd", label: "macOS x64 (Intel)" },
  { key: "win32-x64", pkg: "@agentex-ai/webr-win32-x64", bin: "webrd.exe", label: "Windows x64" },
];

function parseArgs(argv) {
  const args = {
    version: null,
    inputDir: null,
    outDir: path.join(REPO_ROOT, "dist-npm"),
    only: null,
    syncRepo: false,
  };
  for (let i = 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === "--version") {
      args.version = argv[++i];
    } else if (a === "--input-dir") {
      args.inputDir = argv[++i];
    } else if (a === "--out-dir") {
      args.outDir = argv[++i];
    } else if (a === "--only") {
      args.only = argv[++i];
    } else if (a === "--sync-repo") {
      args.syncRepo = true;
    } else if (a === "-h" || a === "--help") {
      console.log(
        "Usage: node scripts/stage_npm_packages.mjs --version <semver|vX.Y.Z> [--input-dir <dir>] [--out-dir <dir>] [--only <platform>] [--sync-repo]"
      );
      process.exit(0);
    } else {
      throw new Error(`Unknown argument: ${a}`);
    }
  }
  return args;
}

function normalizeSemver(raw) {
  const v = String(raw || "").trim().replace(/^v/, "");
  if (!/^\d+\.\d+\.\d+(?:-[0-9A-Za-z.-]+)?(?:\+[0-9A-Za-z.-]+)?$/.test(v)) {
    throw new Error(`Invalid SemVer version: "${raw}"`);
  }
  return v;
}

function readJson(filePath) {
  return JSON.parse(fs.readFileSync(filePath, "utf8"));
}

function writeJson(filePath, obj) {
  fs.mkdirSync(path.dirname(filePath), { recursive: true });
  fs.writeFileSync(filePath, `${JSON.stringify(obj, null, 2)}\n`, "utf8");
}

function copyFileExec(src, dst, executable = false) {
  if (!fs.existsSync(src)) {
    throw new Error(`Missing required binary: ${src}`);
  }
  const st = fs.statSync(src);
  if (!st.isFile() || st.size === 0) {
    throw new Error(`Invalid or empty binary: ${src}`);
  }
  fs.mkdirSync(path.dirname(dst), { recursive: true });
  fs.copyFileSync(src, dst);
  if (executable && process.platform !== "win32") {
    fs.chmodSync(dst, 0o755);
  }
  return st.size;
}

function copyDirRecursive(srcDir, dstDir) {
  fs.mkdirSync(dstDir, { recursive: true });
  for (const entry of fs.readdirSync(srcDir, { withFileTypes: true })) {
    const src = path.join(srcDir, entry.name);
    const dst = path.join(dstDir, entry.name);
    if (entry.isDirectory()) {
      copyDirRecursive(src, dst);
    } else if (entry.isFile()) {
      fs.copyFileSync(src, dst);
    }
  }
}

function formatMiB(bytes) {
  return `${(bytes / (1024 * 1024)).toFixed(2)} MiB`;
}

function syncRepoManifests(version) {
  const mainPkgPath = path.join(REPO_ROOT, "npm", "webr", "package.json");
  const mainPkg = readJson(mainPkgPath);
  mainPkg.version = version;
  for (const plat of PLATFORMS) {
    mainPkg.optionalDependencies[plat.pkg] = version;
  }
  writeJson(mainPkgPath, mainPkg);

  for (const plat of PLATFORMS) {
    const pPath = path.join(REPO_ROOT, "npm", "platforms", plat.key, "package.json");
    const pJson = readJson(pPath);
    pJson.version = version;
    writeJson(pPath, pJson);
  }
  console.log(`[stage_npm] Synced repo npm manifests to version ${version}`);
}

function main() {
  const args = parseArgs(process.argv.slice(2));
  const mainTemplatePath = path.join(REPO_ROOT, "npm", "webr", "package.json");
  const baseVersion = args.version ? normalizeSemver(args.version) : readJson(mainTemplatePath).version;

  if (args.syncRepo) {
    syncRepoManifests(baseVersion);
    if (!args.inputDir) {
      return;
    }
  }

  if (!args.inputDir) {
    throw new Error("--input-dir is required unless using --sync-repo alone");
  }

  const inputDir = path.resolve(args.inputDir);
  const outDir = path.resolve(args.outDir);
  const selectedPlatforms = args.only
    ? PLATFORMS.filter((p) => p.key === args.only)
    : PLATFORMS;

  if (selectedPlatforms.length === 0) {
    throw new Error(`Unknown --only platform "${args.only}". Expected one of: ${PLATFORMS.map((p) => p.key).join(", ")}`);
  }

  fs.rmSync(outDir, { recursive: true, force: true });
  fs.mkdirSync(outDir, { recursive: true });

  // 1. Stage main `@agentex-ai/webr` package
  const mainOut = path.join(outDir, "webr");
  copyDirRecursive(path.join(REPO_ROOT, "npm", "webr", "bin"), path.join(mainOut, "bin"));
  copyDirRecursive(path.join(REPO_ROOT, "npm", "webr", "lib"), path.join(mainOut, "lib"));
  copyDirRecursive(path.join(REPO_ROOT, "npm", "webr", "test"), path.join(mainOut, "test"));
  fs.copyFileSync(path.join(REPO_ROOT, "npm", "webr", "README.md"), path.join(mainOut, "README.md"));
  if (process.platform !== "win32") {
    fs.chmodSync(path.join(mainOut, "bin", "webrd.js"), 0o755);
  }

  const mainPkg = readJson(mainTemplatePath);
  mainPkg.version = baseVersion;
  for (const plat of PLATFORMS) {
    mainPkg.optionalDependencies[plat.pkg] = baseVersion;
  }
  writeJson(path.join(mainOut, "package.json"), mainPkg);

  // 2. Stage each selected platform package
  const summaryRows = [];
  for (const plat of selectedPlatforms) {
    const platIn = path.join(inputDir, plat.key);
    const platOut = path.join(outDir, "platforms", plat.key);
    const tmplPath = path.join(REPO_ROOT, "npm", "platforms", plat.key, "package.json");
    const platPkg = readJson(tmplPath);
    platPkg.version = baseVersion;

    const binSize = copyFileExec(
      path.join(platIn, plat.bin),
      path.join(platOut, "bin", plat.bin),
      true
    );
    const addonSize = copyFileExec(
      path.join(platIn, "webr_addon.node"),
      path.join(platOut, "native", "webr_addon.node"),
      true
    );

    const platReadme = [
      `# \`${plat.pkg}\``,
      "",
      `Prebuilt **${plat.label}** native binaries (\`${plat.bin}\` + \`webr_addon.node\`) for [\`@agentex-ai/webr\`](https://www.npmjs.com/package/@agentex-ai/webr).`,
      "",
      "Do not install this package directly — install `@agentex-ai/webr` instead:",
      "",
      "```bash",
      "npm install @agentex-ai/webr",
      "```",
      "",
    ].join("\n");

    fs.writeFileSync(path.join(platOut, "README.md"), platReadme, "utf8");
    writeJson(path.join(platOut, "package.json"), platPkg);

    summaryRows.push({
      pkg: plat.pkg,
      key: plat.key,
      bin: plat.bin,
      binSize,
      addonSize,
    });
  }

  console.log(`[stage_npm] Staged @agentex-ai/webr@${baseVersion} into ${outDir}`);
  for (const row of summaryRows) {
    console.log(
      `  - ${row.pkg}@${baseVersion}: ${row.bin} (${formatMiB(row.binSize)}), webr_addon.node (${formatMiB(row.addonSize)})`
    );
  }
}

main();
