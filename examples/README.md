# WebR In-Process Embedding Examples (`libwebr`)

All examples below embed WebR **directly in-process** via the single self-contained shared library (`libwebr.so` / `libwebr.dylib` / `webr.dll`) — **no `webrd` daemon executable is required**.

> Assuming you downloaded and unpacked a `libwebr-<ver>-<target>` Release archive into `$SDK` (containing `lib/` or `bin/` + `include/` + `bindings/python/`):

| Language | Example | Binding Used |
| :--- | :--- | :--- |
| **Python (`ctypes`)** | [`python_embed.py`](python_embed.py) | [`bindings/python/webr.py`](../bindings/python/webr.py) (zero pip deps) |
| **C11** | [`c_embed.c`](c_embed.c) | [`include/webr/webr.h`](../include/webr/webr.h) |
| **C++17 (RAII)** | [`cpp_embed.cpp`](cpp_embed.cpp) | [`include/webr/webr.h`](../include/webr/webr.h) |
| **Rust (`webr-sys`)** | [`rust_embed/src/main.rs`](rust_embed/src/main.rs) | [`bindings/rust/webr-sys`](../bindings/rust/webr-sys) |
| **Go (`purego`, `CGO_ENABLED=0`)** | [`go_embed/main.go`](go_embed/main.go) | [`bindings/go/webr`](../bindings/go/webr) (zero C compiler) |
| **AIOS Host Hooks (C11)** | [`aios_host_example.c`](aios_host_example.c) | [`include/webr/webr.h`](../include/webr/webr.h) |

## Quick Run Commands

### 1. Python (`ctypes` — only needs `libwebr.so` / `libwebr.dylib` / `webr.dll`)
```bash
# Linux / macOS
WEBR_LIB_PATH="$SDK/lib/libwebr.so" python3 examples/python_embed.py

# Windows PowerShell
$env:WEBR_LIB_PATH = "$SDK\bin\webr.dll"
python examples\python_embed.py
```

### 2. C11
```bash
# Linux / macOS
cc -std=c11 -O2 -I"$SDK/include" examples/c_embed.c \
   -L"$SDK/lib" -lwebr -Wl,-rpath,"$SDK/lib" -o c_embed && ./c_embed

# Windows (MSVC x64 Developer Prompt)
cl /std:c11 /utf-8 /O2 /DWEBR_USING_SHARED /I"%SDK%\include" examples\c_embed.c ^
   /link /LIBPATH:"%SDK%\lib" webr.lib /OUT:c_embed.exe
set PATH=%SDK%\bin;%PATH%
c_embed.exe
```

### 3. C++17 (RAII)
```bash
# Linux / macOS
c++ -std=c++17 -O2 -I"$SDK/include" examples/cpp_embed.cpp \
    -L"$SDK/lib" -lwebr -Wl,-rpath,"$SDK/lib" -o cpp_embed && ./cpp_embed

# Windows (MSVC x64 Developer Prompt)
cl /std:c++17 /EHsc /utf-8 /O2 /DWEBR_USING_SHARED /I"%SDK%\include" examples\cpp_embed.cpp ^
   /link /LIBPATH:"%SDK%\lib" webr.lib /OUT:cpp_embed.exe
set PATH=%SDK%\bin;%PATH%
cpp_embed.exe
```

### 4. Rust (`webr-sys`)
```bash
# Linux
WEBR_LIB_DIR="$SDK/lib" LD_LIBRARY_PATH="$SDK/lib" \
  cargo run --manifest-path examples/rust_embed/Cargo.toml

# macOS
WEBR_LIB_DIR="$SDK/lib" DYLD_LIBRARY_PATH="$SDK/lib" \
  cargo run --manifest-path examples/rust_embed/Cargo.toml

# Windows PowerShell
$env:WEBR_LIB_DIR = "$SDK\lib"
$env:PATH = "$SDK\bin;$env:PATH"
cargo run --manifest-path examples\rust_embed\Cargo.toml
```

### 5. Go (`purego`, `CGO_ENABLED=0` — zero C compiler needed)
```bash
# Linux / macOS
cd examples/go_embed
CGO_ENABLED=0 WEBR_LIB_PATH="$SDK/lib/libwebr.so" go run .

# Windows PowerShell
cd examples\go_embed
$env:CGO_ENABLED = "0"
$env:WEBR_LIB_PATH = "$SDK\bin\webr.dll"
go run .
```
