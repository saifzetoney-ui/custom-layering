use std::{
    env,
    path::{Path, PathBuf},
    process::Command,
};

fn main() {
    println!("cargo:rerun-if-changed=fixtures/timing_guest.rs");
    println!("cargo:rerun-if-changed=fixtures/graphics_guest.rs");
    println!("cargo:rerun-if-changed=fixtures/graphics_imports.rs");
    println!("cargo:rerun-if-changed=fixtures/relocation_probe.rs");
    println!("cargo:rerun-if-changed=fixtures/entry_probe.rs");
    println!("cargo:rerun-if-changed=fixtures/tls_probe.rs");
    println!("cargo:rerun-if-changed=fixtures/tls_carrier.rs");
    println!("cargo:rerun-if-changed=fixtures/launcher.rs");
    println!("cargo:rerun-if-changed=src/guest_abi.rs");
    println!("cargo:rerun-if-changed=src/graphics_abi.rs");
    if env::var("CARGO_CFG_TARGET_OS").as_deref() != Ok("windows")
        || env::var("CARGO_CFG_TARGET_ARCH").as_deref() != Ok("x86_64")
    {
        return;
    }

    let out = PathBuf::from(env::var_os("OUT_DIR").expect("Cargo sets OUT_DIR"));
    for (source, dll) in [
        ("fixtures/timing_guest.rs", "xbox_compat_timing_guest.dll"),
        (
            "fixtures/graphics_imports.rs",
            "xbox_compat_graphics_imports.dll",
        ),
        (
            "fixtures/graphics_guest.rs",
            "xbox_compat_graphics_guest.dll",
        ),
    ] {
        build_fixture(source, &out.join(dll), "cdylib", &[]);
    }
    build_fixture(
        "fixtures/relocation_probe.rs",
        &out.join("xbox_compat_relocation_probe.exe"),
        "bin",
        &[],
    );
    // No runtime library: the loader binds every import and enters directly.
    build_fixture(
        "fixtures/entry_probe.rs",
        &out.join("xbox_compat_entry_probe.exe"),
        "bin",
        &[
            "-Copt-level=1",
            "-Cdebug-assertions=off",
            "-Clink-arg=/ENTRY:xbox_compat_probe_entry",
            "-Clink-arg=/NODEFAULTLIB",
            "-Clink-arg=/SUBSYSTEM:CONSOLE",
        ],
    );
    build_fixture(
        "fixtures/tls_probe.rs",
        &out.join("xbox_compat_tls_probe.exe"),
        "bin",
        &[
            "-Copt-level=1",
            "-Cdebug-assertions=off",
            "-Clink-arg=/ENTRY:xbox_compat_tls_probe_entry",
            "-Clink-arg=/NODEFAULTLIB",
            "-Clink-arg=/SUBSYSTEM:CONSOLE",
        ],
    );
    // Game-run host: no TLS directory, so the carrier it loads first gets
    // TLS index 0. It must not link anything that brings TLS in.
    build_fixture(
        "fixtures/launcher.rs",
        &out.join("xbox_compat_launcher.exe"),
        "bin",
        &[
            "-Copt-level=1",
            "-Cdebug-assertions=off",
            "-Clink-arg=/ENTRY:xbox_compat_launcher_main",
            "-Clink-arg=/NODEFAULTLIB",
            "-Clink-arg=/SUBSYSTEM:CONSOLE",
            // GTA VI's main thread asks for 1 MiB; reserve room for more.
            "-Clink-arg=/STACK:0x1000000",
        ],
    );
    // Loaded by Windows from a patched copy. Its only import is kernel32.
    build_fixture(
        "fixtures/tls_carrier.rs",
        &out.join("xbox_compat_tls_carrier.dll"),
        "cdylib",
        &[
            "-Copt-level=1",
            "-Cdebug-assertions=off",
            "-Clink-arg=/ENTRY:xbox_compat_carrier_main",
            "-Clink-arg=/NODEFAULTLIB",
        ],
    );
}

fn build_fixture(source: &str, output: &Path, crate_type: &str, extra: &[&str]) {
    let result = Command::new(env::var_os("RUSTC").expect("Cargo sets RUSTC"))
        .args([
            "--crate-type",
            crate_type,
            "--edition=2021",
            "-C",
            "panic=abort",
        ])
        .args(extra)
        .arg("--target")
        .arg(env::var_os("TARGET").expect("Cargo sets TARGET"))
        .arg("-o")
        .arg(output)
        .arg(source)
        .status()
        .unwrap_or_else(|err| panic!("starting rustc for {source}: {err}"));
    assert!(result.success(), "compiling {source} failed");
}
