//! Finds code that reaches an import through its address-table slot.
//!
//! x64 code reaches an import with a RIP-relative operand: `call [rip+d]`,
//! `jmp [rip+d]` or `mov reg, [rip+d]` (then an indirect call or a retpoline
//! thunk). The scan reads executable sections from the file and reports each
//! such instruction whose operand lands on one of the library's slots.

use crate::pe;
use std::{
    collections::HashMap,
    io::{self, Read, Seek, SeekFrom},
};

const SCN_EXECUTE: u32 = 0x2000_0000;
const MAX_SITES_SHOWN: usize = 8;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Kind {
    Call,
    Jump,
    Load,
    /// `call rel32` to a `jmp [rip+slot]` thunk.
    ThunkCall,
}

pub struct Site {
    /// RVA of the instruction's opcode byte (after any REX prefix).
    pub rva: u32,
    pub kind: Kind,
}

/// Every RIP-relative call, jump or load in `code` (loaded at `code_rva`)
/// whose target is a key of `slots`, grouped by slot value.
pub fn scan<T: Copy + Eq + std::hash::Hash>(
    code: &[u8],
    code_rva: u32,
    slots: &HashMap<u32, T>,
) -> HashMap<T, Vec<Site>> {
    let mut found: HashMap<T, Vec<Site>> = HashMap::new();
    // Each candidate is opcode, ModRM with mod=00 rm=101, then disp32.
    for at in 0..code.len().saturating_sub(5) {
        let (opcode, modrm) = (code[at], code[at + 1]);
        if modrm & 0xc7 != 0x05 {
            continue;
        }
        let kind = match (opcode, (modrm >> 3) & 7) {
            (0xff, 2) => Kind::Call,
            (0xff, 4) => Kind::Jump,
            (0x8b, _) => Kind::Load,
            _ => continue,
        };
        let disp = i32::from_le_bytes(code[at + 2..at + 6].try_into().unwrap());
        let end = i64::from(code_rva) + at as i64 + 6;
        let Ok(target) = u32::try_from(end + i64::from(disp)) else {
            continue;
        };
        if let Some(&slot) = slots.get(&target) {
            found.entry(slot).or_default().push(Site {
                rva: code_rva + at as u32,
                kind,
            });
        }
    }
    found
}

/// Every `call rel32` in `code` whose target is a key of `thunks`. A byte
/// pattern can match by chance, so a site is a candidate, not proof.
pub fn scan_thunk_calls<T: Copy + Eq + std::hash::Hash>(
    code: &[u8],
    code_rva: u32,
    thunks: &HashMap<u32, T>,
) -> HashMap<T, Vec<Site>> {
    let mut found: HashMap<T, Vec<Site>> = HashMap::new();
    for at in 0..code.len().saturating_sub(4) {
        if code[at] != 0xe8 {
            continue;
        }
        let disp = i32::from_le_bytes(code[at + 1..at + 5].try_into().unwrap());
        let end = i64::from(code_rva) + at as i64 + 5;
        let Ok(target) = u32::try_from(end + i64::from(disp)) else {
            continue;
        };
        if let Some(&thunk) = thunks.get(&target) {
            found.entry(thunk).or_default().push(Site {
                rva: code_rva + at as u32,
                kind: Kind::ThunkCall,
            });
        }
    }
    found
}

/// Prints call sites for each import from `library`, at the preferred base.
pub fn report(file: &mut (impl Read + Seek), library: &str) -> io::Result<()> {
    let image = pe::read(file)?;
    let mut slots = HashMap::new();
    let mut names = Vec::new();
    for imported in image
        .imports
        .iter()
        .filter(|l| l.name.eq_ignore_ascii_case(library))
    {
        for (index, symbol) in imported.symbols.iter().enumerate() {
            let slot = imported.address_table + 8 * index as u32;
            slots.insert(slot, names.len());
            names.push(match symbol {
                pe::Symbol::Name(name) => name.clone(),
                pe::Symbol::Ordinal(ordinal) => format!("#{ordinal}"),
            });
        }
    }
    if names.is_empty() {
        return Err(io::Error::new(
            io::ErrorKind::NotFound,
            format!("{library} is not a static import"),
        ));
    }

    let mut sections = Vec::new();
    for section in image
        .sections
        .iter()
        .filter(|s| s.characteristics & SCN_EXECUTE != 0 && s.raw_size != 0)
    {
        let mut code = vec![0; section.raw_size.min(section.virtual_size.max(1)) as usize];
        file.seek(SeekFrom::Start(u64::from(section.raw_offset)))?;
        file.read_exact(&mut code)?;
        sections.push((section.address, code));
    }

    let mut sites: HashMap<usize, Vec<Site>> = HashMap::new();
    for (address, code) in &sections {
        for (slot, mut found) in scan(code, *address, &slots) {
            sites.entry(slot).or_default().append(&mut found);
        }
    }
    // A jump through the slot is an import thunk. Follow direct calls to it.
    let thunks: HashMap<u32, usize> = sites
        .iter()
        .flat_map(|(&index, found)| {
            found
                .iter()
                .filter(|site| site.kind == Kind::Jump)
                .map(move |site| (site.rva, index))
        })
        .collect();
    for (address, code) in &sections {
        for (index, mut found) in scan_thunk_calls(code, *address, &thunks) {
            sites.entry(index).or_default().append(&mut found);
        }
    }

    println!("{library}: {} imports", names.len());
    for (index, name) in names.iter().enumerate() {
        let found = sites.remove(&index).unwrap_or_default();
        let count = |kind| found.iter().filter(|s| s.kind == kind).count();
        println!(
            "  {name}: {} calls, {} jumps, {} loads, {} calls through thunks",
            count(Kind::Call),
            count(Kind::Jump),
            count(Kind::Load),
            count(Kind::ThunkCall)
        );
        for site in found.iter().take(MAX_SITES_SHOWN) {
            println!(
                "    0x{:x} {:?}",
                image.image_base + u64::from(site.rva),
                site.kind
            );
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn finds_calls_jumps_and_loads_through_a_slot() {
        // call [rip+0x1a]; jmp [rip+0x14]; mov rax,[rip+0xd]; call [rip+0]
        let code = [
            0xff, 0x15, 0x1a, 0, 0, 0, //
            0xff, 0x25, 0x14, 0, 0, 0, //
            0x48, 0x8b, 0x05, 0x0d, 0, 0, 0, //
            0xff, 0x15, 0, 0, 0, 0,
        ];
        let slots = HashMap::from([(0x1000 + 0x20, "slot")]);
        let found = scan(&code, 0x1000, &slots);
        let kinds: Vec<_> = found["slot"].iter().map(|s| (s.rva, s.kind)).collect();
        assert_eq!(
            kinds,
            [
                (0x1000, Kind::Call),
                (0x1006, Kind::Jump),
                (0x100d, Kind::Load)
            ]
        );
    }
}
