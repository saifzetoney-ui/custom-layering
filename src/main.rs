use std::{env, fs::File, io, path::Path, process::ExitCode};
#[cfg(windows)]
use xbox_compat_layer::render;
#[cfg(all(windows, target_arch = "x86_64"))]
use xbox_compat_layer::{guest, loader};
use xbox_compat_layer::{pe, xrefs};

fn inspect(path: &Path, show_symbols: bool) -> io::Result<()> {
    let image = pe::read(&mut File::open(path)?)?;
    let architecture = match image.machine {
        0x8664 => "x86-64",
        0x014c => "x86",
        0xaa64 => "ARM64",
        _ => "unknown",
    };
    println!("File: {}", path.display());
    println!("Architecture: {architecture} (0x{:04x})", image.machine);
    println!(
        "Format: {}",
        if image.is_pe32_plus { "PE32+" } else { "PE32" }
    );
    println!("Entry point RVA: 0x{:x}", image.entry);
    println!("Image size: {} bytes", image.image_size);
    println!("Preferred image base: 0x{:x}", image.image_base);
    println!("Headers: {} bytes", image.headers_size);
    if let Some((address, size)) = image.relocations {
        println!("Base relocations: RVA 0x{address:x}, {size} bytes");
    }
    println!("Sections ({}):", image.sections.len());
    for section in &image.sections {
        println!(
            "  {:8?} RVA 0x{:08x}, {} bytes in memory, {} bytes on disk",
            section.name, section.address, section.virtual_size, section.raw_size
        );
    }
    let symbol_count: usize = image
        .imports
        .iter()
        .map(|library| library.symbols.len())
        .sum();
    println!(
        "Static imports ({symbol_count} symbols across {} libraries):",
        image.imports.len()
    );
    for library in image.imports {
        println!("  {} ({})", library.name, library.symbols.len());
        if show_symbols {
            println!(
                "    Import tables: lookup RVA 0x{:x}, address RVA 0x{:x}",
                library.lookup_table, library.address_table
            );
            for symbol in library.symbols {
                match symbol {
                    pe::Symbol::Name(name) => println!("    {name}"),
                    pe::Symbol::Ordinal(ordinal) => println!("    #{ordinal}"),
                }
            }
        }
    }
    Ok(())
}

fn main() -> ExitCode {
    let args: Vec<_> = env::args_os().skip(1).collect();
    let result = match args.as_slice() {
        [command, file] if command == "inspect" => {
            inspect(Path::new(file), false).map_err(|err| format!("Inspection failed: {err}"))
        }
        [command, file, option] if command == "inspect" && option == "--symbols" => {
            inspect(Path::new(file), true).map_err(|err| format!("Inspection failed: {err}"))
        }
        [command] if command == "dx12-smoke" => dx12_smoke(),
        [command] if command == "guest-smoke" => guest_smoke(),
        [command] if command == "guest-graphics-smoke" => guest_graphics_smoke(),
        [command] if command == "loader-smoke" => loader_smoke(),
        [command, file] if command == "game-dry-run" => game_dry_run(Path::new(file)),
        [command, file] if command == "game-run" => game_run(Path::new(file)),
        [command, file, library] if command == "import-xrefs" => File::open(file)
            .and_then(|mut file| xrefs::report(&mut file, &library.to_string_lossy()))
            .map_err(|err| format!("Import scan failed: {err}")),
        _ => {
            eprintln!("Usage: xbox-compat inspect <executable> [--symbols]");
            eprintln!("       xbox-compat dx12-smoke");
            eprintln!("       xbox-compat guest-smoke");
            eprintln!("       xbox-compat guest-graphics-smoke");
            eprintln!("       xbox-compat loader-smoke");
            eprintln!("       xbox-compat game-dry-run <executable>");
            eprintln!("       xbox-compat game-run <executable>");
            eprintln!("       xbox-compat import-xrefs <executable> <library>");
            return ExitCode::from(2);
        }
    };
    match result {
        Ok(()) => ExitCode::SUCCESS,
        Err(err) => {
            eprintln!("{err}");
            ExitCode::FAILURE
        }
    }
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn loader_smoke() -> Result<(), String> {
    loader::smoke().map_err(|err| format!("Loader smoke test failed: {err}"))
}

#[cfg(not(all(windows, target_arch = "x86_64")))]
fn loader_smoke() -> Result<(), String> {
    Err("The loader smoke test requires x86-64 Windows.".into())
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn game_dry_run(path: &Path) -> Result<(), String> {
    loader::dry_run(path).map_err(|err| format!("Game dry run failed: {err}"))
}

#[cfg(not(all(windows, target_arch = "x86_64")))]
fn game_dry_run(_: &Path) -> Result<(), String> {
    Err("The game dry run requires x86-64 Windows.".into())
}

/// Runs the game in a launcher process with no TLS of its own, so the game
/// image gets TLS index 0, and waits for it.
#[cfg(all(windows, target_arch = "x86_64"))]
fn game_run(path: &Path) -> Result<(), String> {
    let run = || -> io::Result<std::process::ExitStatus> {
        let folder = env::current_exe()?
            .parent()
            .map(Path::to_path_buf)
            .ok_or_else(|| io::Error::other("this executable has no folder"))?;
        let layer = folder.join("xbox_compat_layer.dll");
        if !layer.exists() {
            return Err(io::Error::other(format!(
                "{} is missing; build the library",
                layer.display()
            )));
        }
        let run_dir = folder.join("game-run");
        std::process::Command::new(loader::LAUNCHER)
            .env("XBOX_COMPAT_LAYER", &layer)
            .env("XBOX_COMPAT_GAME", std::path::absolute(path)?)
            .env("XBOX_COMPAT_RUN_DIR", &run_dir)
            .status()
    };
    let status = run().map_err(|err| format!("Game run failed: {err}"))?;
    match status.code() {
        Some(0) => Ok(()),
        Some(code) => Err(format!("Game process exited with 0x{:08x}", code as u32)),
        None => Err("Game process ended without an exit code".into()),
    }
}

#[cfg(not(all(windows, target_arch = "x86_64")))]
fn game_run(_: &Path) -> Result<(), String> {
    Err("Running a game requires x86-64 Windows.".into())
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn guest_smoke() -> Result<(), String> {
    guest::smoke().map_err(|err| format!("Guest smoke test failed: {err}"))
}

#[cfg(not(all(windows, target_arch = "x86_64")))]
fn guest_smoke() -> Result<(), String> {
    Err("The guest smoke test requires x86-64 Windows.".into())
}

#[cfg(windows)]
fn dx12_smoke() -> Result<(), String> {
    render::smoke().map_err(|err| format!("Direct3D 12 smoke test failed: {err}"))
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn guest_graphics_smoke() -> Result<(), String> {
    guest::graphics_smoke().map_err(|err| format!("Guest graphics smoke test failed: {err}"))
}

#[cfg(not(all(windows, target_arch = "x86_64")))]
fn guest_graphics_smoke() -> Result<(), String> {
    Err("The guest graphics smoke test requires x86-64 Windows.".into())
}

#[cfg(not(windows))]
fn dx12_smoke() -> Result<(), String> {
    Err("The Direct3D 12 smoke test requires Windows.".into())
}
