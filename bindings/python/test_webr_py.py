#!/usr/bin/env python3
"""End-to-end test suite for the zero-dependency Python ctypes WebR binding."""

from __future__ import annotations

import json
import os
from pathlib import Path
import sys

# Ensure sibling webr.py is importable regardless of working directory.
sys.path.insert(0, str(Path(__file__).resolve().parent))

import webr  # noqa: E402


def test_version_and_cjk_hidden_css_snapshot() -> None:
    ver = webr.version()
    assert ver == "0.1.0", f"unexpected version: {ver!r}"

    html = """<!DOCTYPE html>
<html lang="zh-CN">
<head>
  <meta charset="utf-8">
  <title>WebR 多语言测试 — 日本語テスト</title>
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
    <p>Visible body paragraph.</p>
    <div class="secret-box">
      <p>HIDDEN_DISPLAY_NONE_TEXT</p>
      <button type="button">Hidden Display Button</button>
    </div>
    <div hidden>
      <p>HIDDEN_ATTR_TEXT</p>
    </div>
    <div class="vis-hidden">
      HIDDEN_VISIBILITY_PARENT
      <button class="vis-show" type="button">Recovered Child Button</button>
    </div>
    <div class="opacity-zero">
      <span>HIDDEN_OPACITY_ZERO</span>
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
</html>"""

    with webr.Engine(block_private_ips=True) as engine:
        assert engine.version == "0.1.0"
        with engine.new_session() as session:
            if sys.platform == "win32":
                assert session.epoll_fd == -1
            else:
                assert session.epoll_fd >= 0
            session.poll_once(0)

            with session.new_page() as page:
                page.load_html(html, "https://example.test/cjk")

                snap_raw = page.snapshot_json()
                snap = json.loads(snap_raw)

                # Verify CJK preserved intact and zero replacement chars
                assert "你好世界 — テスト — 한글" in snap_raw
                assert "WebR 多语言测试 — 日本語テスト" in snap_raw
                assert "\ufffd" not in snap_raw

                # Verify CSS Min-Style pruning and visibility recovery
                assert "HIDDEN_DISPLAY_NONE_TEXT" not in snap_raw
                assert "Hidden Display Button" not in snap_raw
                assert "HIDDEN_ATTR_TEXT" not in snap_raw
                assert "HIDDEN_VISIBILITY_PARENT" not in snap_raw
                assert "HIDDEN_OPACITY_ZERO" not in snap_raw
                assert "Recovered Child Button" in snap_raw

                # Track A zero-copy Snapshot check
                with page.snapshot() as zsnap:
                    assert zsnap.dom_epoch >= 1
                    assert zsnap.node_count > 0
                    first = zsnap.get_node(0)
                    assert first.role == webr.WebrRole.DOCUMENT
                    zjson = zsnap.to_json()
                    assert "Recovered Child Button" in zjson

                # Act: fill textbox with CJK + ASCII
                fill_res = page.act(
                    {
                        "op": "fill",
                        "locator": {"role": "textbox", "name": "Search Query"},
                        "value": "WebR 引擎",
                    }
                )
                assert fill_res.get("ok") is True
                assert fill_res.get("navigated") is False

                # Act: check checkbox
                chk_res = page.act_json(
                    '{"op":"check","locator":{"role":"checkbox","name":"Agree Terms"}}'
                )
                assert json.loads(chk_res).get("ok") is True

                # Verify filled value appears in fresh snapshot
                after_act = page.snapshot_json()
                assert "WebR 引擎" in after_act

                # JS eval: arithmetic + DOM mutation + inspect filled input value
                js_res = json.loads(
                    page.eval_js(
                        "var el = document.getElementById('js-out');"
                        "var q = document.getElementById('query').value;"
                        "el.textContent = 'JS_UPDATED:' + q;"
                        "({ sum: 21 + 21, query: q })"
                    )
                )
                assert js_res["sum"] == 42
                assert js_res["query"] == "WebR 引擎"

                after_js = page.snapshot_json()
                assert "JS_UPDATED:WebR 引擎" in after_js

                # Verify structured error on invalid action JSON
                try:
                    page.act_json("{bad json")
                    raise AssertionError("expected WebrError on invalid action JSON")
                except webr.WebrError as exc:
                    assert exc.status == webr.WebrStatus.ERR_INVALID_ARG
                    err = session.last_error()
                    assert err is not None and err.code == webr.WebrStatus.ERR_INVALID_ARG

                assert snap.get("apir_version") == "1.0"
                assert snap.get("page", {}).get("url") == "https://example.test/cjk"
                assert snap.get("page", {}).get("http_status") == 200

    print("[PASS] test_version_and_cjk_hidden_css_snapshot")


def test_webmcp_tools_state_grants_and_handoff() -> None:
    with webr.Engine(block_private_ips=True) as engine:
        with engine.new_session() as session:
            # Identity grant + state export/import round-trip
            session.add_identity_grant(
                {
                    "allowed_origins": ["https://vault.example.test"],
                    "cookies": [
                        {
                            "name": "vault_tok",
                            "value": "s3cr3t_token_val",
                            "domain": "vault.example.test",
                            "path": "/",
                            "secure": True,
                            "httpOnly": False,
                        }
                    ],
                    "headers": {"Authorization": "Bearer abc123"},
                    "redact_from_js": True,
                    "redact_from_apir": True,
                }
            )

            redacted_state = session.export_state(include_secrets=False)
            assert "vault_tok" in redacted_state
            assert "[REDACTED]" in redacted_state
            assert "s3cr3t_token_val" not in redacted_state

            full_state = session.export_state(include_secrets=True)
            assert "s3cr3t_token_val" in full_state

            with engine.new_session() as session2:
                session2.import_state(full_state)
                roundtripped = session2.export_state(include_secrets=True)
                assert "s3cr3t_token_val" in roundtripped

            with session.new_page() as page:
                page.load_html(
                    "<!doctype html><html><body><h1>Tools</h1></body></html>",
                    "https://vault.example.test/app",
                )

                # Register read-only and consequential WebMCP tools
                page.eval_js(
                    """
                    document.modelContext.registerTool({
                        name: 'echo_msg',
                        description: 'Echo a message',
                        inputSchema: { type: 'object', properties: { msg: { type: 'string' } } },
                        annotations: { readOnlyHint: true, consequentialHint: false },
                        execute: function(args) { return { echoed: args.msg || '' }; }
                    });
                    document.modelContext.registerTool({
                        name: 'charge_card',
                        description: 'Charge payment method',
                        inputSchema: { type: 'object', properties: { amount: { type: 'number' } } },
                        annotations: { readOnlyHint: false, consequentialHint: true },
                        execute: function(args) { return { charged: args.amount }; }
                    });
                    """
                )

                echo_out = json.loads(page.call_tool("echo_msg", {"msg": "hello"}))
                assert echo_out["echoed"] == "hello"

                # Consequential tool requires confirmation unless allowed
                try:
                    page.call_tool("charge_card", {"amount": 99}, allow_consequential=False)
                    raise AssertionError("expected STATUS_CONFIRMATION_REQ")
                except webr.WebrError as exc:
                    assert exc.status == webr.WebrStatus.STATUS_CONFIRMATION_REQ

                charge_out = json.loads(
                    page.call_tool("charge_card", {"amount": 99}, allow_consequential=True)
                )
                assert charge_out["charged"] == 99

                # Handoff export redaction check
                handoff_redacted = page.export_handoff(include_secrets=False)
                handoff_obj = json.loads(handoff_redacted)
                assert handoff_obj["handoff_version"] == "1.0"
                assert "s3cr3t_token_val" not in handoff_redacted
                assert "[REDACTED]" in handoff_redacted

                handoff_full = page.export_handoff(include_secrets=True)
                assert "s3cr3t_token_val" in handoff_full

    print("[PASS] test_webmcp_tools_state_grants_and_handoff")


def test_clean_teardown_soak() -> None:
    for i in range(50):
        with webr.Engine() as eng:
            with eng.new_session() as sess:
                with sess.new_page() as page:
                    page.load_html(
                        f"<html><body><p id='n'>iter-{i}</p></body></html>",
                        f"https://soak.example.test/{i}",
                    )
                    res = json.loads(page.eval_js(f"{i} * 2"))
                    assert res == i * 2
                    snap = page.snapshot_json()
                    assert f"iter-{i}" in snap
    print("[PASS] test_clean_teardown_soak (50 iterations)")


def main() -> int:
    print(f"Using WEBR_LIB_PATH={os.environ.get('WEBR_LIB_PATH', '(auto)')}")
    test_version_and_cjk_hidden_css_snapshot()
    test_webmcp_tools_state_grants_and_handoff()
    test_clean_teardown_soak()
    print("\nAll Python ctypes binding tests PASSED (3/3).")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
