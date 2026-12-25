#!/usr/bin/env node
/**
 * End-to-end smoke test for the `@agentex-ai/webr` npm package:
 *   1. ESM & CJS entrypoint parity
 *   2. Engine / Session / Page lifecycle, CJK + hidden CSS pruning, act(), evalJs(), errors
 *   3. Worker Threads concurrent execution safety
 *   4. Standalone CLI wrapper (`bin/webrd.js --self-test`)
 */

import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { createRequire } from "node:module";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { Worker } from "node:worker_threads";

import webrDefault, {
  Engine,
  Status,
  addonPath,
  binaryPath,
  version,
} from "../lib/index.mjs";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const require = createRequire(import.meta.url);
const webrCjs = require("../lib/index.cjs");

async function testWorkerThread(id) {
  return new Promise((resolve, reject) => {
    const workerCode = `
      const { parentPort, workerData } = require("node:worker_threads");
      const { Engine } = require(workerData.cjsPath);
      const engine = new Engine({ blockPrivateIps: true });
      try {
        const page = engine.newSession().newPage();
        page.loadHtml("<!doctype html><html><title>W" + workerData.id + "</title><body><p>ok</p></body></html>", "https://worker.test/");
        const out = JSON.parse(page.evalJs("document.title + ':' + (20 + " + workerData.id + ")"));
        parentPort.postMessage(out);
      } finally {
        engine.close();
      }
    `;
    const worker = new Worker(workerCode, {
      eval: true,
      workerData: {
        id,
        cjsPath: path.resolve(__dirname, "../lib/index.cjs"),
      },
    });
    worker.once("message", resolve);
    worker.once("error", reject);
    worker.once("exit", (code) => {
      if (code !== 0) {
        reject(new Error(`Worker ${id} exited with code ${code}`));
      }
    });
  });
}

async function main() {
  // 1. ESM & CJS parity
  assert.equal(version(), webrCjs.version());
  assert.equal(webrDefault.version(), version());
  assert.ok(addonPath().endsWith("webr_addon.node"), `unexpected addonPath: ${addonPath()}`);
  assert.ok(/webrd(\.exe)?$/.test(binaryPath()), `unexpected binaryPath: ${binaryPath()}`);
  console.log(`[PASS] ESM & CJS parity (v${version()})`);

  // 2. Full in-process SDK check
  const engine = new Engine({ blockPrivateIps: true });
  try {
    const session = engine.newSession();
    const page = session.newPage();

    page.loadHtml(
      `<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">
        <title>WebR npm 测试</title>
        <style>.hide { display: none; }</style>
      </head><body><main>
        <h1>你好 WebR npm</h1>
        <div class="hide">SECRET_INJECTION</div>
        <label for="q">Query</label>
        <input id="q" type="text" value="" />
        <button type="button" onclick="document.getElementById('res').textContent='HIT:'+document.getElementById('q').value">Go</button>
        <p id="res">idle</p>
      </main></body></html>`,
      "https://npm-smoke.example.test/"
    );

    const snap = page.snapshot();
    assert.equal(snap.apir_version, "1.0");
    assert.equal(snap.page.title, "WebR npm 测试");
    assert.ok(!JSON.stringify(snap).includes("SECRET_INJECTION"), "hidden text leaked");

    const fill = page.act({
      op: "fill",
      locator: { role: "textbox", name: "Query" },
      value: "Agent",
    });
    assert.equal(fill.ok, true);

    const click = page.act({
      op: "click",
      locator: { role: "button", name: "Go" },
    });
    assert.equal(click.ok, true);

    assert.equal(JSON.parse(page.evalJs("document.getElementById('res').textContent")), "HIT:Agent");

    assert.throws(
      () => page.actJson("{not-json"),
      (err) => err && err.status === Status.ERR_INVALID_ARG
    );
  } finally {
    engine.close();
  }
  console.log("[PASS] In-process Engine/Session/Page SDK smoke");

  // 3. Concurrent Worker Threads check
  const [w1, w2] = await Promise.all([testWorkerThread(1), testWorkerThread(2)]);
  assert.equal(w1, "W1:21");
  assert.equal(w2, "W2:22");
  console.log("[PASS] Concurrent Worker Threads isolation & thread-safety");

  // 4. CLI launcher check (`bin/webrd.js --self-test`)
  const cliPath = path.resolve(__dirname, "../bin/webrd.js");
  const cli = spawnSync(process.execPath, [cliPath, "--self-test"], {
    encoding: "utf8",
  });
  assert.equal(cli.status, 0, `webrd CLI failed (exit=${cli.status}):\n${cli.stdout}\n${cli.stderr}`);
  console.log("[PASS] CLI launcher (bin/webrd.js --self-test)");

  console.log("\nAll @agentex-ai/webr npm package checks PASSED.");
}

main().catch((err) => {
  console.error(err);
  process.exit(1);
});
