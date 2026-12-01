//! Select an eligible loose development layout and stage its manifest and content.

use anyhow::{bail, ensure, Context, Result};
use std::{
    fs::{self, File, Metadata, OpenOptions},
    io::{self, Read, Write},
    os::windows::fs::{MetadataExt, OpenOptionsExt},
    path::{Path, PathBuf},
    ptr, slice,
};
use windows::{
    core::{w, Interface, PCWSTR},
    Win32::{
        Data::Xml::XmlLite::{
            CreateXmlReader, DtdProcessing_Prohibit, IXmlReader, XmlNodeType, XmlNodeType_Element,
            XmlNodeType_EndElement, XmlReaderProperty_DtdProcessing,
        },
        Foundation::S_FALSE,
        System::Com::IStream,
    },
};
use windows_sys::Win32::Storage::FileSystem::{
    FILE_ATTRIBUTE_REPARSE_POINT, FILE_FLAG_OPEN_REPARSE_POINT,
};

const MAX_CONFIG_BYTES: u64 = 1024 * 1024;

// The OS stream is a small read-only copy of the manifest. Keep these bindings
// local to avoid enabling the full Windows Shell API in the Rust build.
#[link(name = "shlwapi")]
extern "system" {
    fn SHCreateMemStream(bytes: *const u8, len: u32) -> *mut std::ffi::c_void;
}

pub(crate) struct Layout {
    pub(crate) executable: PathBuf,
    pub(crate) content: Option<PathBuf>,
    manifest: Vec<u8>,
}

impl Layout {
    pub(crate) fn open(directory: &Path) -> Result<Self> {
        let root = opened_directory(directory)?;
        let manifest = root.join("MicrosoftGame.config");
        let bytes = read_manifest(&manifest)?;
        let name = select_executable(&bytes)
            .with_context(|| format!("Selecting an executable from {}", manifest.display()))?;
        let executable = root.join(name);
        let metadata = fs::symlink_metadata(&executable)
            .with_context(|| format!("Opening the manifest executable {}", executable.display()))?;
        ensure!(
            metadata.is_file() && is_ordinary(&metadata),
            "Expected an ordinary manifest executable: {}",
            executable.display()
        );
        let content = root.join("content");
        let content = match fs::symlink_metadata(&content) {
            Ok(metadata) => {
                ensure!(
                    metadata.is_dir() && is_ordinary(&metadata),
                    "Expected an ordinary layout content directory: {}",
                    content.display()
                );
                Some(content)
            }
            Err(err) if err.kind() == io::ErrorKind::NotFound => None,
            Err(err) => return Err(err).with_context(|| format!("Opening {}", content.display())),
        };
        Ok(Self {
            executable,
            content,
            manifest: bytes,
        })
    }

    pub(crate) fn stage_manifest(&self, directory: &Path) -> Result<()> {
        let destination = directory.join("MicrosoftGame.config");
        File::create_new(&destination)
            .and_then(|mut file| file.write_all(&self.manifest))
            .with_context(|| format!("Staging the PC manifest {}", destination.display()))
    }
}

fn select_executable(bytes: &[u8]) -> Result<String> {
    let config = read_game_config(bytes)?;
    ensure!(
        config.has_list,
        "MicrosoftGame.config requires Game/ExecutableList"
    );
    let mut eligible = config.entries.iter().filter(|entry| {
        entry
            .family
            .as_deref()
            .is_some_and(|value| value.eq_ignore_ascii_case("PC"))
            && entry
                .architecture
                .as_deref()
                .is_none_or(|value| value.eq_ignore_ascii_case("x64"))
    });
    let Some(entry) = eligible.next() else {
        if config
            .entries
            .iter()
            .filter_map(|entry| entry.family.as_deref())
            .any(|f| f.eq_ignore_ascii_case("Scarlett") || f.eq_ignore_ascii_case("XboxOne"))
        {
            bail!("Xbox layout requires a compatible Game OS runtime");
        }
        bail!("MicrosoftGame.config must declare a PC x64 executable for layout launch");
    };
    ensure!(eligible.next().is_none(),
        "Multiple PC x64 executables in MicrosoftGame.config. Specify the executable path directly.");
    let exe = entry
        .name
        .as_deref()
        .context("Missing Executable Name in MicrosoftGame.config")?;
    validate_component(exe)?;
    ensure!(
        Path::new(exe)
            .extension()
            .is_some_and(|ext| ext.eq_ignore_ascii_case("exe")),
        "The manifest executable must have an .exe extension"
    );
    Ok(exe.to_owned())
}

#[derive(Default)]
struct GameConfig {
    title: Option<String>,
    entries: Vec<ExecutableEntry>,
    identities: Vec<GameIdentity>,
    has_list: bool,
}

struct GameIdentity {
    name: Option<String>,
    publisher: Option<String>,
    version: Option<String>,
}

struct ExecutableEntry {
    name: Option<String>,
    family: Option<String>,
    architecture: Option<String>,
    title: Option<String>,
    id: Option<String>,
}

fn read_manifest(path: &Path) -> Result<Vec<u8>> {
    let mut bytes = Vec::new();
    open_regular(path)?
        .take(MAX_CONFIG_BYTES + 1)
        .read_to_end(&mut bytes)
        .with_context(|| format!("Reading {}", path.display()))?;
    ensure!(
        bytes.len() as u64 <= MAX_CONFIG_BYTES,
        "Development layout manifest exceeds 1 MiB"
    );
    Ok(bytes)
}

pub(crate) fn game_title(executable: &Path) -> Option<String> {
    let name = executable.file_name()?.to_str()?;
    let bytes = read_manifest(&executable.with_file_name("MicrosoftGame.config")).ok()?;
    let config = read_game_config(&bytes).ok()?;
    let usable = |title: &str| {
        !title.trim().is_empty()
            && !title
                .trim_start()
                .to_ascii_lowercase()
                .starts_with("ms-resource:")
    };
    config
        .entries
        .into_iter()
        .find(|entry| {
            entry
                .name
                .as_deref()
                .is_some_and(|entry| entry.eq_ignore_ascii_case(name))
        })
        .and_then(|entry| entry.title)
        .filter(|title| usable(title))
        .or(config.title.filter(|title| usable(title)))
        .map(|title| title.trim().to_owned())
}

pub(crate) struct ScarlettApp {
    pub name: String,
    pub publisher: String,
    pub version: String,
    pub id: String,
}

impl ScarlettApp {
    pub(crate) fn open(executable: &Path) -> Result<Self> {
        let name = executable.file_name().and_then(|name| name.to_str());
        let name = name.context("The selected executable needs a file name")?;
        let manifest = executable.with_file_name("MicrosoftGame.config");
        let config = read_game_config(&read_manifest(&manifest)?)
            .with_context(|| format!("Reading the Scarlett app from {}", manifest.display()))?;
        Self::select(config, name)
    }

    fn select(config: GameConfig, executable: &str) -> Result<Self> {
        let [identity] = config.identities.as_slice() else {
            bail!("Console activation requires exactly one Game/Identity element");
        };
        let mut entries = config.entries.iter().filter(|entry| {
            entry
                .name
                .as_deref()
                .is_some_and(|name| name.eq_ignore_ascii_case(executable))
        });
        let entry = entries
            .next()
            .context("The selected image has no manifest executable entry")?;
        ensure!(
            entries.next().is_none(),
            "The selected image has ambiguous manifest entries"
        );
        ensure!(
            entry
                .family
                .as_deref()
                .is_some_and(|family| family.eq_ignore_ascii_case("Scarlett")),
            "Console activation requires a Scarlett executable entry"
        );
        validate_component(executable)?;
        let field = |value: &Option<String>, label| {
            value
                .as_ref()
                .filter(|value| !value.trim().is_empty())
                .cloned()
                .with_context(|| format!("Missing {label} in MicrosoftGame.config"))
        };
        Ok(Self {
            name: field(&identity.name, "Identity Name")?,
            publisher: field(&identity.publisher, "Identity Publisher")?,
            version: field(&identity.version, "Identity Version")?,
            id: field(&entry.id, "Executable Id")?,
        })
    }
}

fn read_game_config(bytes: &[u8]) -> Result<GameConfig> {
    ensure!(!bytes.is_empty(), "Empty development layout manifest");
    // SAFETY: The stream creation call copies the bounded, readable byte slice.
    let stream = unsafe {
        let raw = SHCreateMemStream(bytes.as_ptr(), bytes.len().try_into()?);
        ensure!(
            !raw.is_null(),
            "Windows could not create the manifest stream"
        );
        IStream::from_raw(raw)
    };
    let reader = unsafe {
        let mut raw = ptr::null_mut();
        CreateXmlReader(&IXmlReader::IID, &mut raw, None)?;
        ensure!(
            !raw.is_null(),
            "Windows could not create the manifest reader"
        );
        let reader = IXmlReader::from_raw(raw);
        reader.SetProperty(
            XmlReaderProperty_DtdProcessing.0 as u32,
            Some(DtdProcessing_Prohibit.0 as isize),
        )?;
        reader.SetInput(&stream)?;
        reader
    };

    let mut config = GameConfig::default();
    let mut root_seen = false;
    let mut in_list = false;
    loop {
        let mut kind = XmlNodeType::default();
        let status = unsafe { reader.Read(Some(&mut kind)) };
        if status == S_FALSE {
            break;
        }
        status.ok().context("Invalid MicrosoftGame.config XML")?;
        if kind != XmlNodeType_Element && kind != XmlNodeType_EndElement {
            continue;
        }
        let depth = unsafe { reader.GetDepth()? };
        if depth == 1 {
            in_list = false;
        }
        if kind != XmlNodeType_Element || depth > 2 || (depth == 2 && !in_list) {
            continue;
        }
        let mut raw_name = PCWSTR::null();
        let mut raw_namespace = PCWSTR::null();
        let mut name_len = 0;
        let mut namespace_len = 0;
        unsafe {
            reader.GetLocalName(&mut raw_name, Some(&mut name_len))?;
            reader.GetNamespaceUri(&mut raw_namespace, Some(&mut namespace_len))?;
        }
        if depth != 0 && namespace_len != 0 {
            continue;
        }
        let name = xml_text(raw_name, name_len)?;
        match (depth, name.as_str()) {
            (0, "Game") if namespace_len == 0 => root_seen = true,
            (0, _) => bail!("Expected a MicrosoftGame.config Game root"),
            (1, "Identity") => config.identities.push(GameIdentity {
                name: attribute(&reader, w!("Name"))?,
                publisher: attribute(&reader, w!("Publisher"))?,
                version: attribute(&reader, w!("Version"))?,
            }),
            (1, "ExecutableList") => {
                ensure!(
                    !config.has_list,
                    "MicrosoftGame.config contains multiple ExecutableList elements"
                );
                config.has_list = true;
                in_list = !unsafe { reader.IsEmptyElement().as_bool() };
            }
            (1, "ShellVisuals") => config.title = attribute(&reader, w!("DefaultDisplayName"))?,
            (2, "Executable") => {
                config.entries.push(ExecutableEntry {
                    family: attribute(&reader, w!("TargetDeviceFamily"))?,
                    architecture: attribute(&reader, w!("Architecture"))?,
                    name: attribute(&reader, w!("Name"))?,
                    title: attribute(&reader, w!("OverrideDisplayName"))?,
                    id: attribute(&reader, w!("Id"))?,
                });
            }
            _ => {}
        }
    }
    ensure!(root_seen, "MicrosoftGame.config requires a Game root");
    Ok(config)
}

fn attribute(reader: &IXmlReader, name: PCWSTR) -> Result<Option<String>> {
    unsafe {
        let status = reader.MoveToAttributeByName(name, PCWSTR::null());
        if status == S_FALSE {
            return Ok(None);
        }
        status.ok()?;
        let mut raw = PCWSTR::null();
        let mut length = 0;
        reader.GetValue(&mut raw, Some(&mut length))?;
        let value = xml_text(raw, length)?;
        reader.MoveToElement()?;
        Ok(Some(value))
    }
}

fn xml_text(raw: PCWSTR, len: u32) -> Result<String> {
    if len == 0 {
        return Ok(String::new());
    }
    ensure!(!raw.is_null(), "Invalid XML text");
    // XmlLite keeps the returned string valid until the next node or attribute move.
    Ok(String::from_utf16(unsafe {
        slice::from_raw_parts(raw.0, len as usize)
    })?)
}

pub(crate) fn validate_component(name: &str) -> Result<()> {
    let stem = name
        .split('.')
        .next()
        .unwrap_or_default()
        .trim_end()
        .to_ascii_uppercase();
    let device = matches!(
        stem.as_str(),
        "CON" | "PRN" | "AUX" | "NUL" | "CONIN$" | "CONOUT$"
    ) || ["COM", "LPT"].iter().any(|prefix| {
        stem.strip_prefix(prefix).is_some_and(|suffix| {
            matches!(
                suffix,
                "1" | "2" | "3" | "4" | "5" | "6" | "7" | "8" | "9" | "¹" | "²" | "³"
            )
        })
    });
    ensure!(
        !name.is_empty()
            && !device
            && !name.ends_with([' ', '.'])
            && !name
                .chars()
                .any(|c| c <= '\u{1f}' || "<>:\"/\\|?*".contains(c)),
        "Invalid development layout filename {name:?}"
    );
    Ok(())
}

fn is_ordinary(metadata: &Metadata) -> bool {
    metadata.file_attributes() & FILE_ATTRIBUTE_REPARSE_POINT == 0
}

fn opened_directory(path: &Path) -> Result<PathBuf> {
    let metadata =
        fs::symlink_metadata(path).with_context(|| format!("Opening {}", path.display()))?;
    ensure!(
        metadata.is_dir() && is_ordinary(&metadata),
        "Expected an ordinary development directory: {}",
        path.display()
    );
    path.canonicalize()
        .with_context(|| format!("Resolving {}", path.display()))
}

fn open_regular(source: &Path) -> Result<File> {
    let input = OpenOptions::new()
        .read(true)
        .custom_flags(FILE_FLAG_OPEN_REPARSE_POINT)
        .open(source)
        .with_context(|| format!("Opening development file {}", source.display()))?;
    let metadata = input
        .metadata()
        .with_context(|| format!("Reading development file {}", source.display()))?;
    ensure!(
        metadata.is_file() && is_ordinary(&metadata),
        "Development source must be an ordinary file: {}",
        source.display()
    );
    Ok(input)
}

pub(crate) fn copy_asset(source: &Path, destination: &Path, name: &str) -> Result<()> {
    let mut input = open_regular(source)?;
    let mut output = File::create_new(destination)
        .with_context(|| format!("Creating private development asset {name}"))?;
    io::copy(&mut input, &mut output)
        .with_context(|| format!("Copying development asset {}", source.display()))?;
    Ok(())
}

pub(crate) fn copy_content(source: &Path, destination: &Path) -> Result<()> {
    let mut pending = vec![(opened_directory(source)?, destination.to_owned())];
    while let Some((directory, output)) = pending.pop() {
        for item in fs::read_dir(&directory)
            .with_context(|| format!("Reading development content {}", directory.display()))?
        {
            let item = item?;
            let name = item.file_name();
            let name = name
                .to_str()
                .context("Development content filename is not valid Unicode")?;
            validate_component(name)?;
            let input = item.path();
            let target = output.join(name);
            let metadata = fs::symlink_metadata(&input)?;
            ensure!(
                is_ordinary(&metadata),
                "Development content cannot follow reparse points: {}",
                input.display()
            );
            if metadata.is_dir() {
                fs::create_dir(&target).with_context(|| {
                    format!("Creating private content directory {}", target.display())
                })?;
                let canonical = opened_directory(&input)?;
                ensure!(
                    canonical == input,
                    "Development content directory changed during staging: {}",
                    input.display()
                );
                pending.push((canonical, target));
            } else {
                copy_asset(&input, &target, name)?;
            }
        }
    }
    Ok(())
}
