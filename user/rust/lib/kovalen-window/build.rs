// build.rs - link Kovalen's musl bridge (libkovalen-musl.a), which holds
// the window client and its flat interface (user/wm/wm_flat.c).
//
// The library is found in KOVALEN_MUSL_BRIDGE (its folder; `make app-sdk`
// names it for an app repository), else in this repository's
// build/musl/kovalen/ (`make kovalen-musl`). Nothing is compiled here: the
// bridge is built by the repository's make rules with the same flags as
// every other musl program's (docs/MUSL.md section 3.1).
use std::env;
use std::path::PathBuf;

fn main() {
    println!("cargo:rerun-if-changed=build.rs");
    println!("cargo:rerun-if-env-changed=KOVALEN_MUSL_BRIDGE");
    if env::var_os("CARGO_CFG_KOVALEN").is_none() {
        panic!(
            "kovalen-window is for Kovalen programs: build with tools/kovalen-cargo \
             (it sets --cfg=kovalen and Kovalen's musl; docs/RUST.md)"
        );
    }
    let dir = match env::var_os("KOVALEN_MUSL_BRIDGE") {
        Some(dir) => PathBuf::from(dir),
        None => {
            let here = PathBuf::from(env::var_os("CARGO_MANIFEST_DIR").expect("cargo sets it"));
            // user/rust/lib/kovalen-window -> the repository's top.
            here.join("../../../..").join("build/musl/kovalen")
        }
    };
    let lib = dir.join("libkovalen-musl.a");
    if !lib.is_file() {
        panic!(
            "kovalen-window: no {} - run 'make kovalen-musl' in Kovalen \
             (or set KOVALEN_MUSL_BRIDGE to the folder holding libkovalen-musl.a)",
            lib.display()
        );
    }
    println!("cargo:rerun-if-changed={}", lib.display());
    println!("cargo:rustc-link-search=native={}", dir.display());
    // -bundle: linked from the folder at the final link, not copied into
    // this crate's rlib - so a rebuilt bridge is always the one linked.
    println!("cargo:rustc-link-lib=static:-bundle=kovalen-musl");
}
