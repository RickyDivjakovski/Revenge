//! Read-only PE32+ metadata inspection for x86-64 executables.

use anyhow::{bail, ensure, Context, Result};
use std::{collections::BTreeMap, fmt};

#[cfg(all(windows, target_arch = "x86_64"))]
pub use crate::windows_image::{probe_image_layout, ImageRegion};

const AMD64: u16 = 0x8664;
const PE32_PLUS: u16 = 0x20b;
const SECTION_HEADER_SIZE: usize = 40;
const IMPORT_DESCRIPTOR_SIZE: usize = 20;
const ORDINAL_FLAG: u64 = 1 << 63;

#[derive(Debug)]
pub struct XboxExecutable {
    pub path: String,
    /// Preferred virtual address of the entry point. Zero means absent.
    pub entry_point: u64,
    pub base_address: u64,
    pub image_size: u32,
    pub subsystem: u16,
    pub sections: Vec<Section>,
    pub imports: Vec<ImportLibrary>,
    pub delay_imports: Vec<ImportLibrary>,
    pub exports: Vec<String>,
    pub(crate) export_table: BTreeMap<ImportSymbol, ExportTarget>,
    pub is_dll: bool,
    pub startup: StartupMetadata,
    /// The PE data directories, indexed in header order.
    pub directories: Vec<DataDirectory>,
    #[cfg(all(windows, target_arch = "x86_64"))]
    pub(crate) file: Option<crate::windows_image::PeFile>,
}

#[derive(Debug, Eq, PartialEq)]
pub struct ImportLibrary {
    pub name: String,
    pub symbols: Vec<ImportSymbol>,
    pub iat_rva: u32,
}

#[derive(Debug, Clone, Eq, Ord, PartialEq, PartialOrd)]
pub enum ImportSymbol {
    Name(String),
    Ordinal(u16),
}

impl fmt::Display for ImportSymbol {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Name(name) => f.write_str(name),
            Self::Ordinal(ordinal) => write!(f, "#{ordinal}"),
        }
    }
}

#[derive(Debug, Clone, Eq, PartialEq)]
pub(crate) enum ExportTarget {
    Local,
    Forward(String),
}

#[derive(Debug, Eq, PartialEq)]
pub struct Section {
    pub name: String,
    pub virtual_address: u64,
    pub size: usize,
    pub raw_offset: usize,
    pub raw_size: usize,
    pub flags: SectionFlags,
}

#[derive(Debug, Clone, Copy, Default, Eq, PartialEq)]
pub struct SectionFlags {
    pub read: bool,
    pub write: bool,
    pub execute: bool,
}

#[derive(Debug, Clone, Copy, Eq, PartialEq)]
pub struct DataDirectory {
    pub address: u32,
    pub size: u32,
}

#[derive(Debug, Default, Eq, PartialEq)]
pub struct StartupMetadata {
    pub base_relocations: BTreeMap<u16, usize>,
    pub unwind_entries: usize,
    pub entry_unwind_rva: Option<u32>,
    pub tls: Option<StaticTls>,
}

#[derive(Debug, Eq, PartialEq)]
pub struct StaticTls {
    pub template_bytes: u32,
    pub zero_fill_bytes: u32,
    pub index_rva: u32,
    pub callback_rvas: Vec<u32>,
}

impl XboxExecutable {
    #[cfg(all(windows, target_arch = "x86_64"))]
    pub(crate) fn has_same_load_contract(&self, other: &Self) -> bool {
        self.entry_point == other.entry_point && self.base_address == other.base_address &&
            self.image_size == other.image_size && self.subsystem == other.subsystem &&
            self.is_dll == other.is_dll && self.sections == other.sections &&
            self.directories == other.directories && self.imports == other.imports &&
            self.delay_imports == other.delay_imports && self.export_table == other.export_table &&
            self.startup == other.startup
    }

    #[cfg(all(windows, target_arch = "x86_64"))]
    pub(crate) fn copy_to_stage(&self, destination: &std::path::Path) -> Result<()> {
        self.file.as_ref().context("Development image has no retained PE file")?
            .copy_to(destination).with_context(|| format!("Copying development image {}", self.path))
    }

    #[cfg(all(windows, target_arch = "x86_64"))]
    pub(crate) fn verify_staged_image(&self, staged: &Self) -> Result<()> {
        ensure!(self.has_same_load_contract(staged), "PE load contract changed for {}", self.path);
        let original = self.file.as_ref().context("Development image has no retained PE file")?;
        let copy = staged.file.as_ref().context("Staged image has no retained PE file")?;
        ensure!(original.read(|a| copy.read(|b| Ok(a == b)))?,
            "Staged image bytes differ from the audited image {}", self.path);
        Ok(())
    }
}

pub fn load_executable(path: &str) -> Result<XboxExecutable> {
    let image = load_pe(path)?;
    ensure!(!image.is_dll, "{path} is a DLL, expected an executable");
    Ok(image)
}

#[cfg(not(all(windows, target_arch = "x86_64")))]
pub(crate) fn load_pe(path: &str) -> Result<XboxExecutable> {
    let data = std::fs::read(path).with_context(|| format!("Failed to read executable file {path}"))?;
    parse_xbox_executable(&data, path).with_context(|| format!("Failed to inspect {path}"))
}

#[cfg(all(windows, target_arch = "x86_64"))]
pub(crate) fn load_pe(path: &str) -> Result<XboxExecutable> {
    load_mapped_pe(path, false)
}

#[cfg(all(windows, target_arch = "x86_64"))]
pub(crate) fn load_pe_for_staging(path: &str) -> Result<XboxExecutable> {
    load_mapped_pe(path, true)
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn load_mapped_pe(path: &str, retain: bool) -> Result<XboxExecutable> {
    let file = crate::windows_image::PeFile::open(std::path::Path::new(path), retain)?;
    let mut image = file.read(|bytes| parse_xbox_executable(bytes, path))
        .with_context(|| format!("Failed to inspect {path}"))?;
    image.file = retain.then_some(file);
    Ok(image)
}

fn parse_xbox_executable(data: &[u8], path: &str) -> Result<XboxExecutable> {
    let dos = data.get(..64).context("Truncated DOS header")?;
    ensure!(&dos[..2] == b"MZ", "Expected an MZ executable");
    let pe = u32_at(dos, 60) as usize;
    let coff = file_range(data, pe, 24).context("Truncated PE/COFF header")?;
    ensure!(&coff[..4] == b"PE\0\0", "Invalid PE signature");
    let machine = u16_at(coff, 4);
    ensure!(machine == AMD64, "Unsupported PE machine 0x{machine:04x}");
    let characteristics = u16_at(coff, 22);
    ensure!(characteristics & 0x0002 != 0, "Expected a PE image");
    let section_count = usize::from(u16_at(coff, 6));
    let optional_size = usize::from(u16_at(coff, 20));
    let optional_start = pe + coff.len();
    let optional = file_range(data, optional_start, optional_size)
        .context("Truncated PE optional header")?;
    ensure!(
        optional.len() >= 112 && u16_at(optional, 0) == PE32_PLUS,
        "Expected a PE32+ optional header"
    );
    let base_address = u64_at(optional, 24);
    let image_size = u32_at(optional, 56);
    let header_size = u32_at(optional, 60) as usize;
    let entry_rva = u32_at(optional, 16);
    ensure!(
        entry_rva == 0 || entry_rva < image_size,
        "Entry point RVA is outside the PE image"
    );
    let entry_point = if entry_rva == 0 {
        0
    } else {
        virtual_address(base_address, entry_rva)?
    };
    let sections_start = optional_start + optional_size;
    let section_table = file_range(data, sections_start, section_count * SECTION_HEADER_SIZE)
        .context("Truncated PE section table")?;
    ensure!(
        sections_start + section_table.len() <= header_size
            && header_size <= data.len()
            && header_size <= image_size as usize,
        "Invalid PE header size"
    );

    let directory_count = u32_at(optional, 108) as usize;
    let directory_table = optional[112..].chunks_exact(8);
    ensure!(
        directory_count <= directory_table.len(),
        "Truncated PE data directory table"
    );
    let directories: Vec<_> = directory_table
        .take(directory_count)
        .map(|row| DataDirectory {
            address: u32_at(row, 0),
            size: u32_at(row, 4),
        })
        .collect();
    let sections = section_table
        .chunks_exact(SECTION_HEADER_SIZE)
        .map(|row| {
            let name = row[..8].split(|&b| b == 0).next().unwrap_or_default();
            let size = u32_at(row, 8) as usize;
            let rva = u32_at(row, 12);
            let raw_size = u32_at(row, 16) as usize;
            let raw_offset = u32_at(row, 20) as usize;
            let flags = u32_at(row, 36);
            ensure!(
                raw_size == 0 || file_range(data, raw_offset, raw_size).is_some(),
                "Section {} extends beyond the file",
                String::from_utf8_lossy(name)
            );
            ensure!(
                u64::from(rva) + size.max(raw_size) as u64 <= u64::from(image_size),
                "Section {} extends beyond the PE image",
                String::from_utf8_lossy(name)
            );
            Ok(Section {
                name: String::from_utf8_lossy(name).into_owned(),
                virtual_address: virtual_address(base_address, rva)?,
                size,
                raw_offset,
                raw_size,
                flags: SectionFlags {
                    read: flags & 0x4000_0000 != 0,
                    write: flags & 0x8000_0000 != 0,
                    execute: flags & 0x2000_0000 != 0,
                },
            })
        })
        .collect::<Result<Vec<_>>>()?;

    let image = PeImage {
        data,
        header_size,
        base_address,
        sections: &sections,
    };
    let imports = image
        .imports(directories.get(1), false)
        .context("Invalid PE import directory")?;
    let delay_imports = image
        .imports(directories.get(13), true)
        .context("Invalid PE delay-import directory")?;
    for library in imports.iter().chain(&delay_imports) {
        let iat_end = u64::from(library.iat_rva) + (library.symbols.len() as u64 + 1) * 8;
        ensure!(
            iat_end <= u64::from(image_size),
            "Import address table for {} extends beyond the PE image",
            library.name
        );
    }
    let export_table = image
        .exports(directories.first(), image_size)
        .context("Invalid PE export directory")?;
    let exports = export_table.keys().filter_map(|symbol| match symbol {
        ImportSymbol::Name(name) => Some(name.clone()),
        ImportSymbol::Ordinal(_) => None,
    }).collect();
    let startup = image.startup_metadata(&directories, image_size, entry_rva)
        .context("Invalid PE startup metadata")?;
    Ok(XboxExecutable {
        #[cfg(all(windows, target_arch = "x86_64"))]
        file: None,
        path: path.to_owned(),
        entry_point,
        base_address,
        image_size,
        subsystem: u16_at(optional, 68),
        sections,
        imports,
        delay_imports,
        exports,
        export_table,
        is_dll: characteristics & 0x2000 != 0,
        startup,
        directories,
    })
}

struct PeImage<'a> {
    data: &'a [u8],
    header_size: usize,
    base_address: u64,
    sections: &'a [Section],
}

impl<'a> PeImage<'a> {
    fn at_rva(&self, rva: u32) -> Result<&'a [u8]> {
        let rva = rva as usize;
        if rva < self.header_size {
            return Ok(&self.data[rva..self.header_size]);
        }
        for section in self.sections {
            let start = (section.virtual_address - self.base_address) as usize;
            if let Some(offset) = rva.checked_sub(start).filter(|&n| n < section.raw_size) {
                return Ok(&self.data[section.raw_offset + offset..section.raw_offset + section.raw_size]);
            }
        }
        bail!("RVA 0x{rva:x} has no file-backed bytes")
    }

    fn name(&self, rva: u32, skip: usize) -> Result<String> {
        ensure!(rva != 0, "Missing name RVA");
        let bytes = self.at_rva(rva)?.get(skip..).context("Truncated name")?;
        let end = bytes.iter().position(|&b| b == 0).context("Unterminated PE name")?;
        ensure!(end != 0, "Empty PE name");
        Ok(std::str::from_utf8(&bytes[..end]).context("Invalid PE name")?.to_owned())
    }

    fn directory(&self, directory: Option<&DataDirectory>) -> Result<Option<&'a [u8]>> {
        let Some(directory) = directory.filter(|d| d.address != 0 || d.size != 0) else {
            return Ok(None);
        };
        ensure!(directory.address != 0 && directory.size != 0, "Incomplete directory entry");
        self.at_rva(directory.address)?
            .get(..directory.size as usize)
            .map(Some)
            .context("Directory extends beyond its file-backed range")
    }

    fn imports(
        &self,
        directory: Option<&DataDirectory>,
        delayed: bool,
    ) -> Result<Vec<ImportLibrary>> {
        let mut libraries = Vec::new();
        let Some(table) = self.directory(directory)? else {
            return Ok(libraries);
        };
        let descriptor_size = if delayed { 32 } else { IMPORT_DESCRIPTOR_SIZE };
        for row in table.chunks_exact(descriptor_size) {
            if row.iter().all(|&byte| byte == 0) {
                return Ok(libraries);
            }
            let (name_rva, lookup_rva, iat_rva) = if delayed {
                ensure!(u32_at(row, 0) == 1, "Unsupported delay import attributes");
                (u32_at(row, 4), u32_at(row, 16), u32_at(row, 12))
            } else {
                (u32_at(row, 12), u32_at(row, 0), u32_at(row, 16))
            };
            ensure!(iat_rva != 0, "Missing import address table RVA");
            let library = self.name(name_rva, 0)?;
            let thunk_rva = if lookup_rva == 0 { iat_rva } else { lookup_rva };
            let symbols = self.import_symbols(thunk_rva)
                .with_context(|| format!("Invalid imports for {library}"))?;
            libraries.push(ImportLibrary { name: library, symbols, iat_rva });
        }
        bail!("Missing terminating PE import descriptor")
    }

    fn import_symbols(&self, rva: u32) -> Result<Vec<ImportSymbol>> {
        ensure!(rva != 0, "Missing import thunk table");
        let mut symbols = Vec::new();
        for thunk in self.at_rva(rva)?.chunks_exact(8) {
            let entry = u64_at(thunk, 0);
            if entry == 0 {
                return Ok(symbols);
            }
            let symbol = if entry & ORDINAL_FLAG != 0 {
                ImportSymbol::Ordinal(entry as u16)
            } else {
                let name_rva = u32::try_from(entry).context("Invalid import name RVA")?;
                ImportSymbol::Name(self.name(name_rva, 2)?)
            };
            symbols.push(symbol);
        }
        bail!("Missing terminating PE import thunk")
    }

    fn exports(
        &self,
        directory: Option<&DataDirectory>,
        image_size: u32,
    ) -> Result<BTreeMap<ImportSymbol, ExportTarget>> {
        let mut exports = BTreeMap::new();
        let Some(table) = self.directory(directory)? else {
            return Ok(exports);
        };
        ensure!(table.len() >= 40, "Truncated export directory header");
        let directory = directory.unwrap();
        let forwarders = directory.address..directory.address.checked_add(directory.size)
            .context("Export directory RVA overflow")?;
        let ordinal_base = u32_at(table, 16);
        let address_count = u32_at(table, 20) as usize;
        let name_count = u32_at(table, 24) as usize;
        if address_count == 0 {
            ensure!(name_count == 0, "Export names without an export address table");
            return Ok(exports);
        }
        let addresses = self.export_array(u32_at(table, 28), address_count, 4)?;
        let mut targets = Vec::with_capacity(address_count);
        for (index, row) in addresses.chunks_exact(4).enumerate() {
            let rva = u32_at(row, 0);
            let target = if rva == 0 {
                None
            } else if forwarders.contains(&rva) {
                Some(ExportTarget::Forward(self.name(rva, 0)?))
            } else {
                ensure!(rva < image_size, "Export address lies outside the PE image");
                Some(ExportTarget::Local)
            };
            let ordinal = ordinal_base.checked_add(index as u32)
                .context("Export ordinal overflow")?;
            if let (Ok(ordinal), Some(target)) = (u16::try_from(ordinal), &target) {
                exports.insert(ImportSymbol::Ordinal(ordinal), target.clone());
            }
            targets.push(target);
        }
        if name_count != 0 {
            let names = self.export_array(u32_at(table, 32), name_count, 4)?;
            let ordinals = self.export_array(u32_at(table, 36), name_count, 2)?;
            for (name_rva, ordinal) in names.chunks_exact(4).zip(ordinals.chunks_exact(2)) {
                let name = self.name(u32_at(name_rva, 0), 0)?;
                let index = usize::from(u16_at(ordinal, 0));
                let target = targets.get(index).and_then(Option::as_ref)
                    .context("Named export has no address")?;
                exports.insert(ImportSymbol::Name(name), target.clone());
            }
        }
        Ok(exports)
    }

    fn export_array(&self, rva: u32, count: usize, stride: usize) -> Result<&'a [u8]> {
        ensure!(rva != 0, "Missing export array RVA");
        let len = count.checked_mul(stride).context("Export array length overflow")?;
        self.at_rva(rva)?.get(..len).context("Truncated export array")
    }

    fn startup_metadata(
        &self, directories: &[DataDirectory], image_size: u32, entry_rva: u32,
    ) -> Result<StartupMetadata> {
        let mut startup = StartupMetadata::default();
        if let Some(table) = self.directory(directories.get(3))? {
            let records = table.chunks_exact(12);
            ensure!(records.remainder().is_empty(), "Misaligned x64 exception directory");
            let mut previous = 0;
            for row in records {
                let begin = u32_at(row, 0);
                let end = u32_at(row, 4);
                let unwind = u32_at(row, 8);
                if begin == 0 && end == 0 && unwind == 0 {
                    continue;
                }
                ensure!(previous <= begin && begin < end && end <= image_size,
                    "Invalid x64 exception range {begin:#x}..{end:#x}");
                ensure!(unwind != 0 && unwind < image_size, "Invalid unwind RVA {unwind:#x}");
                previous = begin;
                startup.unwind_entries += 1;
                if (begin..end).contains(&entry_rva) {
                    startup.entry_unwind_rva = Some(unwind);
                }
            }
        }
        if let Some(table) = self.directory(directories.get(5))? {
            startup.base_relocations = relocation_types(table, image_size)?;
        }
        if let Some(table) = self.directory(directories.get(9))? {
            startup.tls = Some(self.static_tls(table, image_size)?);
        }
        Ok(startup)
    }

    fn static_tls(&self, table: &[u8], image_size: u32) -> Result<StaticTls> {
        ensure!(table.len() >= 40, "Truncated x64 TLS directory");
        let start = u64_at(table, 0);
        let end = u64_at(table, 8);
        let index_rva = self.image_rva(u64_at(table, 16), image_size)?;
        ensure!(index_rva.checked_add(4).is_some_and(|end| end <= image_size),
            "TLS index storage extends beyond the image");
        let callback_table = u64_at(table, 24);
        let template_bytes = u32::try_from(end.checked_sub(start).context("Invalid TLS template range")?)?;
        if template_bytes != 0 {
            let rva = self.image_rva(start, image_size)?;
            ensure!(self.at_rva(rva)?.get(..template_bytes as usize).is_some(),
                "TLS template extends beyond its file-backed range");
        }
        let mut tls = StaticTls {
            template_bytes,
            zero_fill_bytes: u32_at(table, 32),
            index_rva,
            callback_rvas: Vec::new(),
        };
        if callback_table != 0 {
            let rva = self.image_rva(callback_table, image_size)?;
            for row in self.at_rva(rva)?.chunks_exact(8) {
                let address = u64_at(row, 0);
                if address == 0 {
                    return Ok(tls);
                }
                tls.callback_rvas.push(self.image_rva(address, image_size)?);
            }
            bail!("Missing terminating TLS callback pointer");
        }
        Ok(tls)
    }

    fn image_rva(&self, address: u64, image_size: u32) -> Result<u32> {
        let offset = address.checked_sub(self.base_address)
            .filter(|&offset| offset < u64::from(image_size))
            .with_context(|| format!("Virtual address {address:#x} is outside the PE image"))?;
        Ok(offset as u32)
    }
}

fn relocation_types(mut table: &[u8], image_size: u32) -> Result<BTreeMap<u16, usize>> {
    let mut counts = BTreeMap::new();
    while !table.is_empty() {
        let header = table.get(..8).context("Truncated base relocation block")?;
        let page = u32_at(header, 0);
        let size = u32_at(header, 4) as usize;
        ensure!(page % 4096 == 0 && size >= 8 && size % 4 == 0 && size <= table.len(),
            "Invalid base relocation block at RVA {page:#x}");
        for row in table[8..size].chunks_exact(2) {
            let value = u16_at(row, 0);
            let kind = value >> 12;
            if kind == 10 {
                let end = u64::from(page) + u64::from(value & 0xfff) + 8;
                ensure!(end <= u64::from(image_size), "DIR64 relocation extends beyond the image");
            }
            *counts.entry(kind).or_insert(0) += 1;
        }
        table = &table[size..];
    }
    Ok(counts)
}

/// Preflight static and delay imports before a native Windows launch.
pub fn resolve_imports(executable: &mut XboxExecutable) -> Result<()> {
    #[cfg(all(windows, target_arch = "x86_64"))]
    return crate::dependencies::audit(executable)?.require_complete();
    #[cfg(not(all(windows, target_arch = "x86_64")))]
    {
        let _ = executable;
        bail!("Import resolution requires Windows x86-64");
    }
}

fn virtual_address(base: u64, rva: u32) -> Result<u64> {
    base.checked_add(u64::from(rva)).context("PE virtual address overflow")
}

fn file_range(data: &[u8], start: usize, len: usize) -> Option<&[u8]> {
    data.get(start..start.checked_add(len)?)
}

fn u16_at(data: &[u8], offset: usize) -> u16 {
    u16::from_le_bytes(data[offset..offset + 2].try_into().unwrap())
}

fn u32_at(data: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes(data[offset..offset + 4].try_into().unwrap())
}

fn u64_at(data: &[u8], offset: usize) -> u64 {
    u64::from_le_bytes(data[offset..offset + 8].try_into().unwrap())
}
