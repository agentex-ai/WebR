#!/usr/bin/env node
"use strict";

/**
 * Smoke test suite for the WebR Node.js N-API binding (`bindings/node/`).
 *
 * Verifies:
 *   1. `version()` matches `"0.1.0"`
 *   2. `loadHtml()` with CJK text + hidden CSS (`display:none`, `[hidden]`,
 *      `aria-hidden="true"`, `opacity:0`, `visibility:hidden` + visible child)
 *   3. `snapshotJson()` & parsed `snapshot()`
 *   4. `actJson()` & `act()` (textbox fill + checkbox check)
 *   5. `evalJs("6 * 7") === "42"` + DOM mutation visibility in APIR
 *   6. Clean deterministic disposal & closed-handle guards
 */

const assert = require("assert");
const webr = require("./index");

function main() {
  const ver = webr.version();
  assert.strictEqual(ver, "0.1.0", `Unexpected WebR version: ${ver}`);
  console.log(`[PASS] version() === "${ver}"`);

  const html = `<!DOCTYPE html>
<html lang="zh-CN">
<head>
  <meta charset="utf-8">
  <title>WebR Node 绑定测试 — 日本語テスト</title>
  <style>
    .secret-box { display: none; }
    .vis-hidden { visibility: hidden; }
    .vis-show { visibility: visible; }
    .opacity-zero { opacity: 0; }
  </style>
</head>
<body>
  <main>
    <h1>你好世界 — テスト — 한글</h1>
    <p>Visible Node binding smoke paragraph.</p>
    <div class="secret-box">
      <p>HIDDEN_DISPLAY_NONE_NODE</p>
      <button type="button">Hidden Display Button</button>
    </div>
    <div hidden>
      <p>HIDDEN_ATTR_NODE</p>
    </div>
    <div aria-hidden="true">
      <p>HIDDEN_ARIA_NODE</p>
    </div>
    <div class="opacity-zero">
      <span>HIDDEN_OPACITY_NODE</span>
    </div>
    <div class="vis-hidden">
      HIDDEN_VISIBILITY_PARENT
      <button class="vis-show" type="button">Recovered Child Button</button>
    </div>
    <form id="demo-form">
      <label for="query">Search Query</label>
      <input id="query" type="text" name="q" value="">
      <label for="agree">Agree Terms</label>
      <input id="agree" type="checkbox" name="agree">
      <button id="go-btn" type="button">Run</button>
    </form>
    <div id="js-out">initial</div>
  </main>
</body>
</html>`;

  const engine = new webr.Engine({ blockPrivateIps: true });
  try {
    assert.strictEqual(engine.version, "0.1.0");
    const session = engine.newSession();
    const page = session.newPage();

    // 1. loadHtml() + snapshotJson() with CJK and hidden CSS pruning
    page.loadHtml(html, "https://node-smoke.example.test/cjk");
    const snapRaw = page.snapshotJson();
    const snap = JSON.parse(snapRaw);

    assert.strictEqual(snap.apir_version, "1.0");
    assert.strictEqual(snap.page.url, "https://node-smoke.example.test/cjk");
    assert.ok(snapRaw.includes("你好世界 — テスト — 한글"), "CJK heading missing");
    assert.ok(snapRaw.includes("WebR Node 绑定测试 — 日本語テスト"), "CJK title missing");
    assert.ok(!snapRaw.includes("\uFFFD"), "Unexpected UTF-8 replacement character");

    assert.ok(!snapRaw.includes("HIDDEN_DISPLAY_NONE_NODE"), "display:none text leaked");
    assert.ok(!snapRaw.includes("Hidden Display Button"), "display:none button leaked");
    assert.ok(!snapRaw.includes("HIDDEN_ATTR_NODE"), "[hidden] text leaked");
    assert.ok(!snapRaw.includes("HIDDEN_ARIA_NODE"), "aria-hidden text leaked");
    assert.ok(!snapRaw.includes("HIDDEN_OPACITY_NODE"), "opacity:0 text leaked");
    assert.ok(!snapRaw.includes("HIDDEN_VISIBILITY_PARENT"), "visibility:hidden parent leaked");
    assert.ok(snapRaw.includes("Recovered Child Button"), "visibility:visible child not recovered");
    console.log("[PASS] loadHtml() + snapshotJson() CJK & hidden CSS pruning");

    // 2. actJson() fill & check
    const fillRaw = page.actJson(
      JSON.stringify({
        op: "fill",
        locator: { role: "textbox", name: "Search Query" },
        value: "WebR Node 引擎",
      })
    );
    const fillRes = JSON.parse(fillRaw);
    assert.strictEqual(fillRes.ok, true);
    assert.strictEqual(fillRes.navigated, false);

    const checkRes = page.act({
      op: "check",
      locator: { role: "checkbox", name: "Agree Terms" },
    });
    assert.strictEqual(checkRes.ok, true);

    const afterAct = page.snapshotJson();
    assert.ok(afterAct.includes("WebR Node 引擎"), "Filled CJK value not reflected in APIR");
    console.log("[PASS] actJson() fill & check reflected in snapshot");

    // 3. evalJs("6 * 7") === "42" + DOM mutation
    const mathOut = page.evalJs("6 * 7");
    assert.strictEqual(mathOut, "42", `Expected evalJs("6 * 7") === "42", got ${mathOut}`);

    page.evalJs(
      "document.getElementById('js-out').textContent = 'NODE_JS_OK:' + document.getElementById('query').value;"
    );
    const afterJs = page.snapshotJson();
    assert.ok(afterJs.includes("NODE_JS_OK:WebR Node 引擎"), "JS DOM mutation not reflected in APIR");
    console.log('[PASS] evalJs("6 * 7") === "42" & DOM mutation verified');

    // 4. Structured error on invalid action JSON
    assert.throws(
      () => page.actJson("{invalid json"),
      (err) => err && err.status === webr.Status.ERR_INVALID_ARG,
      "Expected ERR_INVALID_ARG on malformed action JSON"
    );
    console.log("[PASS] structured WebR error propagation");

    // 5. Clean disposal & idempotency
    page.close();
    page.close();
    assert.strictEqual(page.closed, true);
    assert.throws(() => page.snapshotJson(), /already closed/);

    session.close();
    session.close();
    assert.strictEqual(session.closed, true);
  } finally {
    engine.close();
    engine.close();
    assert.strictEqual(engine.closed, true);
  }

  console.log("[PASS] clean handle disposal & closed-handle guards");
  console.log("\nAll WebR Node.js N-API smoke tests PASSED.");
}

if (require.main === module) {
  main();
}
