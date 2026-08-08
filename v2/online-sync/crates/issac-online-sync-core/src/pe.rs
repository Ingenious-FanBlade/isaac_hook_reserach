use std::fs;
use std::path::Path;

use thiserror::Error;

pub const IMAGE_FILE_MACHINE_I386: u16 = 0x014c;
pub const IMAGE_FILE_MACHINE_AMD64: u16 = 0x8664;

#[derive(Clone, Debug, Eq, PartialEq)]
pub struct PeInfo {
    pub machine: u16,
    pub is_dll: bool,
    pub exports: Vec<String>,
}

#[derive(Debug, Error)]
pub enum PeError {
    #[error("无法读取 PE 文件：{0}")]
    Io(#[from] std::io::Error),
    #[error("文件不是有效 PE：{0}")]
    Invalid(&'static str),
}

impl PeInfo {
    pub fn read(path: &Path) -> Result<Self, PeError> {
        let bytes = fs::read(path)?;
        parse_pe(&bytes)
    }

    #[must_use]
    pub fn has_export(&self, name: &str) -> bool {
        self.exports.iter().any(|item| item == name)
    }
}

fn u16_at(bytes: &[u8], offset: usize) -> Result<u16, PeError> {
    let value = bytes
        .get(offset..offset + 2)
        .ok_or(PeError::Invalid("字段越界"))?;
    Ok(u16::from_le_bytes(value.try_into().unwrap()))
}

fn u32_at(bytes: &[u8], offset: usize) -> Result<u32, PeError> {
    let value = bytes
        .get(offset..offset + 4)
        .ok_or(PeError::Invalid("字段越界"))?;
    Ok(u32::from_le_bytes(value.try_into().unwrap()))
}

fn rva_to_offset(
    rva: u32,
    sections: &[(u32, u32, u32, u32)],
    file_len: usize,
) -> Result<usize, PeError> {
    for &(virtual_address, virtual_size, raw_offset, raw_size) in sections {
        let span = virtual_size.max(raw_size);
        if rva >= virtual_address && rva < virtual_address.saturating_add(span) {
            let offset = raw_offset.saturating_add(rva - virtual_address) as usize;
            if offset < file_len {
                return Ok(offset);
            }
        }
    }
    Err(PeError::Invalid("RVA 不属于任何 section"))
}

fn parse_pe(bytes: &[u8]) -> Result<PeInfo, PeError> {
    if bytes.len() < 0x40 || u16_at(bytes, 0)? != 0x5a4d {
        return Err(PeError::Invalid("缺少 MZ header"));
    }
    let pe = u32_at(bytes, 0x3c)? as usize;
    if u32_at(bytes, pe)? != 0x0000_4550 {
        return Err(PeError::Invalid("缺少 PE signature"));
    }
    let machine = u16_at(bytes, pe + 4)?;
    let section_count = u16_at(bytes, pe + 6)? as usize;
    let optional_size = u16_at(bytes, pe + 20)? as usize;
    let characteristics = u16_at(bytes, pe + 22)?;
    let optional = pe + 24;
    let magic = u16_at(bytes, optional)?;
    let data_directory = match magic {
        0x10b => optional + 96,
        0x20b => optional + 112,
        _ => return Err(PeError::Invalid("未知 optional header")),
    };
    if optional + optional_size > bytes.len() || data_directory + 8 > optional + optional_size {
        return Err(PeError::Invalid("optional header 越界"));
    }
    let section_table = optional + optional_size;
    let mut sections = Vec::with_capacity(section_count);
    for index in 0..section_count {
        let offset = section_table + index * 40;
        if offset + 40 > bytes.len() {
            return Err(PeError::Invalid("section table 越界"));
        }
        sections.push((
            u32_at(bytes, offset + 12)?,
            u32_at(bytes, offset + 8)?,
            u32_at(bytes, offset + 20)?,
            u32_at(bytes, offset + 16)?,
        ));
    }

    let export_rva = u32_at(bytes, data_directory)?;
    let mut exports = Vec::new();
    if export_rva != 0 {
        let export = rva_to_offset(export_rva, &sections, bytes.len())?;
        let name_count = u32_at(bytes, export + 24)? as usize;
        let names_rva = u32_at(bytes, export + 32)?;
        let names = rva_to_offset(names_rva, &sections, bytes.len())?;
        if name_count > 65_536 || names.saturating_add(name_count * 4) > bytes.len() {
            return Err(PeError::Invalid("export name table 越界"));
        }
        for index in 0..name_count {
            let name_rva = u32_at(bytes, names + index * 4)?;
            let name_offset = rva_to_offset(name_rva, &sections, bytes.len())?;
            let end = bytes[name_offset..]
                .iter()
                .position(|byte| *byte == 0)
                .map(|length| name_offset + length)
                .ok_or(PeError::Invalid("export name 未终止"))?;
            let name = std::str::from_utf8(&bytes[name_offset..end])
                .map_err(|_| PeError::Invalid("export name 不是 ASCII"))?;
            exports.push(name.to_owned());
        }
    }
    Ok(PeInfo {
        machine,
        is_dll: characteristics & 0x2000 != 0,
        exports,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_non_pe_files() {
        assert!(matches!(parse_pe(b"not a pe"), Err(PeError::Invalid(_))));
    }
}
