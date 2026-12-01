//! Windows startup preflight, provider staging and runtime state.

#[cfg(all(windows, target_arch = "x86_64"))]
use crate::dependencies::RuntimeExport;
use anyhow::{bail, Result};
use std::collections::HashMap;
use std::sync::{Arc, Mutex};

/// The read-only startup plan used before both native and staged execution.
#[cfg(all(windows, target_arch = "x86_64"))]
pub struct NativeStartupPlan {
    pub imports: crate::dependencies::ImportAudit,
    pub game_os_image: bool,
    eligibility: Result<()>,
}

#[cfg(all(windows, target_arch = "x86_64"))]
impl NativeStartupPlan {
    fn new(
        executable: &crate::loader::XboxExecutable,
        imports: crate::dependencies::ImportAudit,
    ) -> Self {
        let eligibility = crate::hle::require_windows_provider(executable).and_then(|()| {
            if !imports.game_os_dependencies.is_empty() {
                let names: Vec<_> = imports
                    .game_os_dependencies
                    .iter()
                    .map(String::as_str)
                    .collect();
                bail!(
                    "These dependencies require a compatible Game OS runtime: {}",
                    names.join(", ")
                );
            }
            Ok(())
        });
        Self {
            imports,
            game_os_image: crate::hle::is_game_os(executable),
            eligibility,
        }
    }

    pub fn windows_provider_blocker(&self) -> Option<&anyhow::Error> {
        self.eligibility.as_ref().err()
    }

    pub fn native_provider_files(&self) -> impl Iterator<Item = (&str, &str)> {
        self.imports
            .native_files
            .iter()
            .map(|(name, image)| (name.as_str(), image.path.as_str()))
    }

    pub fn runtime_module_names(&self) -> impl Iterator<Item = &str> {
        self.imports.runtime_modules.iter().map(String::as_str)
    }

    pub fn check(&self) -> Result<()> {
        let imports = self.imports.require_complete();
        match (imports, &self.eligibility) {
            (Err(imports), Err(eligibility)) => bail!("{eligibility}\n{imports:#}"),
            (Err(error), _) => Err(error),
            (_, Err(error)) => bail!("{error:#}"),
            (Ok(()), Ok(())) => Ok(()),
        }
    }
}

#[cfg(all(windows, target_arch = "x86_64"))]
pub fn plan_native(executable: &crate::loader::XboxExecutable) -> Result<NativeStartupPlan> {
    let audit = crate::dependencies::audit(executable)?;
    Ok(NativeStartupPlan::new(executable, audit))
}

/// Audit the explicit provider set selected by the staged launcher.
#[cfg(all(windows, target_arch = "x86_64"))]
pub fn plan_development(
    executable: &crate::loader::XboxExecutable,
    provider_directory: &std::path::Path,
) -> Result<NativeStartupPlan> {
    plan_development_with_modules(executable, provider_directory, &[])
}

#[cfg(all(windows, target_arch = "x86_64"))]
pub fn plan_development_with_modules(
    executable: &crate::loader::XboxExecutable,
    provider_directory: &std::path::Path,
    modules: &[&std::path::Path],
) -> Result<NativeStartupPlan> {
    plan_development_with_exports(executable, provider_directory, modules, &[])
}

#[cfg(all(windows, target_arch = "x86_64"))]
pub fn plan_development_with_exports(
    executable: &crate::loader::XboxExecutable,
    provider_directory: &std::path::Path,
    modules: &[&std::path::Path],
    exports: &[RuntimeExport],
) -> Result<NativeStartupPlan> {
    plan_development_inner(executable, Some(provider_directory), modules, exports)
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn plan_development_inner(
    executable: &crate::loader::XboxExecutable,
    provider_directory: Option<&std::path::Path>,
    modules: &[&std::path::Path],
    exports: &[RuntimeExport],
) -> Result<NativeStartupPlan> {
    use anyhow::{ensure, Context};

    crate::hle::require_windows_provider(executable)?;
    let providers = provider_directory
        .map(|directory| -> Result<_> {
            let resolved = directory.canonicalize().with_context(|| {
                format!(
                    "Opening development provider directory {}",
                    directory.display()
                )
            })?;
            ensure!(
                resolved.is_dir(),
                "Expected a development provider directory"
            );
            Ok(resolved)
        })
        .transpose()?;
    let audit = crate::dependencies::audit_development(executable, providers.as_deref(), modules, exports)?;
    Ok(NativeStartupPlan::new(executable, audit))
}

/// Run an authorised Windows-compatible image using the native process loader.
#[cfg(all(windows, target_arch = "x86_64"))]
pub fn launch_native(executable: &mut crate::loader::XboxExecutable, args: &[&str]) -> Result<()> {
    let source = std::path::absolute(&executable.path)?;
    checked_native_plan(executable)?;
    crate::kernel::run_windows_process(&executable.path, &source, args, None)
}

/// Launch a Windows executable or PC layout locally. Game OS startup failures
/// appear in the native game window.
#[cfg(all(windows, target_arch = "x86_64"))]
pub fn launch_game(path: &str, args: &[&str]) -> Result<()> {
    if std::path::Path::new(path).is_dir() {
        let target = DevelopmentTarget::open(path)?;
        return launch_development_inner(
            &target.executable,
            None,
            target.layout.as_ref(),
            &[],
            &[],
            &[],
            args,
        );
    }
    let open_window =
        || crate::game_window::GameWindow::open(std::path::Path::new(path), 960, 540, true);
    let mut executable = match crate::loader::load_executable(path) {
        Ok(executable) => executable,
        Err(blocker) => {
            return report_game_startup_failure(&open_window()?, blocker)
        }
    };
    if !crate::hle::is_game_os(&executable) {
        return launch_native(&mut executable, args);
    }
    let window = open_window()?;
    let Err(blocker) = checked_native_plan(&executable) else {
        bail!("Console startup requires an authorised hosted Game OS provider");
    };
    log::info!("Console startup stopped before process creation or target import binding");
    report_game_startup_failure(&window, blocker)
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn report_game_startup_failure(
    window: &crate::game_window::GameWindow,
    blocker: anyhow::Error,
) -> Result<()> {
    window.show_error(&format!("Game startup stopped\n\n{blocker:#}"));
    window.wait_for_close()?;
    Err(blocker)
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn checked_native_plan(executable: &crate::loader::XboxExecutable) -> Result<NativeStartupPlan> {
    crate::loader::probe_image_layout(executable)?;
    let plan = plan_native(executable)?;
    plan.check()?;
    Ok(plan)
}

/// Run an eligible development image against an explicitly selected provider set.
/// Windows binds the copied image and providers from a private application directory.
#[cfg(all(windows, target_arch = "x86_64"))]
pub fn launch_development(
    executable: &crate::loader::XboxExecutable,
    provider_directory: &std::path::Path,
    args: &[&str],
) -> Result<()> {
    launch_development_with_assets(executable, provider_directory, &[], args)
}

/// Run an eligible application with explicit assets under its private `content` directory.
#[cfg(all(windows, target_arch = "x86_64"))]
pub fn launch_development_with_assets(
    executable: &crate::loader::XboxExecutable,
    provider_directory: &std::path::Path,
    assets: &[&std::path::Path],
    args: &[&str],
) -> Result<()> {
    launch_development_bundle(executable, provider_directory, assets, &[], args)
}

/// Stage explicitly declared late-loaded modules alongside the startup dependencies.
#[cfg(all(windows, target_arch = "x86_64"))]
pub fn launch_development_bundle(
    executable: &crate::loader::XboxExecutable,
    provider_directory: &std::path::Path,
    assets: &[&std::path::Path],
    modules: &[&std::path::Path],
    args: &[&str],
) -> Result<()> {
    launch_development_inner(
        executable,
        Some(provider_directory),
        None,
        assets,
        modules,
        &[],
        args,
    )
}

/// A direct executable or a directory containing a loose PC development layout.
#[cfg(all(windows, target_arch = "x86_64"))]
pub struct DevelopmentTarget {
    pub executable: crate::loader::XboxExecutable,
    layout: Option<crate::development_layout::Layout>,
}

#[cfg(all(windows, target_arch = "x86_64"))]
impl DevelopmentTarget {
    pub fn open(path: &str) -> Result<Self> {
        use anyhow::Context;
        use std::path::Path;

        if !Path::new(path).is_dir() {
            let executable = crate::loader::load_executable(path)?;
            return Ok(Self {
                executable,
                layout: None,
            });
        }
        let layout = crate::development_layout::Layout::open(Path::new(path))?;
        let executable = crate::loader::load_executable(
            layout
                .executable
                .to_str()
                .context("Invalid manifest executable path")?,
        )?;
        Ok(Self {
            executable,
            layout: Some(layout),
        })
    }

    pub fn launch(
        &self,
        provider_directory: &std::path::Path,
        assets: &[&std::path::Path],
        modules: &[&std::path::Path],
        args: &[&str],
    ) -> Result<()> {
        self.launch_with_exports(provider_directory, assets, modules, &[], args)
    }

    pub fn launch_with_exports(
        &self,
        provider_directory: &std::path::Path,
        assets: &[&std::path::Path],
        modules: &[&std::path::Path],
        exports: &[RuntimeExport],
        args: &[&str],
    ) -> Result<()> {
        launch_development_inner(
            &self.executable,
            Some(provider_directory),
            self.layout.as_ref(),
            assets,
            modules,
            exports,
            args,
        )
    }
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn launch_development_inner(
    executable: &crate::loader::XboxExecutable,
    provider_directory: Option<&std::path::Path>,
    layout: Option<&crate::development_layout::Layout>,
    assets: &[&std::path::Path],
    modules: &[&std::path::Path],
    exports: &[RuntimeExport],
    args: &[&str],
) -> Result<()> {
    use anyhow::{ensure, Context};
    use std::path::Path;

    crate::hle::require_windows_provider(executable)?;
    let source_image = crate::loader::load_pe_for_staging(&executable.path)?;
    ensure!(
        executable.has_same_load_contract(&source_image),
        "The selected executable changed before staging"
    );
    let plan = plan_development_inner(&source_image, provider_directory, modules, exports)?;
    plan.check()?;

    let source = Path::new(&executable.path);
    let filename = source.file_name().context("Executable has no filename")?;
    let needs_graphics_cache = plan
        .imports
        .native_files
        .keys()
        .any(|name| name.eq_ignore_ascii_case("d3d12_xs.dll"));
    let staging = NativeStage::create()?;
    let staged_image = staging.0.join(filename);
    source_image.copy_to_stage(&staged_image)?;
    for (name, image) in &plan.imports.native_files {
        ensure!(
            !filename.eq_ignore_ascii_case(name),
            "DLL name collides with the executable"
        );
        let destination = staging.0.join(name);
        image.copy_to_stage(&destination)?;
    }

    if let Some(layout) = layout {
        layout.stage_manifest(&staging.0)?;
    }
    staging.copy_assets(layout.and_then(|layout| layout.content.as_deref()), assets)?;

    let staged =
        crate::loader::load_pe_for_staging(staged_image.to_str().context("Invalid staged path")?)?;
    source_image.verify_staged_image(&staged)?;
    crate::loader::probe_image_layout(&staged)?;
    let module_paths: Vec<_> = plan
        .runtime_module_names()
        .map(|name| staging.0.join(name))
        .collect();
    let staged_modules: Vec<_> = module_paths.iter().map(|path| path.as_path()).collect();
    let staged_plan = NativeStartupPlan::new(
        &staged,
        crate::dependencies::audit_development(&staged, None, &staged_modules, exports)?,
    );
    staged_plan.check()?;
    plan.imports.verify_staged_providers(&staged_plan.imports)?;
    let (ordinary, delayed) = staged_plan.imports.import_counts();
    log::info!(
        "Audited {ordinary} ordinary and {delayed} delayed import references for {} with {} private DLLs",
        filename.to_string_lossy(),
        staged_plan.imports.native_files.len()
    );
    if !exports.is_empty() {
        log::info!("Audited {} declared runtime exports for {}", exports.len(), filename.to_string_lossy());
    }
    drop(plan);
    drop(source_image);
    let cache = if needs_graphics_cache {
        staging.cache_directory()
    } else {
        None
    };
    let source = std::path::absolute(source)?;
    crate::kernel::run_windows_process(&staged.path, &source, args, cache.as_deref())
}

#[cfg(all(windows, target_arch = "x86_64"))]
struct NativeStage(std::path::PathBuf);

#[cfg(all(windows, target_arch = "x86_64"))]
impl NativeStage {
    fn copy_assets(
        &self,
        content: Option<&std::path::Path>,
        assets: &[&std::path::Path],
    ) -> Result<()> {
        use crate::development_layout::{copy_asset, copy_content, validate_component};
        use anyhow::Context;
        use std::fs;

        if content.is_none() && assets.is_empty() {
            return Ok(());
        }
        let directory = self.0.join("content");
        fs::create_dir(&directory).context("Creating private development content directory")?;
        if let Some(content) = content {
            copy_content(content, &directory)?;
        }
        for source in assets {
            let name = source
                .file_name()
                .context("Development asset has no filename")?;
            let name = name
                .to_str()
                .context("Development asset filename is not valid Unicode")?;
            validate_component(name)?;
            copy_asset(source, &directory.join(name), name)?;
        }
        Ok(())
    }

    fn cache_directory(&self) -> Option<std::path::PathBuf> {
        use std::os::windows::fs::MetadataExt;
        let directory = self.0.parent()?.join("development-graphics-cache-v1");
        if let Err(error) = std::fs::create_dir(&directory) {
            if error.kind() != std::io::ErrorKind::AlreadyExists {
                return None;
            }
        }
        let metadata = std::fs::symlink_metadata(&directory).ok()?;
        const REPARSE_POINT: u32 = 0x400;
        (metadata.is_dir()
            && metadata.file_attributes() & REPARSE_POINT == 0
            && directory.canonicalize().ok()? == directory)
            .then_some(directory)
    }

    fn create() -> Result<Self> {
        use std::sync::atomic::{AtomicU64, Ordering};
        use std::time::{SystemTime, UNIX_EPOCH};

        static NEXT: AtomicU64 = AtomicU64::new(0);
        let now = SystemTime::now().duration_since(UNIX_EPOCH)?.as_nanos();
        let workspace = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).canonicalize()?;
        let target = workspace.join("target");
        match std::fs::create_dir(&target) {
            Ok(()) => {}
            Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => {}
            Err(error) => return Err(error.into()),
        }
        let root = target.canonicalize()?;
        anyhow::ensure!(
            root == target,
            "The development staging directory must stay in Revenge's target directory"
        );
        loop {
            let sequence = NEXT.fetch_add(1, Ordering::Relaxed);
            let directory = root.join(format!(
                "revenge-dev-{}-{now:x}-{sequence}",
                std::process::id()
            ));
            match std::fs::create_dir(&directory) {
                Ok(()) => return Ok(Self(directory)),
                Err(error) if error.kind() == std::io::ErrorKind::AlreadyExists => continue,
                Err(error) => return Err(error.into()),
            }
        }
    }
}

#[cfg(all(windows, target_arch = "x86_64"))]
impl Drop for NativeStage {
    fn drop(&mut self) {
        if let Err(error) = std::fs::remove_dir_all(&self.0) {
            log::warn!(
                "Could not clean development application directory {}: {error}",
                self.0.display()
            );
        }
    }
}

/// Runtime state for the compatibility layer
pub struct RuntimeState {
    /// Memory manager for the virtual address space
    pub memory_manager: MemoryManager,
    /// Thread manager for handling Xbox threads
    pub thread_manager: ThreadManager,
    /// Loaded modules and their symbols
    pub modules: HashMap<String, ModuleInfo>,
}

/// Memory management structure
pub struct MemoryManager {
    /// Base address for the virtual memory space
    pub base_address: u64,
    /// Total memory size
    pub total_size: usize,
    /// Allocated regions
    pub allocated_regions: Vec<MemoryRegion>,
}

/// Memory region information
pub struct MemoryRegion {
    /// Start address of the region
    pub start: u64,
    /// Size of the region
    pub size: usize,
    /// Protection flags
    pub protection: MemoryProtection,
}

/// Memory protection flags
#[derive(Debug, Clone, Copy)]
pub enum MemoryProtection {
    Read,
    ReadWrite,
    Execute,
    ReadExecute,
    ReadWriteExecute,
}

impl Default for MemoryProtection {
    fn default() -> Self {
        MemoryProtection::Read
    }
}

/// Thread management structure
pub struct ThreadManager {
    /// Active threads
    pub active_threads: Vec<ThreadInfo>,
    /// Thread ID counter
    pub thread_id_counter: u32,
}

/// Information about a thread
pub struct ThreadInfo {
    /// Thread identifier
    pub id: u32,
    /// Thread entry point
    pub entry_point: u64,
    /// Stack information
    pub stack: StackInfo,
    /// Thread handle (Windows-specific)
    pub handle: *mut std::ffi::c_void,
}

/// Stack information for a thread
pub struct StackInfo {
    /// Stack base address
    pub base: u64,
    /// Stack size
    pub size: usize,
}

/// Information about a loaded module
#[derive(Debug)]
pub struct ModuleInfo {
    /// Module name
    pub name: String,
    /// Base address
    pub base_address: u64,
    /// Size of the module
    pub size: usize,
    /// Export table
    pub exports: Vec<ExportInfo>,
}

/// Information about an exported function
#[derive(Debug)]
pub struct ExportInfo {
    /// Function name
    pub name: String,
    /// Function address
    pub address: u64,
}

/// Runtime environment for the compatibility layer
pub struct Runtime {
    /// Current runtime state
    pub state: Arc<Mutex<RuntimeState>>,
}

impl Runtime {
    /// Creates a new runtime environment
    pub fn new() -> Result<Self> {
        #[cfg(all(windows, target_arch = "x86_64"))]
        let (minimum, maximum) = crate::kernel::user_address_bounds();
        #[cfg(not(all(windows, target_arch = "x86_64")))]
        let (minimum, maximum): (usize, usize) = (0, 0);
        let total_size = maximum
            .checked_sub(minimum)
            .and_then(|span| span.checked_add(1))
            .ok_or_else(|| anyhow::anyhow!("Invalid host address bounds"))?;
        let memory_manager = MemoryManager {
            base_address: minimum as u64,
            total_size,
            allocated_regions: Vec::new(),
        };

        let thread_manager = ThreadManager {
            active_threads: Vec::new(),
            thread_id_counter: 0,
        };

        let runtime_state = RuntimeState {
            memory_manager,
            thread_manager,
            modules: HashMap::new(),
        };

        Ok(Runtime {
            state: Arc::new(Mutex::new(runtime_state)),
        })
    }

    /// Validate host runtime metadata. Guest context is established separately.
    pub fn initialize(&self) -> Result<()> {
        let state = self
            .state
            .lock()
            .map_err(|_| anyhow::anyhow!("Host runtime state is poisoned"))?;
        anyhow::ensure!(
            state.memory_manager.total_size > 1,
            "Host address range is unavailable"
        );
        Ok(())
    }

    /// Raw guest entry points require a compatible guest image and runtime.
    pub fn create_thread(&self, entry_point: u64) -> Result<u32> {
        bail!("No guest thread context for entry point 0x{entry_point:x}")
    }

    /// Starts execution once guest image mapping and thread startup are implemented.
    pub fn start_execution(&self, entry_point: u64) -> Result<()> {
        bail!("Guest image mapping and thread startup are unavailable (preferred entry point 0x{entry_point:x})")
    }

    /// Executes the loaded guest image.
    pub fn execute(&self, entry_point: u64) -> Result<()> {
        self.start_execution(entry_point)
    }
}
