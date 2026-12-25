// Minimal pure-Go (CGO_ENABLED=0, purego) embedding example for WebR (libwebr).
//
// Zero C compiler required! Just point WEBR_LIB_PATH to libwebr.so / libwebr.dylib / webr.dll:
//
//   Linux / macOS:
//     cd examples/go_embed
//     CGO_ENABLED=0 WEBR_LIB_PATH=/path/to/libwebr.so go run .
//
//   Windows (PowerShell):
//     cd examples\go_embed
//     $env:CGO_ENABLED="0"; $env:WEBR_LIB_PATH="C:\path\to\bin\webr.dll"; go run .
package main

import (
	"fmt"
	"log"

	"github.com/webr-project/webr/bindings/go/webr"
)

const demoHTML = `<!doctype html>
<html lang="zh-CN">
<head><meta charset="utf-8"><title>WebR purego Demo</title></head>
<body>
  <main>
    <h1>Hello purego (CGO_ENABLED=0)</h1>
    <label for="kw">Keyword</label>
    <input id="kw" type="text" value="">
    <button type="button" onclick="document.getElementById('out').textContent='Go:' + document.getElementById('kw').value">Submit</button>
    <p id="out">pending</p>
  </main>
</body>
</html>`

func main() {
	// Auto-loads from WEBR_LIB_PATH (or call webr.LoadLibrary("/custom/path/libwebr.so"))
	libPath, err := webr.LoadLibrary("")
	if err != nil {
		log.Fatal(err)
	}
	fmt.Printf("Loaded %s (libwebr v%s)\n", libPath, webr.Version())

	cfg := webr.DefaultEngineConfig()
	engine, err := webr.NewEngine(&cfg)
	if err != nil {
		log.Fatal(err)
	}
	defer engine.Close()

	session, err := engine.NewSession()
	if err != nil {
		log.Fatal(err)
	}
	defer session.Close()

	page, err := session.NewPage()
	if err != nil {
		log.Fatal(err)
	}
	defer page.Close()

	// 1. Load offline HTML (or call page.Navigate("https://example.com", nil))
	if err := page.LoadHTML([]byte(demoHTML), "https://example.test/"); err != nil {
		log.Fatal(err)
	}

	// 2. Renderless semantic actions
	if _, err := page.ActJSON([]byte(`{"op":"fill","locator":{"role":"textbox","name":"Keyword"},"value":"WebR purego"}`)); err != nil {
		log.Fatal(err)
	}
	if _, err := page.ActJSON([]byte(`{"op":"click","locator":{"role":"button","name":"Submit"}}`)); err != nil {
		log.Fatal(err)
	}

	// 3. Evaluate JS & inspect Track A + JSON APIR snapshots
	out, err := page.EvalJS(`document.getElementById('out').textContent`)
	if err != nil {
		log.Fatal(err)
	}
	fmt.Println("DOM #out :", out)

	snap, err := page.Snapshot(nil)
	if err != nil {
		log.Fatal(err)
	}
	fmt.Printf("Track A  : epoch=%d nodes=%d\n", snap.DOMEpoch(), snap.NodeCount())
	snap.Close()

	snapJSON, err := page.SnapshotJSON(nil)
	if err != nil {
		log.Fatal(err)
	}
	fmt.Printf("APIR JSON: %d bytes\n", len(snapJSON))
}
