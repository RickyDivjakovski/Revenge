//! Resolves package import metadata and probes the Windows system DLLs.

use crate::loader::{self, ExportTarget, ImportSymbol, XboxExecutable};
use anyhow::{bail, ensure, Context, Result};
use std::collections::{BTreeMap, BTreeSet};
use std::ffi::{CString, OsString};
use std::fmt;
use std::io;
use std::os::windows::ffi::{OsStrExt, OsStringExt};
use std::os::windows::fs::MetadataExt;
use std::path::{Path, PathBuf};
use std::rc::Rc;
use windows_sys::Win32::Foundation::{FreeLibrary, HMODULE};
use windows_sys::Win32::Storage::FileSystem::FILE_ATTRIBUTE_REPARSE_POINT;
use windows_sys::Win32::System::LibraryLoader::{
    GetProcAddress, LoadLibraryExW, LOAD_LIBRARY_SEARCH_SYSTEM32,
};
use windows_sys::Win32::System::SystemInformation::GetSystemDirectoryW;

pub struct ImportAudit {
    pub libraries: Vec<LibraryAudit>,
    pub reachable_edges: usize,
    pub additional_dlls: Vec<String>,
    pub package_errors: Vec<String>,
    pub(crate) game_os_dependencies: BTreeSet<String>,
    pub(crate) native_files: BTreeMap<String, Rc<XboxExecutable>>,
    pub(crate) runtime_modules: BTreeSet<String>,
    runtime_exports: BTreeMap<RuntimeExport, Result<String, String>>,
}

/// An export that the application will look up on a declared runtime DLL.
#[derive(Clone, Debug, Eq, Ord, PartialEq, PartialOrd)]
pub struct RuntimeExport {
    library: String,
    symbol: ImportSymbol,
}

impl std::str::FromStr for RuntimeExport {
    type Err = anyhow::Error;

    fn from_str(value: &str) -> Result<Self> {
        let (library, symbol) = value.split_once('!')
            .context("Expected DLL!Name or DLL!#Ordinal for a runtime export")?;
        let library = library.to_ascii_lowercase();
        ensure!(valid_dll_name(&library), "Invalid runtime export DLL name {library}");
        ensure!(!symbol.is_empty() && !symbol.contains('\0'), "Invalid runtime export symbol");
        let symbol = match symbol.strip_prefix('#') {
            Some(value) => ImportSymbol::Ordinal(value.parse().context("Invalid runtime export ordinal")?),
            None => ImportSymbol::Name(symbol.to_owned()),
        };
        Ok(Self { library, symbol })
    }
}

impl fmt::Display for RuntimeExport {
    fn fmt(&self, formatter: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(formatter, "{}!{}", self.library, self.symbol)
    }
}

pub struct LibraryAudit {
    pub importer: String,
    pub name: String,
    pub delayed: bool,
    pub iat_rva: u32,
    pub provider: String,
    pub provider_available: bool,
    pub symbols: Vec<SymbolAudit>,
}

pub struct SymbolAudit {
    pub symbol: ImportSymbol,
    /// Successful resolutions name the final provider; failures describe the blocker.
    pub resolution: Result<String, String>,
}

pub struct ProviderComparison {
    pub required: Vec<SymbolAudit>,
    pub dependencies: ImportAudit,
}

impl ImportAudit {
    pub fn unresolved(&self) -> usize {
        self.libraries
            .iter()
            .flat_map(|library| &library.symbols)
            .filter(|symbol| symbol.resolution.is_err())
            .count()
    }

    pub fn import_counts(&self) -> (usize, usize) {
        self.libraries.iter().fold((0, 0), |(direct, delayed), library| {
            if library.delayed {
                (direct, delayed + library.symbols.len())
            } else {
                (direct + library.symbols.len(), delayed)
            }
        })
    }

    pub fn unresolved_by_library(&self) -> BTreeMap<String, usize> {
        let mut counts = BTreeMap::new();
        for library in &self.libraries {
            let count = library.symbols.iter().filter(|symbol| symbol.resolution.is_err()).count();
            if count != 0 || !library.provider_available {
                *counts.entry(library.name.to_ascii_lowercase()).or_insert(0) += count;
            }
        }
        counts
    }

    pub fn runtime_export_resolutions(&self) -> impl Iterator<Item = (&RuntimeExport, &Result<String, String>)> {
        self.runtime_exports.iter()
    }

    pub fn require_complete(&self) -> Result<()> {
        let libraries = self.unresolved_by_library();
        ensure!(
            libraries.is_empty(),
            "{} unresolved imports across {} DLL names: {}",
            self.unresolved(),
            libraries.len(),
            libraries.into_keys().collect::<Vec<_>>().join(", ")
        );
        for (export, resolution) in &self.runtime_exports {
            if let Err(reason) = resolution {
                bail!("Unresolved runtime export {export}: {reason}");
            }
        }
        Ok(())
    }

    pub(crate) fn verify_staged_providers(&self, staged: &Self) -> Result<()> {
        ensure!(self.runtime_modules == staged.runtime_modules,
            "The private stage resolved a different set of runtime modules");
        ensure!(self.runtime_exports.keys().eq(staged.runtime_exports.keys()),
            "The private stage resolved a different set of runtime exports");
        ensure!(self.native_files.keys().eq(staged.native_files.keys()),
            "The private stage resolved a different set of native providers");
        for (name, planned) in &self.native_files {
            planned.verify_staged_image(&staged.native_files[name])
                .with_context(|| format!("Verifying staged provider {name}"))?;
        }
        Ok(())
    }
}

pub fn audit(executable: &XboxExecutable) -> Result<ImportAudit> {
    audit_scope(executable, false, false, None, &[], &[])
}

pub fn audit_package(executable: &XboxExecutable) -> Result<ImportAudit> {
    audit_scope(executable, true, false, None, &[], &[])
}

pub(crate) fn audit_development(
    executable: &XboxExecutable,
    provider_directory: Option<&Path>,
    modules: &[&Path],
    exports: &[RuntimeExport],
) -> Result<ImportAudit> {
    audit_scope(executable, false, true, provider_directory, modules, exports)
}

/// Compare a separate development DLL with the package's required exports.
/// Candidate code stays on disk. Its import graph is checked as PE metadata.
pub fn compare_provider(executable: &XboxExecutable, candidate_path: &str) -> Result<ProviderComparison> {
    let candidate = loader::load_pe(candidate_path)?;
    ensure!(candidate.is_dll, "{candidate_path} is not a DLL");
    let filename = Path::new(candidate_path).file_name()
        .and_then(|name| name.to_str()).context("Candidate has no DLL filename")?;
    let required: BTreeSet<_> = audit_package(executable)?.libraries.into_iter()
        .filter(|library| library.name.eq_ignore_ascii_case(filename))
        .flat_map(|library| library.symbols.into_iter().map(|symbol| symbol.symbol))
        .collect();
    ensure!(!required.is_empty(), "No package imports reference {filename}");
    let required = required.into_iter().map(|symbol| {
        let resolution = match candidate.export_table.get(&symbol) {
            Some(ExportTarget::Local) => Ok("export present".to_owned()),
            Some(ExportTarget::Forward(target)) => Ok(format!("export forwards to {target}")),
            None => Err("export missing".to_owned()),
        };
        SymbolAudit { symbol, resolution }
    }).collect();
    Ok(ProviderComparison { required, dependencies: audit(&candidate)? })
}

fn audit_scope(
    executable: &XboxExecutable,
    all_package_dlls: bool,
    retain_files: bool,
    development_directory: Option<&Path>,
    modules: &[&Path],
    exports: &[RuntimeExport],
) -> Result<ImportAudit> {
    let path = std::path::absolute(&executable.path)?;
    let directory = path.parent().context("Executable has no parent directory")?;
    let mut resolver = Resolver {
        directory,
        development_directory,
        retain_files,
        system_directory: system_directory().context("Could not find Windows System32")?,
        runtime_modules: BTreeMap::new(),
        providers: BTreeMap::new(),
        visited: BTreeSet::new(),
        game_os_dependencies: BTreeSet::new(),
        libraries: Vec::new(),
    };
    for module in modules {
        resolver.declare_runtime_module(module)?;
    }
    resolver.visit(executable);
    let runtime_modules: BTreeSet<_> = resolver.runtime_modules.keys().cloned().collect();
    for name in &runtime_modules {
        // Resolve the root exactly as an import would, so static and dynamic
        // paths cannot select different files with the same Windows DLL name.
        let selected = resolver.provider(name);
        let declared = &resolver.runtime_modules[name];
        let (Provider::Package(image) | Provider::Development(image)) = &selected else {
            anyhow::bail!("Runtime module {name} conflicts with {}", selected.description());
        };
        ensure!(Path::new(&image.path).canonicalize()? == Path::new(&declared.path),
            "Runtime module {name} conflicts with {}", selected.description());
        resolver.visit(image);
    }
    let mut runtime_exports = BTreeMap::new();
    for export in exports {
        ensure!(runtime_modules.contains(&export.library),
            "Runtime export {export} requires a declared runtime module");
        let mut images = Vec::new();
        let resolution = resolver.resolve(&export.library, &export.symbol, &mut images);
        for image in images {
            resolver.visit(&image);
        }
        ensure!(runtime_exports.insert(export.clone(), resolution).is_none(),
            "Duplicate runtime export {export}");
    }
    let reachable_edges = resolver.libraries.len();
    let game_os_dependencies = std::mem::take(&mut resolver.game_os_dependencies);
    let (additional_dlls, package_errors) = if all_package_dlls {
        resolver.visit_remaining_dlls()?
    } else {
        (Vec::new(), Vec::new())
    };
    Ok(ImportAudit {
        libraries: resolver.libraries,
        reachable_edges,
        additional_dlls,
        package_errors,
        game_os_dependencies,
        runtime_modules,
        runtime_exports,
        native_files: resolver.providers.into_iter().filter_map(|(name, provider)| {
            match provider {
                Provider::Package(image) | Provider::Development(image) => {
                    Some((name, image))
                }
                _ => None,
            }
        }).collect(),
    })
}

struct Resolver<'a> {
    directory: &'a Path,
    development_directory: Option<&'a Path>,
    retain_files: bool,
    system_directory: PathBuf,
    runtime_modules: BTreeMap<String, Rc<XboxExecutable>>,
    providers: BTreeMap<String, Provider>,
    visited: BTreeSet<String>,
    game_os_dependencies: BTreeSet<String>,
    libraries: Vec<LibraryAudit>,
}

#[derive(Clone)]
enum Provider {
    Package(Rc<XboxExecutable>),
    Development(Rc<XboxExecutable>),
    Windows(Rc<SystemLibrary>),
    Unavailable(String),
}

impl Provider {
    fn description(&self) -> String {
        match self {
            Self::Package(image) => format!("package file {}", image.path),
            Self::Development(image) => format!("development provider {}", image.path),
            Self::Windows(_) => "Windows loader".to_owned(),
            Self::Unavailable(reason) => reason.clone(),
        }
    }
}

impl Resolver<'_> {
    fn read_pe(&self, path: &Path) -> Result<XboxExecutable> {
        let path = path.to_str().context("Invalid PE file path")?;
        if self.retain_files {
            loader::load_pe_for_staging(path)
        } else {
            loader::load_pe(path)
        }
    }

    fn declare_runtime_module(&mut self, source: &Path) -> Result<()> {
        let filename = source.file_name().and_then(|name| name.to_str())
            .context("Runtime module must have a Unicode DLL filename")?;
        let name = filename.to_ascii_lowercase();
        ensure!(valid_dll_name(&name) && !is_api_contract(&name),
            "Invalid runtime module filename {filename}");
        ensure!(!self.runtime_modules.contains_key(&name), "Duplicate runtime module {name}");
        ensure!(!self.system_directory.join(&name).try_exists()?,
            "Runtime module {name} conflicts with Windows System32");
        let metadata = std::fs::symlink_metadata(source)
            .with_context(|| format!("Opening runtime module {}", source.display()))?;
        ensure!(metadata.is_file() && metadata.file_attributes() & FILE_ATTRIBUTE_REPARSE_POINT == 0,
            "Runtime module must be an ordinary file: {}", source.display());
        let path = source.canonicalize()?;
        let image = self.read_pe(&path)?;
        ensure!(image.is_dll, "{} is not a PE DLL", path.display());
        self.runtime_modules.insert(name, Rc::new(image));
        Ok(())
    }

    fn visit_remaining_dlls(&mut self) -> Result<(Vec<String>, Vec<String>)> {
        let mut candidates = std::fs::read_dir(self.directory)?
            .map(|entry| entry.map(|entry| entry.path()))
            .collect::<io::Result<Vec<_>>>()?;
        candidates.sort_unstable();
        let reachable = self.visited.clone();
        let mut added = Vec::new();
        let mut errors = Vec::new();
        for path in candidates {
            if !path.extension().is_some_and(|extension| extension.eq_ignore_ascii_case("dll"))
                || !path.is_file()
            {
                continue;
            }
            let path = path.to_string_lossy();
            let key = path.to_ascii_lowercase();
            if reachable.contains(&key) {
                continue;
            }
            if self.visited.contains(&key) {
                added.push(path.into_owned());
                continue;
            }
            match loader::load_pe(&path) {
                Ok(image) if image.is_dll => {
                    added.push(path.into_owned());
                    self.visit(&image);
                }
                Ok(_) => errors.push(format!("{path} is not a PE DLL")),
                Err(error) => errors.push(format!("{error:#}")),
            }
        }
        Ok((added, errors))
    }

    fn visit(&mut self, image: &XboxExecutable) {
        if !self.visited.insert(image.path.to_ascii_lowercase()) {
            return;
        }
        let importer = Path::new(&image.path)
            .file_name()
            .unwrap_or_default()
            .to_string_lossy()
            .into_owned();
        if image.is_dll && crate::hle::is_game_os(image) {
            self.game_os_dependencies.insert(importer.clone());
        }
        for (delayed, imports) in [(false, &image.imports), (true, &image.delay_imports)] {
            for library in imports {
                let provider = self.provider(&library.name);
                let mut package_images = Vec::new();
                let symbols = library.symbols.iter().map(|symbol| {
                    let resolution = self.resolve(&library.name, symbol, &mut package_images);
                    SymbolAudit { symbol: symbol.clone(), resolution }
                }).collect();
                self.libraries.push(LibraryAudit {
                    importer: importer.clone(),
                    name: library.name.clone(),
                    delayed,
                    iat_rva: library.iat_rva,
                    provider: provider.description(),
                    provider_available: !matches!(provider, Provider::Unavailable(_)),
                    symbols,
                });
                if let Provider::Package(image) | Provider::Development(image) = provider {
                    self.visit(&image);
                }
                for image in package_images {
                    self.visit(&image);
                }
            }
        }
    }

    fn resolve(
        &mut self,
        library: &str,
        symbol: &ImportSymbol,
        package_images: &mut Vec<Rc<XboxExecutable>>,
    ) -> Result<String, String> {
        let mut library = library.to_ascii_lowercase();
        let mut symbol = symbol.clone();
        let mut visited = BTreeSet::new();
        loop {
            if !visited.insert((library.clone(), symbol.clone())) {
                return Err(format!("export forwarding cycle at {library}!{symbol}"));
            }
            match self.provider(&library) {
                Provider::Unavailable(reason) => return Err(format!("{library}: {reason}")),
                Provider::Windows(module) => {
                    return module.lookup(&symbol).map(|()| format!("Windows: {library}!{symbol}"))
                        .map_err(|error| format!("{library}!{symbol}: {error}"));
                }
                provider @ (Provider::Package(_) | Provider::Development(_)) => {
                    let description = provider.description();
                    let (Provider::Package(image) | Provider::Development(image)) = provider else {
                        unreachable!()
                    };
                    if !package_images.iter().any(|other| Rc::ptr_eq(other, &image)) {
                        package_images.push(Rc::clone(&image));
                    }
                    match image.export_table.get(&symbol) {
                        Some(ExportTarget::Local) => return Ok(format!("{description}!{symbol}")),
                        Some(ExportTarget::Forward(target)) => (library, symbol) = forwarder(target)?,
                        None => return Err(format!("{library} has no export {symbol}")),
                    }
                }
            }
        }
    }

    fn provider(&mut self, name: &str) -> Provider {
        let name = name.to_ascii_lowercase();
        if let Some(provider) = self.providers.get(&name) {
            return provider.clone();
        }
        let provider = self.find_provider(&name);
        self.providers.insert(name, provider.clone());
        provider
    }

    fn find_provider(&self, name: &str) -> Provider {
        if !valid_dll_name(name) {
            return Provider::Unavailable("invalid DLL filename in import table".to_owned());
        }
        let is_contract = is_api_contract(name);
        if !is_contract {
            let path = self.directory.join(name);
            match std::fs::metadata(&path) {
                Ok(metadata) if metadata.is_file() => {
                    return match self.read_pe(&path) {
                        Ok(image) if image.is_dll => Provider::Package(Rc::new(image)),
                        Ok(_) => Provider::Unavailable("package provider is not a DLL".to_owned()),
                        Err(error) => Provider::Unavailable(format!("{error:#}")),
                    };
                }
                Ok(_) => {}
                Err(error) if error.kind() == io::ErrorKind::NotFound => {}
                Err(error) => {
                    return Provider::Unavailable(format!("cannot read {}: {error}", path.display()));
                }
            }
        }
        if let Some(directory) = self.development_directory {
            // Runtime DLLs may fill a missing package dependency. They cannot
            // replace bundled modules, Windows API contracts or system DLLs.
            if matches!(
                name,
                "xmem.dll" | "d3d12_xs.dll" | "xcrdapi.dll" | "xapu.dll" | "xg_xs.dll" |
                "revenge_graphics.dll" | "revenge_audio_probe.dll"
            ) {
                let path = directory.join(name);
                if !self.system_directory.join(name).exists() {
                    match std::fs::metadata(&path) {
                        Ok(metadata) if metadata.is_file() => {
                            return match self.read_pe(&path) {
                                Ok(image) if image.is_dll && !crate::hle::is_game_os(&image) => {
                                    Provider::Development(Rc::new(image))
                                }
                                Ok(_) => Provider::Unavailable(format!("{} is not a native development DLL", path.display())),
                                Err(error) => Provider::Unavailable(format!("{error:#}")),
                            };
                        }
                        Err(error) if error.kind() != io::ErrorKind::NotFound => {
                            return Provider::Unavailable(format!("cannot read {}: {error}", path.display()));
                        }
                        _ => {}
                    }
                }
            }
        }
        if let Some(module) = self.runtime_modules.get(name) {
            return Provider::Development(Rc::clone(module));
        }
        let location = if is_contract { PathBuf::from(name) } else { self.system_directory.join(name) };
        match SystemLibrary::load(&location) {
            Ok(module) => Provider::Windows(Rc::new(module)),
            Err(error) => Provider::Unavailable(format!("Windows loader: {error}")),
        }
    }
}

fn valid_dll_name(name: &str) -> bool {
    name.ends_with(".dll")
        && name.bytes().all(|byte| byte.is_ascii_alphanumeric() || b"-_.".contains(&byte))
}

fn is_api_contract(name: &str) -> bool {
    name.starts_with("api-ms-") || name.starts_with("ext-ms-")
}

fn forwarder(target: &str) -> Result<(String, ImportSymbol), String> {
    let (library, symbol) = target.rsplit_once('.')
        .ok_or_else(|| format!("invalid export forwarding target {target}"))?;
    let mut library = library.to_ascii_lowercase();
    if !library.ends_with(".dll") {
        library.push_str(".dll");
    }
    let symbol = if let Some(ordinal) = symbol.strip_prefix('#') {
        ImportSymbol::Ordinal(ordinal.parse().map_err(|_| format!("invalid forwarded ordinal {target}"))?)
    } else {
        ImportSymbol::Name(symbol.to_owned())
    };
    Ok((library, symbol))
}

struct SystemLibrary(HMODULE);

impl SystemLibrary {
    fn load(path: &Path) -> io::Result<Self> {
        let wide: Vec<_> = path.as_os_str().encode_wide().chain([0]).collect();
        // Package binaries are never passed to this API. The Windows loader
        // resolves host API-set contracts and forwarded host exports.
        let module = unsafe {
            LoadLibraryExW(wide.as_ptr(), std::ptr::null_mut(), LOAD_LIBRARY_SEARCH_SYSTEM32)
        };
        if module.is_null() {
            return Err(io::Error::last_os_error());
        }
        Ok(Self(module))
    }

    fn lookup(&self, symbol: &ImportSymbol) -> io::Result<()> {
        let procedure = match symbol {
            ImportSymbol::Name(name) => {
                let name = CString::new(name.as_bytes())?;
                unsafe { GetProcAddress(self.0, name.as_ptr().cast()) }
            }
            ImportSymbol::Ordinal(ordinal) => unsafe {
                GetProcAddress(self.0, usize::from(*ordinal) as *const u8)
            },
        };
        procedure.map(|_| ()).ok_or_else(io::Error::last_os_error)
    }
}

impl Drop for SystemLibrary {
    fn drop(&mut self) {
        unsafe { FreeLibrary(self.0) };
    }
}

fn system_directory() -> io::Result<PathBuf> {
    let mut buffer = vec![0; 260];
    loop {
        let length = unsafe { GetSystemDirectoryW(buffer.as_mut_ptr(), buffer.len() as u32) } as usize;
        if length == 0 {
            return Err(io::Error::last_os_error());
        }
        if length < buffer.len() {
            return Ok(OsString::from_wide(&buffer[..length]).into());
        }
        buffer.resize(length + 1, 0);
    }
}
