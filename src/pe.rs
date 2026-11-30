//! Read-only PE metadata for planning the loader.

use std::io::{self, Read, Seek, SeekFrom};

const IMPORT_DESCRIPTOR_SIZE: u32 = 20;
const MAX_IMPORTS: usize = 65_536;
const MAX_LIBRARIES: usize = 4_096;
const MAX_NAME: usize = 4_096;

pub struct Image {
    pub machine: u16,
    pub is_pe32_plus: bool,
    pub entry: u32,
    pub image_size: u32,
    pub image_base: u64,
    pub headers_size: u32,
    /// SizeOfStackReserve: the main thread's stack size.
    #[cfg_attr(not(all(windows, target_arch = "x86_64")), allow(dead_code))]
    pub stack_reserve: u64,
    pub relocations: Option<(u32, u32)>,
    pub tls: Option<(u32, u32)>,
    pub exceptions: Option<(u32, u32)>,
    pub sections: Vec<Section>,
    pub imports: Vec<Library>,
}

pub struct Section {
    pub name: String,
    pub address: u32,
    pub virtual_size: u32,
    pub raw_offset: u32,
    pub raw_size: u32,
    pub characteristics: u32,
}

pub struct Library {
    pub name: String,
    pub address_table: u32,
    pub lookup_table: u32,
    pub symbols: Vec<Symbol>,
}

pub enum Symbol {
    Name(String),
    Ordinal(u16),
}

pub fn read(file: &mut (impl Read + Seek)) -> io::Result<Image> {
    let file_size = file.seek(SeekFrom::End(0))?;
    let dos = read_at::<64>(file, 0)?;
    if &dos[..2] != b"MZ" {
        return Err(invalid("missing DOS signature"));
    }

    let pe_offset = u64::from(word32(&dos, 60));
    let coff = read_at::<24>(file, pe_offset)?;
    if &coff[..4] != b"PE\0\0" {
        return Err(invalid("missing PE signature"));
    }
    let machine = word16(&coff, 4);
    let section_count = word16(&coff, 6);
    if !(1..=96).contains(&section_count) {
        return Err(invalid("section count outside the Windows PE limit"));
    }
    let optional_size = usize::from(word16(&coff, 20));
    let mut optional = vec![0; optional_size];
    file.read_exact(&mut optional)?;
    let magic = optional
        .get(..2)
        .ok_or_else(|| invalid("missing optional header"))?;
    let directory_offset = match word16(magic, 0) {
        0x10b => 96,
        0x20b => 112,
        _ => return Err(invalid("unsupported optional header format")),
    };
    if optional.len() < directory_offset {
        return Err(invalid("incomplete optional header"));
    }
    let entry = word32(&optional, 16);
    let image_size = word32(&optional, 56);
    let headers_size = word32(&optional, 60);
    let section_table_end = pe_offset + 24 + optional_size as u64 + u64::from(section_count) * 40;
    if section_table_end > u64::from(headers_size)
        || headers_size > image_size
        || u64::from(headers_size) > file_size
        || entry >= image_size
    {
        return Err(invalid("invalid image, headers or entry point size"));
    }
    let directory_count = word32(&optional, directory_offset - 4) as usize;
    if directory_count > (optional.len() - directory_offset) / 8 {
        return Err(invalid("data directory count exceeds optional header size"));
    }

    let mut sections = Vec::with_capacity(usize::from(section_count));
    for _ in 0..section_count {
        let mut header = [0; 40];
        file.read_exact(&mut header)?;
        let name_size = header[..8].iter().position(|&b| b == 0).unwrap_or(8);
        let section = Section {
            name: String::from_utf8_lossy(&header[..name_size]).into_owned(),
            virtual_size: word32(&header, 8),
            address: word32(&header, 12),
            raw_size: word32(&header, 16),
            raw_offset: word32(&header, 20),
            characteristics: word32(&header, 36),
        };
        if u64::from(section.address) + u64::from(section.mapped_size()) > u64::from(image_size)
            || (section.raw_size != 0
                && (section.raw_offset < headers_size
                    || u64::from(section.raw_offset) + u64::from(section.raw_size) > file_size))
        {
            return Err(invalid("section extends beyond the image or file"));
        }
        if section.mapped_size() != 0
            && (section.address < headers_size
                || sections
                    .iter()
                    .any(|other: &Section| section.overlaps(other)))
        {
            return Err(invalid("overlapping virtual sections or headers"));
        }
        sections.push(section);
    }

    let is_pe32_plus = directory_offset == 112;
    let image_base = if is_pe32_plus {
        u64::from_le_bytes(optional[24..32].try_into().unwrap())
    } else {
        u64::from(word32(&optional, 28))
    };
    let stack_reserve = if is_pe32_plus {
        u64::from_le_bytes(optional[72..80].try_into().unwrap())
    } else {
        u64::from(word32(&optional, 72))
    };
    let directory = |index: usize| {
        (directory_count > index)
            .then(|| {
                let offset = directory_offset + index * 8;
                (word32(&optional, offset), word32(&optional, offset + 4))
            })
            .filter(|&(address, size)| address != 0 || size != 0)
    };
    let relocations = directory(5);
    let tls = directory(9);
    let exceptions = directory(3);
    let mut imports = Vec::new();
    if directory_count >= 2 {
        let address = word32(&optional, directory_offset + 8);
        let size = word32(&optional, directory_offset + 12);
        if address != 0 || size != 0 {
            if address == 0 || size < IMPORT_DESCRIPTOR_SIZE {
                return Err(invalid("incomplete import directory"));
            }
            imports = ImportReader {
                file,
                sections: &sections,
                headers_size,
                is_pe32_plus,
            }
            .libraries(address, size)?;
        }
    }

    Ok(Image {
        machine,
        is_pe32_plus,
        entry,
        image_size,
        image_base,
        headers_size,
        stack_reserve,
        relocations,
        tls,
        exceptions,
        sections,
        imports,
    })
}

impl Image {
    /// File offset of `size` bytes at `address`, if one section's raw data
    /// holds all of them.
    #[cfg_attr(not(all(windows, target_arch = "x86_64")), allow(dead_code))]
    pub fn file_offset(&self, address: u32, size: u32) -> Option<u64> {
        let end = address.checked_add(size)?;
        self.sections.iter().find_map(|section| {
            (address >= section.address && end <= section.address + section.raw_size)
                .then(|| u64::from(section.raw_offset) + u64::from(address - section.address))
        })
    }
}

impl Section {
    pub fn mapped_size(&self) -> u32 {
        self.virtual_size.max(self.raw_size)
    }

    fn overlaps(&self, other: &Self) -> bool {
        other.mapped_size() != 0
            && self.address < other.address + other.mapped_size()
            && other.address < self.address + self.mapped_size()
    }
}

struct ImportReader<'a, R> {
    file: &'a mut R,
    sections: &'a [Section],
    headers_size: u32,
    is_pe32_plus: bool,
}

impl<R: Read + Seek> ImportReader<'_, R> {
    fn libraries(&mut self, address: u32, size: u32) -> io::Result<Vec<Library>> {
        let mut libraries = Vec::new();
        let mut remaining_symbols = MAX_IMPORTS;
        for index in 0..size / IMPORT_DESCRIPTOR_SIZE {
            let descriptor = self.read::<20>(add_rva(address, index * IMPORT_DESCRIPTOR_SIZE)?)?;
            if descriptor == [0; 20] {
                return Ok(libraries);
            }
            if libraries.len() == MAX_LIBRARIES {
                return Err(invalid("too many imported libraries"));
            }
            let lookup = word32(&descriptor, 0);
            let name = word32(&descriptor, 12);
            let address_table = word32(&descriptor, 16);
            if name == 0 || address_table == 0 {
                return Err(invalid(
                    "import descriptor is missing its name or address table",
                ));
            }
            let lookup_table = if lookup == 0 { address_table } else { lookup };
            libraries.push(Library {
                name: self.name(name)?,
                address_table,
                lookup_table,
                symbols: self.symbols(lookup_table, &mut remaining_symbols)?,
            });
        }
        Err(invalid("unterminated import directory"))
    }

    fn symbols(&mut self, mut address: u32, remaining: &mut usize) -> io::Result<Vec<Symbol>> {
        let (width, flag) = if self.is_pe32_plus {
            (8, 1u64 << 63)
        } else {
            (4, 1u64 << 31)
        };
        let mut symbols = Vec::new();
        loop {
            let value = if self.is_pe32_plus {
                u64::from_le_bytes(self.read(address)?)
            } else {
                u64::from(u32::from_le_bytes(self.read(address)?))
            };
            if value == 0 {
                return Ok(symbols);
            }
            *remaining = remaining
                .checked_sub(1)
                .ok_or_else(|| invalid("too many imported symbols"))?;
            let symbol = if value & flag != 0 {
                if value & !(flag | 0xffff) != 0 {
                    return Err(invalid("invalid ordinal import"));
                }
                Symbol::Ordinal(value as u16)
            } else {
                if value > 0x7fff_ffff {
                    return Err(invalid("invalid import name address"));
                }
                // A named import starts with a two-byte export lookup hint.
                self.read::<2>(value as u32)?;
                Symbol::Name(self.name(add_rva(value as u32, 2)?)?)
            };
            symbols.push(symbol);
            address = add_rva(address, width)?;
        }
    }

    fn read<const N: usize>(&mut self, address: u32) -> io::Result<[u8; N]> {
        let (offset, available) = self.file_range(address)?;
        if N > available as usize {
            return Err(invalid("import entry crosses the end of its file region"));
        }
        read_at(self.file, offset)
    }

    fn name(&mut self, address: u32) -> io::Result<String> {
        let (offset, available) = self.file_range(address)?;
        self.file.seek(SeekFrom::Start(offset))?;
        let mut name = Vec::new();
        let mut unread = (available as usize).min(MAX_NAME);
        while unread != 0 {
            let mut buffer = [0; 128];
            let size = unread.min(buffer.len());
            self.file.read_exact(&mut buffer[..size])?;
            if let Some(end) = buffer[..size].iter().position(|&b| b == 0) {
                name.extend_from_slice(&buffer[..end]);
                if !name.is_empty() && name.iter().all(|b| b.is_ascii_graphic()) {
                    return String::from_utf8(name).map_err(io::Error::other);
                }
                return Err(invalid("invalid characters in import name"));
            }
            name.extend_from_slice(&buffer[..size]);
            unread -= size;
        }
        Err(invalid("unterminated or oversized import name"))
    }

    fn file_range(&self, address: u32) -> io::Result<(u64, u32)> {
        if address < self.headers_size {
            return Ok((u64::from(address), self.headers_size - address));
        }
        for section in self.sections {
            if let Some(delta) = address.checked_sub(section.address) {
                if delta < section.raw_size {
                    return Ok((
                        u64::from(section.raw_offset) + u64::from(delta),
                        section.raw_size - delta,
                    ));
                }
            }
        }
        Err(invalid(format!(
            "import RVA 0x{address:x} has no file data"
        )))
    }
}

fn add_rva(address: u32, offset: u32) -> io::Result<u32> {
    address
        .checked_add(offset)
        .ok_or_else(|| invalid("RVA overflow"))
}

fn read_at<const N: usize>(file: &mut (impl Read + Seek), offset: u64) -> io::Result<[u8; N]> {
    let mut bytes = [0; N];
    file.seek(SeekFrom::Start(offset))?;
    file.read_exact(&mut bytes)?;
    Ok(bytes)
}

fn word16(bytes: &[u8], offset: usize) -> u16 {
    u16::from_le_bytes(bytes[offset..offset + 2].try_into().unwrap())
}

fn word32(bytes: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes(bytes[offset..offset + 4].try_into().unwrap())
}

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message.into())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Cursor;

    fn fixture() -> Vec<u8> {
        let mut data = vec![0; 0x400];
        data[..2].copy_from_slice(b"MZ");
        set32(&mut data, 0x3c, 0x80);
        data[0x80..0x84].copy_from_slice(b"PE\0\0");
        data[0x84..0x86].copy_from_slice(&0x8664u16.to_le_bytes());
        data[0x86] = 1;
        data[0x94] = 0xf0;
        let optional = 0x98;
        data[optional..optional + 2].copy_from_slice(&0x020bu16.to_le_bytes());
        set32(&mut data, optional + 56, 0x2000);
        set32(&mut data, optional + 60, 0x200);
        set32(&mut data, optional + 108, 16);
        set32(&mut data, optional + 120, 0x1000);
        set32(&mut data, optional + 124, 40);

        let section = optional + 0xf0;
        data[section..section + 6].copy_from_slice(b".idata");
        set32(&mut data, section + 8, 0x300);
        set32(&mut data, section + 12, 0x1000);
        set32(&mut data, section + 16, 0x200);
        set32(&mut data, section + 20, 0x200);

        // The zero lookup RVA exercises the address table fallback.
        set32(&mut data, 0x20c, 0x1040);
        set32(&mut data, 0x210, 0x1060);
        data[0x240..0x24a].copy_from_slice(b"probe.dll\0");
        data[0x260..0x268].copy_from_slice(&0x1080u64.to_le_bytes());
        data[0x268..0x270].copy_from_slice(&(1u64 << 63 | 7).to_le_bytes());
        data[0x282..0x288].copy_from_slice(b"Probe\0");
        data
    }

    fn set32(data: &mut [u8], offset: usize, word: u32) {
        data[offset..offset + 4].copy_from_slice(&word.to_le_bytes());
    }

    #[test]
    fn reads_named_and_ordinal_imports_from_the_address_table() {
        let image = read(&mut Cursor::new(fixture())).unwrap();
        let library = &image.imports[0];
        assert_eq!(library.name, "probe.dll");
        assert!(matches!(
            library.symbols.as_slice(),
            [Symbol::Name(name), Symbol::Ordinal(7)] if name == "Probe"
        ));
    }

    #[test]
    fn rejects_names_pointing_into_zero_filled_section_tails() {
        let mut data = fixture();
        set32(&mut data, 0x20c, 0x1200);
        let result = read(&mut Cursor::new(data));
        assert!(matches!(result, Err(err) if err.kind() == io::ErrorKind::InvalidData));
    }

    #[test]
    fn rejects_a_directory_without_a_terminating_descriptor() {
        let mut data = fixture();
        set32(&mut data, 0x98 + 124, 20);
        let result = read(&mut Cursor::new(data));
        assert!(matches!(result, Err(err) if err.to_string() == "unterminated import directory"));
    }
}
