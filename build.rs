use std::{env, path::PathBuf, process::Command};

fn main() {
    println!("cargo:rerun-if-changed=fixtures/timing_guest.rs");
    println!("cargo:rerun-if-changed=src/guest_abi.rs");
    if env::var("CARGO_CFG_TARGET_OS").as_deref() != Ok("windows")
        || env::var("CARGO_CFG_TARGET_ARCH").as_deref() != Ok("x86_64")
    {
        return;
    }

    let guest = PathBuf::from(env::var_os("OUT_DIR").expect("Cargo sets OUT_DIR"))
        .join("xbox_compat_timing_guest.dll");
    let result = Command::new(env::var_os("RUSTC").expect("Cargo sets RUSTC"))
        .args(["--crate-type=cdylib", "--edition=2021", "-C", "panic=abort"])
        .arg("--target")
        .arg(env::var_os("TARGET").expect("Cargo sets TARGET"))
        .arg("-o")
        .arg(guest)
        .arg("fixtures/timing_guest.rs")
        .status()
        .expect("start rustc for the timing guest");
    assert!(result.success(), "compiling the timing guest failed");
}
