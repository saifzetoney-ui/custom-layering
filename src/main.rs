#[cfg(all(windows, target_arch = "x86_64"))]
mod guest;
#[cfg(all(windows, target_arch = "x86_64"))]
mod guest_abi;
mod pe;
#[cfg(windows)]
mod render;

use std::{env, fs::File, io, path::Path, process::ExitCode};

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
        _ => {
            eprintln!("Usage: xbox-compat inspect <executable> [--symbols]");
            eprintln!("       xbox-compat dx12-smoke");
            eprintln!("       xbox-compat guest-smoke");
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

#[cfg(not(windows))]
fn dx12_smoke() -> Result<(), String> {
    Err("The Direct3D 12 smoke test requires Windows.".into())
}
