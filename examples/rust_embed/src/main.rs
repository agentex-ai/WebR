//! Minimal Rust FFI embedding example using `webr-sys` against `libwebr`.
//!
//! Run:
//!   Linux:
//!     WEBR_LIB_DIR=/path/to/lib LD_LIBRARY_PATH=/path/to/lib \
//!       cargo run --manifest-path examples/rust_embed/Cargo.toml
//!   macOS:
//!     WEBR_LIB_DIR=/path/to/lib DYLD_LIBRARY_PATH=/path/to/lib \
//!       cargo run --manifest-path examples/rust_embed/Cargo.toml
//!   Windows (PowerShell):
//!     $env:WEBR_LIB_DIR="C:\path\to\lib"; $env:PATH="C:\path\to\bin;$env:PATH"
//!     cargo run --manifest-path examples\rust_embed\Cargo.toml

use std::ffi::{CStr, CString};
use std::ptr;
use std::slice;
use webr_sys as ffi;

fn take_buf(buf: &mut ffi::webr_buf_t) -> String {
    let out = if buf.data.is_null() || buf.len == 0 {
        String::new()
    } else {
        let bytes = unsafe { slice::from_raw_parts(buf.data as *const u8, buf.len) };
        String::from_utf8_lossy(bytes).into_owned()
    };
    unsafe { ffi::webr_buf_free(buf) };
    out
}

fn main() {
    unsafe {
        let ver = CStr::from_ptr(ffi::webr_version_string()).to_string_lossy();
        println!("libwebr version: {ver}");

        let mut cfg = std::mem::MaybeUninit::<ffi::webr_engine_config_t>::uninit();
        ffi::webr_engine_config_init(cfg.as_mut_ptr());
        let cfg = cfg.assume_init();

        let mut engine: *mut ffi::webr_engine_t = ptr::null_mut();
        assert_eq!(ffi::webr_engine_create(&cfg, &mut engine), ffi::webr_status::WEBR_OK);

        let mut session: *mut ffi::webr_session_t = ptr::null_mut();
        assert_eq!(ffi::webr_session_create(engine, &mut session), ffi::webr_status::WEBR_OK);

        let mut page: *mut ffi::webr_page_t = ptr::null_mut();
        assert_eq!(ffi::webr_page_create(session, &mut page), ffi::webr_status::WEBR_OK);

        let html = b"<!doctype html><html><head><title>WebR Rust Demo</title></head>\
                     <body><main><h1>Hello Rust</h1>\
                     <button type='button' onclick=\"document.getElementById('st').textContent='done'\">Run</button>\
                     <p id='st'>ready</p></main></body></html>";
        let base = CString::new("https://example.test/").unwrap();
        assert_eq!(
            ffi::webr_page_load_html(page, html.as_ptr() as *const _, html.len(), base.as_ptr()),
            ffi::webr_status::WEBR_OK
        );

        let click = br#"{"op":"click","locator":{"role":"button","name":"Run"}}"#;
        let mut act_buf = ffi::webr_buf_t { data: ptr::null_mut(), len: 0 };
        assert_eq!(
            ffi::webr_page_act_json(page, click.as_ptr() as *const _, click.len(), &mut act_buf),
            ffi::webr_status::WEBR_OK
        );
        println!("Action result: {}", take_buf(&mut act_buf));

        let script = b"document.getElementById('st').textContent";
        let mut js_buf = ffi::webr_buf_t { data: ptr::null_mut(), len: 0 };
        assert_eq!(
            ffi::webr_page_eval_js(page, script.as_ptr() as *const _, script.len(), &mut js_buf),
            ffi::webr_status::WEBR_OK
        );
        println!("JS #st       : {}", take_buf(&mut js_buf));

        let mut snap_buf = ffi::webr_buf_t { data: ptr::null_mut(), len: 0 };
        assert_eq!(
            ffi::webr_page_snapshot_json(page, ptr::null(), &mut snap_buf),
            ffi::webr_status::WEBR_OK
        );
        println!("APIR bytes   : {}", take_buf(&mut snap_buf).len());

        ffi::webr_page_destroy(page);
        ffi::webr_session_destroy(session);
        ffi::webr_engine_destroy(engine);
    }
}
