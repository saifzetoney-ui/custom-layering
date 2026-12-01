//! Read-only inspection of shader containers before PC pipeline creation.
//! PC container layout: https://llvm.org/docs/DirectX/DXContainer.html

const MAX_INFLATED: usize = 16 * 1024 * 1024;
const ABSENT: u64 = 0xdead_beef_dead_beef;

pub enum Shader<'a> {
    Pc,
    Xbox(&'a [u8]),
}

fn range(bytes: &[u8], offset: usize, size: usize) -> Option<&[u8]> {
    bytes.get(offset..offset.checked_add(size)?)
}

fn word(bytes: &[u8], offset: usize) -> Option<usize> {
    Some(u32::from_le_bytes(range(bytes, offset, 4)?.try_into().ok()?) as usize)
}

fn wide(bytes: &[u8], offset: usize) -> Option<u64> {
    Some(u64::from_le_bytes(
        range(bytes, offset, 8)?.try_into().ok()?,
    ))
}

pub fn classify(bytes: &[u8]) -> Result<Shader<'_>, &'static str> {
    if !bytes.starts_with(b"DXBC") || word(bytes, 24) != Some(bytes.len()) {
        return Err("invalid DXBC header or length");
    }
    let count = word(bytes, 28).ok_or("missing DXBC part count")?;
    let table_end = count
        .checked_mul(4)
        .and_then(|size| size.checked_add(32))
        .filter(|&end| end <= bytes.len())
        .ok_or("invalid DXBC part table")?;
    let mut shader = None;
    for field in (32..table_end).step_by(4) {
        let offset = word(bytes, field).ok_or("missing DXBC part offset")?;
        if offset < table_end {
            return Err("DXBC part overlaps part table");
        }
        let tag = range(bytes, offset, 4).ok_or("missing DXBC part tag")?;
        let size = word(bytes, offset + 4).ok_or("missing DXBC part length")?;
        let body = range(bytes, offset + 8, size).ok_or("truncated DXBC part")?;
        let current = match tag {
            b"DXIL" => classify_dxil(body)?,
            b"SHEX" | b"SHDR"
                if size >= 8 && word(body, 4) == Some(size / 4) && size.is_multiple_of(4) =>
            {
                Shader::Pc
            }
            b"SHEX" | b"SHDR" => return Err("invalid legacy shader length"),
            _ => continue,
        };
        if shader.replace(current).is_some() {
            return Err("multiple executable parts in DXBC");
        }
    }
    shader.ok_or("no executable part in DXBC")
}

fn classify_dxil(body: &[u8]) -> Result<Shader<'_>, &'static str> {
    if range(body, 8, 4) != Some(b"DXIL") || body.len() < 24 {
        return Err("invalid DXIL program header");
    }
    if range(body, 24, 4) == Some(b"XDAT") {
        return Ok(Shader::Xbox(body));
    }
    let offset = word(body, 16)
        .filter(|&offset| offset >= 16)
        .ok_or("invalid DXIL bitcode offset")?;
    let count = word(body, 20).ok_or("missing DXIL bitcode length")?;
    let code = range(body, 8 + offset, count).ok_or("truncated DXIL bitcode")?;
    match code.get(..4) {
        Some(b"BC\xc0\xde") => Ok(Shader::Pc),
        Some(b"NOBC") => Ok(Shader::Xbox(body)),
        _ => Err("unknown DXIL program encoding"),
    }
}

#[derive(PartialEq, Eq)]
pub struct Program {
    pub stage: &'static str,
    pub wave_size: u32,
    code: Vec<u8>,
}

impl std::fmt::Debug for Program {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        formatter
            .debug_struct("Program")
            .field("stage", &self.stage)
            .field("wave_size", &self.wave_size)
            .field("bytes", &self.code.len())
            .finish()
    }
}

impl Program {
    /// Lowers a straight-line, constant-color RDNA2 pixel program to HLSL.
    /// Other programs are refused before any HLSL is generated.
    pub fn constant_pixel_hlsl(&self) -> Result<String, String> {
        if self.stage != "PS" {
            return Err("constant-color lowering requires a pixel shader".into());
        }
        let [red, green, blue, alpha] = constant_pixel_export(&self.code)?;
        Ok(format!(
            "float4 ps() : SV_Target0 {{ return asfloat(uint4(0x{red:08x}u, 0x{green:08x}u, 0x{blue:08x}u, 0x{alpha:08x}u)); }}"
        ))
    }
}

// RDNA2 ISA, VOP1, EXP, SOPP and source operand encodings. Interpret only
// initialized vector registers and a single full, uncompressed MRT0 export.
fn constant_pixel_export(code: &[u8]) -> Result<[u32; 4], String> {
    let (words, tail) = code.as_chunks::<4>();
    if !tail.is_empty() {
        return Err("misaligned RDNA2 program".into());
    }
    let mut words = words.iter().copied().map(u32::from_le_bytes).enumerate();
    let mut registers = [None; 256];
    while let Some((index, instruction)) = words.next() {
        match instruction {
            0x7e00_0000 => {}
            // VOP3 V_NOP has no operands or side effects. Consume its full
            // two-word encoding even when unused operand fields are nonzero.
            nop if nop & 0xffff_0000 == 0xd580_0000 => {
                words.next().ok_or("truncated VOP3 v_nop")?;
            }
            0xf800_080f | 0xf800_180f => {
                let (_, operands) = words.next().ok_or("truncated export")?;
                let mut color = [0; 4];
                for (value, register) in color.iter_mut().zip(operands.to_le_bytes()) {
                    *value = registers[usize::from(register)]
                        .ok_or("export reads an unknown vector register")?;
                }
                if words.next().map(|(_, word)| word) != Some(0xbf81_0000) || words.next().is_some()
                {
                    return Err("expected endpgm immediately after the final export".into());
                }
                return Ok(color);
            }
            move_word if move_word & 0xfe01_fe00 == 0x7e00_0200 => {
                let source = move_word & 0x1ff;
                let dest = ((move_word >> 17) & 0xff) as usize;
                let value = match source {
                    128..=192 => source - 128,
                    193..=208 => (192i32 - source as i32) as u32,
                    240..=247 => [0.5f32, -0.5, 1.0, -1.0, 2.0, -2.0, 4.0, -4.0]
                        [(source - 240) as usize]
                        .to_bits(),
                    255 => words.next().ok_or("truncated v_mov_b32 literal")?.1,
                    256..=511 => registers[(source - 256) as usize]
                        .ok_or("move reads an unknown vector register")?,
                    _ => return Err("unsupported v_mov_b32 source".into()),
                };
                registers[dest] = Some(value);
            }
            _ => {
                return Err(format!(
                    "unsupported RDNA2 pixel instruction {instruction:#010x} at byte {:#x}",
                    index * 4
                ))
            }
        }
    }
    Err("pixel program has no final color export".into())
}

/// Enumerates the native code spans in the XDAT/XBCH/FSSM version seen in
/// the first vertex and pixel PSOs. Code is owned because compressed chunks
/// are inflated into temporary buffers.
pub fn native_programs(dxil: &[u8]) -> Result<Vec<Program>, &'static str> {
    if range(dxil, 24, 4) != Some(b"XDAT") {
        return Err("Xbox program has no XDAT index");
    }
    let count = word(dxil, 28)
        .filter(|&n| n <= 64)
        .ok_or("invalid XDAT count")?;
    let end = 36 + count * 12;
    if end > dxil.len() {
        return Err("truncated XDAT index");
    }
    let mut programs = Vec::new();
    for at in (36..end).step_by(12) {
        let kind = word(dxil, at).unwrap();
        let offset = word(dxil, at + 4).unwrap();
        let size = word(dxil, at + 8).unwrap();
        if offset < end {
            return Err("XDAT entry overlaps its index");
        }
        let blob = range(dxil, offset, size).ok_or("XDAT entry outside DXIL")?;
        match kind {
            12 => read_fssm(blob, &mut programs)?,
            13 => {
                if !blob.starts_with(b"XBCH") || word(blob, 4) != Some(3) {
                    return Err("unsupported XBCH version");
                }
                let packed = wide(blob, 8).ok_or("missing XBCH packed size")? as usize;
                let size = wide(blob, 16).ok_or("missing XBCH expanded size")? as usize;
                let zlib = range(blob, 24, packed).ok_or("truncated XBCH stream")?;
                if size > MAX_INFLATED || zlib.len() < 6 || zlib[1] & 0x20 != 0 {
                    return Err("unsupported XBCH compressed payload");
                }
                let mut unpacked = vec![0; size];
                if crate::dstorage::zlib_decompress(zlib, &mut unpacked)? != size
                    || zlib[zlib.len() - 4..] != adler32(&unpacked).to_be_bytes()
                {
                    return Err("XBCH expanded length or checksum mismatch");
                }
                read_fssm(&unpacked, &mut programs)?;
            }
            _ => {}
        }
    }
    if programs.is_empty() {
        return Err("XDAT contains no supported native programs");
    }
    Ok(programs)
}

fn read_fssm(bytes: &[u8], programs: &mut Vec<Program>) -> Result<(), &'static str> {
    let len = wide(bytes, 8).ok_or("missing FSSM payload length")? as usize;
    let data = range(bytes, 16, len).ok_or("truncated FSSM payload")?;
    if !bytes.starts_with(b"FSSM") || word(bytes, 4) != Some(0x101) || wide(data, 0) != Some(6) {
        return Err("unsupported FSSM layout");
    }
    for (field, stage) in [
        (0x08, "LS"),
        (0x10, "HS"),
        (0x18, "ES"),
        (0x20, "GS"),
        (0x28, "VS"),
        (0x30, "PS"),
        (0x48, "MS"),
        (0x60, "CS"),
    ] {
        let record = wide(data, field).ok_or("missing FSSM stage slot")?;
        if record == ABSENT {
            continue;
        }
        let record = record as usize;
        let record = range(data, record, 24).ok_or("invalid FSSM program record")?;
        let code = wide(record, 0).unwrap() as usize;
        let size = wide(record, 8).unwrap() as usize;
        let flags = word(record, 20).unwrap();
        let code = range(data, code, size)
            .ok_or("native shader code exceeds FSSM payload or has invalid size")?;
        if code.is_empty() || !size.is_multiple_of(4) {
            return Err("native shader code exceeds FSSM payload or has invalid size");
        }
        let extracted: usize = programs.iter().map(|program| program.code.len()).sum();
        if size > MAX_INFLATED - extracted {
            return Err("native shader code exceeds the extraction limit");
        }
        programs.push(Program {
            stage,
            wave_size: if flags & 32 != 0 { 32 } else { 64 },
            code: code.to_vec(),
        });
    }
    Ok(())
}

fn adler32(data: &[u8]) -> u32 {
    let (a, b) = data.iter().fold((1, 0), |(a, b), &byte| {
        let a = (a + u32::from(byte)) % 65521;
        (a, (b + a) % 65521)
    });
    b << 16 | a
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    fn set32(bytes: &mut [u8], at: usize, n: u32) {
        bytes[at..at + 4].copy_from_slice(&n.to_le_bytes());
    }

    fn set64(bytes: &mut [u8], at: usize, n: u64) {
        bytes[at..at + 8].copy_from_slice(&n.to_le_bytes());
    }

    pub(crate) fn constant_pixel_fixture() -> Vec<u8> {
        // v0 = 1.0, v1 = literal 0.25, v2 = 0.5, v3 = v0.
        // Export v0..v3 to MRT0 and terminate.
        let instructions = [
            0xd580_0000u32,
            0x0201_0080,
            0x7e00_02f2,
            0x7e02_02ff,
            0x3e80_0000,
            0x7e04_02f0,
            0x7e06_0300,
            0xf800_080f,
            0x0302_0100,
            0xbf81_0000,
        ];
        let code_offset = 0x90;
        let code_bytes = size_of_val(&instructions);
        let payload = code_offset + code_bytes;
        let offset = 48;
        let mut dxil = vec![0; offset + 16 + payload];
        dxil[24..28].copy_from_slice(b"XDAT");
        set32(&mut dxil, 28, 1);
        set32(&mut dxil, 36, 12);
        set32(&mut dxil, 40, offset as u32);
        set32(&mut dxil, 44, (16 + payload) as u32);
        let fssm = &mut dxil[offset..];
        fssm[..4].copy_from_slice(b"FSSM");
        set32(fssm, 4, 0x101);
        set64(fssm, 8, payload as u64);
        set64(fssm, 16, 6);
        for field in [8, 16, 24, 32, 40, 48, 72, 96] {
            set64(fssm, 16 + field, ABSENT);
        }
        set64(fssm, 16 + 0x30, 0x78);
        set64(fssm, 16 + 0x78, code_offset as u64);
        set64(fssm, 16 + 0x80, code_bytes as u64);
        set32(fssm, 16 + 0x8c, 32);
        for (index, instruction) in instructions.into_iter().enumerate() {
            set32(fssm, 16 + code_offset + index * 4, instruction);
        }
        dxil
    }

    #[test]
    fn lowers_a_constant_export_and_refuses_uninitialized_or_unsupported_code() {
        let dxil = constant_pixel_fixture();
        let mut program = native_programs(&dxil).unwrap().pop().unwrap();
        assert_eq!(
            constant_pixel_export(&program.code),
            Ok([
                1.0f32.to_bits(),
                0.25f32.to_bits(),
                0.5f32.to_bits(),
                1.0f32.to_bits(),
            ])
        );
        set32(&mut program.code, 32, 0x0302_8100);
        assert_eq!(
            program.constant_pixel_hlsl(),
            Err("export reads an unknown vector register".into())
        );
        set32(&mut program.code, 0, 0xbf82_0000);
        assert_eq!(
            program.constant_pixel_hlsl(),
            Err("unsupported RDNA2 pixel instruction 0xbf820000 at byte 0x0".into())
        );
        assert_eq!(
            constant_pixel_export(&0xd580_0000u32.to_le_bytes()),
            Err("truncated VOP3 v_nop".into())
        );
    }

    #[test]
    fn distinguishes_pc_bitcode_from_xbox_nobc_and_rejects_bad_offsets() {
        let mut bytes = vec![0; 72];
        bytes[..4].copy_from_slice(b"DXBC");
        set32(&mut bytes, 24, 72);
        set32(&mut bytes, 28, 1);
        set32(&mut bytes, 32, 36);
        bytes[36..40].copy_from_slice(b"DXIL");
        set32(&mut bytes, 40, 28);
        bytes[52..56].copy_from_slice(b"DXIL");
        set32(&mut bytes, 60, 16);
        set32(&mut bytes, 64, 4);
        bytes[68..].copy_from_slice(b"BC\xc0\xde");
        assert!(matches!(classify(&bytes), Ok(Shader::Pc)));
        bytes[68..].copy_from_slice(b"NOBC");
        assert!(matches!(classify(&bytes), Ok(Shader::Xbox(_))));
        set32(&mut bytes, 32, u32::MAX);
        assert!(classify(&bytes).is_err());
    }

    #[test]
    fn reads_a_compressed_native_program_and_rejects_corruption() {
        let payload = 0x98;
        let mut fssm = vec![0xff; 16 + payload];
        fssm[..4].copy_from_slice(b"FSSM");
        set32(&mut fssm, 4, 0x101);
        set64(&mut fssm, 8, payload as u64);
        set64(&mut fssm, 16, 6);
        for field in [8, 16, 24, 32, 40, 48, 72, 96] {
            set64(&mut fssm, 16 + field, ABSENT);
        }
        set64(&mut fssm, 16 + 40, 0x78);
        set64(&mut fssm, 16 + 0x78, 0x90);
        set64(&mut fssm, 16 + 0x80, 8);
        set32(&mut fssm, 16 + 0x8c, 32);

        let len = fssm.len() as u16;
        let mut zlib = vec![0x78, 0x01, 0x01];
        zlib.extend_from_slice(&len.to_le_bytes());
        zlib.extend_from_slice(&(!len).to_le_bytes());
        zlib.extend_from_slice(&fssm);
        zlib.extend_from_slice(&adler32(&fssm).to_be_bytes());

        let mut dxil = vec![0; 72];
        dxil[24..28].copy_from_slice(b"XDAT");
        set32(&mut dxil, 28, 1);
        set32(&mut dxil, 36, 13);
        set32(&mut dxil, 40, 48);
        set32(&mut dxil, 44, 24 + zlib.len() as u32);
        dxil[48..52].copy_from_slice(b"XBCH");
        set32(&mut dxil, 52, 3);
        set64(&mut dxil, 56, zlib.len() as u64);
        set64(&mut dxil, 64, fssm.len() as u64);
        dxil.extend_from_slice(&zlib);
        assert_eq!(
            native_programs(&dxil),
            Ok(vec![Program {
                stage: "VS",
                code: vec![0xff; 8],
                wave_size: 32
            }]),
        );
        *dxil.last_mut().unwrap() ^= 1;
        assert_eq!(
            native_programs(&dxil),
            Err("XBCH expanded length or checksum mismatch")
        );
    }
}
