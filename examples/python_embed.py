#!/usr/bin/env python3
"""Minimal Python in-process FFI embedding example for WebR (libwebr).

Only requires the single self-contained shared library:
  - Linux:   libwebr.so
  - macOS:   libwebr.dylib
  - Windows: webr.dll

Run:
  WEBR_LIB_PATH=/path/to/libwebr.so python3 examples/python_embed.py
"""

from __future__ import annotations

import json
from pathlib import Path
import sys

# Add bindings/python to import path (or copy webr.py next to your script).
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "bindings" / "python"))

import webr  # noqa: E402

DEMO_HTML = """<!doctype html>
<html lang="zh-CN">
<head><meta charset="utf-8"><title>WebR Python FFI Demo</title></head>
<body>
  <main>
    <h1>WebR 进程内嵌入示例</h1>
    <form>
      <label for="q">搜索关键词</label>
      <input id="q" type="text" name="q" value="">
      <button id="go" type="button" onclick="document.getElementById('out').textContent = '已搜索: ' + document.getElementById('q').value">搜索</button>
    </form>
    <p id="out">等待操作</p>
  </main>
</body>
</html>"""


def main() -> None:
    print(f"libwebr version: {webr.version()}")

    with webr.Engine(block_private_ips=True) as engine:
        with engine.new_session() as session:
            with session.new_page() as page:
                # 1. Load offline HTML (or call page.navigate("https://example.com"))
                page.load_html(DEMO_HTML, "https://example.test/")

                # 2. Fill textbox & click button via renderless semantic locators
                page.act({
                    "op": "fill",
                    "locator": {"role": "textbox", "name": "搜索关键词"},
                    "value": "AI Agent Runtime",
                })
                page.act({
                    "op": "click",
                    "locator": {"role": "button", "name": "搜索"},
                })

                # 3. Extract structured APIR JSON snapshot
                snap = json.loads(page.snapshot_json())
                print("Page title:", snap["page"]["title"])
                print("APIR nodes:", len(snap["nodes"]))

                # 4. Run JS inside QuickJS-NG and read back DOM state
                result = json.loads(page.eval_js("document.getElementById('out').textContent"))
                print("DOM #out :", result)


if __name__ == "__main__":
    main()
