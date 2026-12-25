use std::env;

fn main() {
    println!("cargo:rerun-if-env-changed=WEBR_LIB_DIR");

    if let Ok(dir) = env::var("WEBR_LIB_DIR") {
        if !dir.is_empty() {
            println!("cargo:rustc-link-search=native={dir}");
        }
    }
    println!("cargo:rustc-link-lib=dylib=webr");
}
