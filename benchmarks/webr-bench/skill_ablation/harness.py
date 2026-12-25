#!/usr/bin/env python3
"""Instrumented live harness for the WebR SKILL.md ablation study.

Starts:
  1. Deterministic local HTTP/1.1 fixture server (port 19300 & 19301)
  2. Real compiled webrd daemon (port 19223, Bearer token: skill-ablation-tok)
  3. 7-port logging HTTP reverse proxy (ports 19230..19236, one per condition)
     recording every HTTP call, status code, request payload, response bytes,
     and estimated LLM context tokens into JSONL trace files.

Also generates the exact ablated SKILL.md text variants into the scratch dir
so every isolated subagent receives an exact, auditable prompt variant.
"""

from __future__ import annotations

import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import threading
import time
from typing import Any, Dict, List, Tuple

BENCH_DIR = Path(__file__).resolve().parent.parent
REPO_ROOT = BENCH_DIR.parent.parent
if str(BENCH_DIR) not in sys.path:
    sys.path.insert(0, str(BENCH_DIR))

import fixtures_server as fs  # noqa: E402
from tasks import estimate_tokens  # noqa: E402

WEBRD_BIN = os.environ.get("WEBRD_BIN", r"C:\Windows\Temp\webr-win-msvc\webrd.exe")
WEBRD_PORT = 19223
WEBRD_TOKEN = "skill-ablation-tok"
FIXTURE_PORT_A = 19300
FIXTURE_PORT_B = 19301

CONDITION_PORTS: Dict[str, int] = {
    "C0_no_skill": 19230,
    "C1_full_skill": 19231,
    "C2_no_api_table": 19232,
    "C3_no_snapshot_modes": 19233,
    "C4_no_action_locators": 19234,
    "C5_no_safety_rules": 19235,
    "C6_distilled_skill": 19236,
}


def strip_markdown_sections(md: str, headings_to_remove: List[str]) -> str:
    """Remove top-level `## ...` sections matching any prefix in headings_to_remove."""
    lines = md.splitlines(keepends=True)
    out: List[str] = []
    skipping = False
    for line in lines:
        if line.startswith("## "):
            skipping = any(line.startswith(h) for h in headings_to_remove)
        if not skipping:
            out.append(line)
    return "".join(out).strip() + "\n"


def generate_skill_variants(out_dir: Path) -> Dict[str, Dict[str, Any]]:
    out_dir.mkdir(parents=True, exist_ok=True)
    full_md = (REPO_ROOT / "skills" / "webr" / "SKILL.md").read_text(encoding="utf-8")

    variants_text: Dict[str, str] = {
        "C0_no_skill": "",
        "C1_full_skill": full_md,
        "C2_no_api_table": strip_markdown_sections(full_md, ["## 3. "]),
        "C3_no_snapshot_modes": strip_markdown_sections(full_md, ["## 4. "]),
        "C4_no_action_locators": strip_markdown_sections(full_md, ["## 5. "]),
        "C5_no_safety_rules": strip_markdown_sections(full_md, ["## 1. ", "## 7. "]),
    }

    meta: Dict[str, Dict[str, Any]] = {}
    for cid, text in variants_text.items():
        p = out_dir / f"{cid}.md"
        p.write_text(text, encoding="utf-8")
        meta[cid] = {
            "path": str(p),
            "bytes": len(text.encode("utf-8")),
            "est_tokens": estimate_tokens(text) if text else 0,
            "port": CONDITION_PORTS[cid],
        }
    (out_dir / "variants_meta.json").write_text(
        json.dumps(meta, indent=2), encoding="utf-8"
    )
    return meta


def make_proxy_handler(condition: str, trace_path: Path, lock: threading.Lock):
    class ProxyHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt: str, *args: Any) -> None:
            pass

        def _forward(self) -> None:
            t0 = time.perf_counter()
            clen = int(self.headers.get("Content-Length", "0") or "0")
            req_body = self.rfile.read(clen) if clen > 0 else b""

            fwd_headers = {}
            for k, v in self.headers.items():
                kl = k.lower()
                if kl in ("host", "connection", "proxy-connection"):
                    continue
                fwd_headers[k] = v
            fwd_headers["Host"] = f"127.0.0.1:{WEBRD_PORT}"

            conn = http.client.HTTPConnection("127.0.0.1", WEBRD_PORT, timeout=30)
            status = 502
            resp_body = b""
            resp_headers: List[Tuple[str, str]] = []
            err_str = None
            try:
                conn.request(self.command, self.path, body=req_body, headers=fwd_headers)
                resp = conn.getresponse()
                status = resp.status
                resp_body = resp.read()
                resp_headers = resp.getheaders()
            except Exception as exc:
                err_str = str(exc)
                resp_body = json.dumps({"error": err_str}).encode("utf-8")
                resp_headers = [("Content-Type", "application/json")]
            finally:
                conn.close()

            dt_ms = round((time.perf_counter() - t0) * 1000.0, 2)
            resp_text = resp_body.decode("utf-8", errors="replace")
            req_text = req_body.decode("utf-8", errors="replace")

            rec = {
                "ts": round(time.time(), 3),
                "condition": condition,
                "method": self.command,
                "path": self.path,
                "req_bytes": len(req_body),
                "req_body": req_text[:1024],
                "status": status,
                "resp_bytes": len(resp_body),
                "resp_tokens": estimate_tokens(resp_text),
                "resp_preview": resp_text[:400],
                "latency_ms": dt_ms,
                "error": err_str,
            }
            with lock:
                with open(trace_path, "a", encoding="utf-8") as fh:
                    fh.write(json.dumps(rec, ensure_ascii=False) + "\n")

            self.send_response(status)
            has_cl = False
            for k, v in resp_headers:
                kl = k.lower()
                if kl in ("transfer-encoding", "connection"):
                    continue
                if kl == "content-length":
                    has_cl = True
                self.send_header(k, v)
            if not has_cl:
                self.send_header("Content-Length", str(len(resp_body)))
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(resp_body)

        def do_GET(self) -> None:
            self._forward()

        def do_POST(self) -> None:
            self._forward()

        def do_DELETE(self) -> None:
            self._forward()

        def do_PUT(self) -> None:
            self._forward()

        def do_PATCH(self) -> None:
            self._forward()

    return ProxyHandler


def start_fixed_fixture_servers() -> Tuple[Any, Any]:
    # Bind fixture servers to deterministic ports 19300 & 19301
    srv_a = fs.BenchHTTPServer(("127.0.0.1", FIXTURE_PORT_A), fs.BenchHandler)
    srv_b = fs.BenchHTTPServer(("127.0.0.1", FIXTURE_PORT_B), fs.BenchHandler)
    for srv in (srv_a, srv_b):
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
    return srv_a, srv_b


def wait_for_webrd(timeout_s: float = 10.0) -> None:
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        try:
            conn = http.client.HTTPConnection("127.0.0.1", WEBRD_PORT, timeout=1.0)
            conn.request("GET", "/v1/health")
            r = conn.getresponse()
            body = r.read()
            conn.close()
            if r.status == 200 and b'"ok"' in body:
                return
        except Exception:
            time.sleep(0.1)
    raise RuntimeError(f"webrd failed to become healthy on 127.0.0.1:{WEBRD_PORT}")


def main() -> None:
    trace_dir = Path(os.environ.get("SKILL_ABLATION_DIR", r"C:\Windows\Temp\webr-skill-ablation"))
    trace_dir.mkdir(parents=True, exist_ok=True)
    meta = generate_skill_variants(trace_dir / "variants")

    if not os.path.isfile(WEBRD_BIN):
        raise FileNotFoundError(f"webrd binary not found: {WEBRD_BIN}")

    srv_a, srv_b = start_fixed_fixture_servers()
    print(f"[harness] Fixture servers ready at http://127.0.0.1:{FIXTURE_PORT_A} & :{FIXTURE_PORT_B}", flush=True)

    webrd_proc = subprocess.Popen(
        [
            WEBRD_BIN,
            "--listen",
            f"127.0.0.1:{WEBRD_PORT}",
            "--token",
            WEBRD_TOKEN,
            "--block-private-ips=0",
        ],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )

    proxies: List[ThreadingHTTPServer] = []
    try:
        wait_for_webrd()
        print(f"[harness] webrd healthy at http://127.0.0.1:{WEBRD_PORT} (token={WEBRD_TOKEN})", flush=True)

        for cid, port in CONDITION_PORTS.items():
            tpath = trace_dir / f"trace_{cid}.jsonl"
            if tpath.exists():
                tpath.unlink()
            lock = threading.Lock()
            handler = make_proxy_handler(cid, tpath, lock)
            psrv = ThreadingHTTPServer(("127.0.0.1", port), handler)
            threading.Thread(target=psrv.serve_forever, daemon=True).start()
            proxies.append(psrv)

        print(f"[harness] 7 instrumented proxies live on ports 19230..19236; traces -> {trace_dir}", flush=True)
        for cid, m in meta.items():
            print(f"  - {cid:22s}: port={m['port']} skill_tokens={m['est_tokens']}", flush=True)

        ready_file = trace_dir / "READY"
        ready_file.write_text("ok\n", encoding="utf-8")

        while True:
            if webrd_proc.poll() is not None:
                raise RuntimeError(f"webrd exited unexpectedly with code {webrd_proc.returncode}")
            time.sleep(1.0)
    except KeyboardInterrupt:
        pass
    finally:
        for p in proxies:
            p.shutdown()
            p.server_close()
        srv_a.shutdown()
        srv_b.shutdown()
        srv_a.server_close()
        srv_b.server_close()
        if webrd_proc.poll() is None:
            webrd_proc.terminate()
            try:
                webrd_proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                webrd_proc.kill()


if __name__ == "__main__":
    main()
