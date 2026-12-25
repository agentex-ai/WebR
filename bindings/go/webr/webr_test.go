package webr

import (
	"encoding/json"
	"strings"
	"testing"
	"unsafe"
)

func TestPuregoABIStructSizesAndE2E(t *testing.T) {
	if _, err := LoadLibrary(""); err != nil {
		t.Fatalf("LoadLibrary failed (set WEBR_LIB_PATH to libwebr.so/dylib/webr.dll): %v", err)
	}

	if got := Version(); got != "0.1.0" {
		t.Fatalf("unexpected Version(): got %q, want %q", got, "0.1.0")
	}

	// Verify exact C11 struct_size agreement with libwebr.
	var ccfg cWebrEngineConfig
	api.engineConfigInit(&ccfg)
	if want := uint32(unsafe.Sizeof(ccfg)); ccfg.structSize != want {
		t.Fatalf("webr_engine_config_t size mismatch: C=%d Go=%d", ccfg.structSize, want)
	}
	var cnav cWebrNavOpts
	api.navOptsInit(&cnav)
	if want := uint32(unsafe.Sizeof(cnav)); cnav.structSize != want {
		t.Fatalf("webr_nav_opts_t size mismatch: C=%d Go=%d", cnav.structSize, want)
	}
	var csnap cWebrSnapshotOpts
	api.snapshotOptsInit(&csnap)
	if want := uint32(unsafe.Sizeof(csnap)); csnap.structSize != want {
		t.Fatalf("webr_snapshot_opts_t size mismatch: C=%d Go=%d", csnap.structSize, want)
	}

	cfg := DefaultEngineConfig()
	engine, err := NewEngine(&cfg)
	if err != nil {
		t.Fatalf("NewEngine: %v", err)
	}
	defer engine.Close()

	session, err := engine.NewSession()
	if err != nil {
		t.Fatalf("NewSession: %v", err)
	}
	defer session.Close()

	if err := session.PollOnce(0); err != nil {
		t.Fatalf("PollOnce: %v", err)
	}

	page, err := session.NewPage()
	if err != nil {
		t.Fatalf("NewPage: %v", err)
	}
	defer page.Close()

	html := `<!doctype html><html lang="zh-CN"><head><meta charset="utf-8">
		<title>WebR purego 测试</title>
		<style>.hidden { display: none; }</style>
	</head><body><main>
		<h1>你好 purego</h1>
		<div class="hidden">HIDDEN_SECRET</div>
		<label for="kw">Keyword</label>
		<input id="kw" type="text" value="">
		<button type="button" onclick="document.getElementById('out').textContent='Go:' + document.getElementById('kw').value">Submit</button>
		<p id="out">pending</p>
	</main></body></html>`

	if err := page.LoadHTML([]byte(html), "https://purego.example.test/"); err != nil {
		t.Fatalf("LoadHTML: %v", err)
	}

	// Track A zero-copy Snapshot handle
	snap, err := page.Snapshot(nil)
	if err != nil {
		t.Fatalf("Snapshot: %v", err)
	}
	if snap.DOMEpoch() < 1 || snap.NodeCount() == 0 {
		t.Fatalf("unexpected Track A snapshot: epoch=%d nodes=%d", snap.DOMEpoch(), snap.NodeCount())
	}
	first, ok := snap.Node(0)
	if !ok || first.Role != RoleDocument {
		t.Fatalf("unexpected root node: ok=%v role=%d", ok, first.Role)
	}
	snap.Close()

	// Semantic actions: fill + click
	if _, err := page.ActJSON([]byte(`{"op":"fill","locator":{"role":"textbox","name":"Keyword"},"value":"纯Go零CGO"}`)); err != nil {
		t.Fatalf("ActJSON fill: %v", err)
	}
	if _, err := page.ActJSON([]byte(`{"op":"click","locator":{"role":"button","name":"Submit"}}`)); err != nil {
		t.Fatalf("ActJSON click: %v", err)
	}

	out, err := page.EvalJS(`document.getElementById('out').textContent`)
	if err != nil {
		t.Fatalf("EvalJS: %v", err)
	}
	var outStr string
	if err := json.Unmarshal([]byte(out), &outStr); err != nil || outStr != "Go:纯Go零CGO" {
		t.Fatalf("unexpected EvalJS result: %s (err=%v)", out, err)
	}

	snapJSON, err := page.SnapshotJSON(nil)
	if err != nil {
		t.Fatalf("SnapshotJSON: %v", err)
	}
	if strings.Contains(snapJSON, "HIDDEN_SECRET") {
		t.Fatalf("display:none text leaked into APIR snapshot")
	}
	if !strings.Contains(snapJSON, "Go:纯Go零CGO") {
		t.Fatalf("expected updated CJK text in APIR snapshot")
	}

	// Structured error check
	if _, err := page.ActJSON([]byte("{bad json")); err == nil {
		t.Fatalf("expected error on malformed action JSON")
	} else if we, ok := err.(*Error); !ok || we.Code != ErrInvalidArg {
		t.Fatalf("expected *webr.Error(ErrInvalidArg), got %#v", err)
	}
}
