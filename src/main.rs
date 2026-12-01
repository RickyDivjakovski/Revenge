//! Command-line interface for the Revenge compatibility layer.

use anyhow::{bail, Context, Result};
use revenge::loader;
#[cfg(all(windows, target_arch = "x86_64"))]
use revenge::runtime;
use std::env;

fn main() {
    env_logger::init();
    if let Err(error) = run() {
        eprintln!("{error:#}");
        #[cfg(all(windows, target_arch = "x86_64"))]
        if let Some(code) = error
            .downcast_ref::<revenge::kernel::NativeProcessExit>()
            .and_then(revenge::kernel::NativeProcessExit::code)
        {
            std::process::exit(code);
        }
        std::process::exit(1);
    }
}

fn run() -> Result<()> {
    let args: Vec<_> = env::args().skip(1).collect();
    match args.as_slice() {
        [option, path] if option == "--inspect" && path != "--symbols" => inspect(path, false),
        [option, symbols, path] if option == "--inspect" && symbols == "--symbols" => {
            inspect(path, true)
        }
        #[cfg(all(windows, target_arch = "x86_64"))]
        [option, path] if dependency_mode(option) && path != "--symbols" => {
            print_dependencies(path, false, option == "--package-dependencies")
        }
        #[cfg(all(windows, target_arch = "x86_64"))]
        [option, symbols, path] if dependency_mode(option) && symbols == "--symbols" => {
            print_dependencies(path, true, option == "--package-dependencies")
        }
        #[cfg(all(windows, target_arch = "x86_64"))]
        [option, path, candidate] if option == "--compare-provider" => {
            compare_provider(path, candidate)
        }
        #[cfg(all(windows, target_arch = "x86_64"))]
        [option, path, package @ ..] if option == "--scarlett-identity" && package.len() <= 1 => {
            let title = revenge::scarlett::TitleIdentity::open(path)?;
            if let [package] = package {
                title.verify_package(package)?;
                println!("{}", title.aumid());
            } else {
                println!("Manifest application ID {}", title.aumid());
                println!("Manifest package version {}", title.version());
            }
            Ok(())
        }
        #[cfg(all(windows, target_arch = "x86_64"))]
        [option, path, rest @ ..] if option == "--play" => {
            let args = child_args(rest)?;
            runtime::launch_game(path, &args)
                .with_context(|| format!("Cannot launch {path}"))
        }
        #[cfg(all(windows, target_arch = "x86_64"))]
        [option, path] if option == "--startup-plan" => {
            let executable = loader::load_executable(path)?;
            let plan = runtime::plan_native(&executable)?;
            print_startup_plan(path, &plan);
            Ok(())
        }
        #[cfg(all(windows, target_arch = "x86_64"))]
        [option, mode, providers, path, rest @ ..] if option == "--startup-plan" && mode == "--development-runtime" => {
            let inputs = development_inputs(rest)?;
            anyhow::ensure!(inputs.assets.is_empty() && inputs.pending.is_empty(),
                "The startup plan accepts only --runtime-module and --runtime-export after the executable");
            let target = runtime::DevelopmentTarget::open(path)?;
            let plan = runtime::plan_development_with_exports(
                &target.executable, std::path::Path::new(providers), &inputs.modules, &inputs.exports)?;
            println!("Development providers: {providers}");
            for (name, source) in plan.native_provider_files() {
                println!("  {name} <- {source}");
            }
            for name in plan.runtime_module_names() {
                println!("  Declared runtime module: {name}");
            }
            for (export, resolution) in plan.imports.runtime_export_resolutions() {
                match resolution {
                    Ok(provider) => println!("  Planned runtime export {export} => {provider}"),
                    Err(reason) => println!("  Unresolved runtime export {export}: {reason}"),
                }
            }
            print_startup_plan(&target.executable.path, &plan);
            Ok(())
        }
        #[cfg(all(windows, target_arch = "x86_64"))]
        [option, providers, path, rest @ ..] if option == "--development-runtime" => {
            let inputs = development_inputs(rest)?;
            let child_args = child_args(inputs.pending)?;
            runtime::DevelopmentTarget::open(path)
                .and_then(|target| target.launch_with_exports(
                    std::path::Path::new(providers), &inputs.assets, &inputs.modules, &inputs.exports, &child_args,
                ))
                .with_context(|| format!("Cannot launch development application {path}"))
        }
        #[cfg(all(windows, target_arch = "x86_64"))]
        [path, rest @ ..] if !path.starts_with("--") => {
            let child_args = child_args(rest)?;
            let mut executable = loader::load_executable(path)?;
            runtime::launch_native(&mut executable, &child_args)
                .with_context(|| format!("Cannot launch {path}"))
        }
        _ => bail!(
            "Usage: revenge.exe --play <executable-or-layout> [-- <args>]\n       revenge.exe [--inspect|--dependencies|--package-dependencies [--symbols]] <executable> [-- <args>]\n       revenge.exe --startup-plan <executable>\n       revenge.exe --startup-plan --development-runtime <provider-directory> <executable-or-layout> [--runtime-module <dll> | --runtime-export <dll!export>]...\n       revenge.exe --development-runtime <provider-directory> <executable-or-layout> [--asset <file> | --runtime-module <dll> | --runtime-export <dll!export>]... [-- <args>]\n       revenge.exe --compare-provider <executable> <dll>"
        ),
    }
}

#[cfg(all(windows, target_arch = "x86_64"))]
struct DevelopmentInputs<'a> {
    assets: Vec<&'a std::path::Path>,
    modules: Vec<&'a std::path::Path>,
    exports: Vec<revenge::dependencies::RuntimeExport>,
    pending: &'a [String],
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn development_inputs(mut pending: &[String]) -> Result<DevelopmentInputs<'_>> {
    let mut assets = Vec::new();
    let mut modules = Vec::new();
    let mut exports = Vec::new();
    while let Some((option, rest)) = pending.split_first() {
        if option == "--runtime-export" {
            let (export, remaining) = rest.split_first().context("Expected a symbol after --runtime-export")?;
            exports.push(export.parse()?);
            pending = remaining;
            continue;
        }
        let paths = match option.as_str() {
            "--asset" => &mut assets,
            "--runtime-module" => &mut modules,
            _ => break,
        };
        let (path, rest) = rest.split_first().context(format!("Expected a file after {option}"))?;
        anyhow::ensure!(!path.starts_with("--"), "Expected a file after {option}");
        paths.push(std::path::Path::new(path));
        pending = rest;
    }
    Ok(DevelopmentInputs { assets, modules, exports, pending })
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn print_startup_plan(path: &str, plan: &runtime::NativeStartupPlan) {
    let (eager, delayed) = plan.imports.import_counts();
    println!("Startup plan for {path}");
    println!("Static import references: {} ({eager} non-delay, {delayed} delay within the audited images)", eager + delayed);
    println!("Statically unresolved: {}", plan.imports.unresolved());
    for (name, count) in plan.imports.unresolved_by_library() {
        println!("  {name}: {count}");
    }
    println!("Game OS image marker: {}", plan.game_os_image);
    let windows_provider = if plan.windows_provider_blocker().is_some() { "rejected" } else { "eligible" };
    println!("Revenge Windows-provider gate: {windows_provider}");
    println!("Target-bound imports observed: 0 (read-only plan)");
    println!("SDK deployment, platform authentication and title entitlement: not checked by this plan");
    match plan.check() {
        Ok(()) => println!("Windows startup preflight passed"),
        Err(reason) => println!("Startup blocked: {reason:#}"),
    }
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn child_args(rest: &[String]) -> Result<Vec<&str>> {
    match rest {
        [] => Ok(Vec::new()),
        [separator, args @ ..] if separator == "--" => Ok(args.iter().map(String::as_str).collect()),
        _ => bail!("Separate executable arguments with --"),
    }
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn dependency_mode(option: &str) -> bool {
    matches!(option, "--dependencies" | "--package-dependencies")
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn compare_provider(path: &str, candidate_path: &str) -> Result<()> {
    let executable = loader::load_executable(path)?;
    let comparison = revenge::dependencies::compare_provider(&executable, candidate_path)?;
    println!("Candidate DLL: {candidate_path}");
    println!("Package symbol requirements:");
    for symbol in comparison.required {
        let status = symbol.resolution.unwrap_or_else(|status| status);
        println!("  {}: {status}", symbol.symbol);
    }
    println!(
        "Candidate dependency references unresolved: {}",
        comparison.dependencies.unresolved()
    );
    for library in &comparison.dependencies.libraries {
        for symbol in &library.symbols {
            if let Err(reason) = &symbol.resolution {
                println!(
                    "  {} -> {}!{}: {reason}",
                    library.importer, library.name, symbol.symbol
                );
            }
        }
    }
    Ok(())
}

#[cfg(all(windows, target_arch = "x86_64"))]
fn print_dependencies(path: &str, show_symbols: bool, all_package_dlls: bool) -> Result<()> {
    let image = loader::load_executable(path)?;
    let audit = if all_package_dlls {
        revenge::dependencies::audit_package(&image)?
    } else {
        revenge::dependencies::audit(&image)?
    };
    println!("Image: {}", image.path);
    println!(
        "Direct imports: {} DLL descriptors, {} symbols",
        image.imports.len(),
        image
            .imports
            .iter()
            .map(|library| library.symbols.len())
            .sum::<usize>()
    );
    for (index, library) in audit.libraries.iter().enumerate() {
        if index == audit.reachable_edges {
            println!("Additional package DLL import graph:");
        }
        let kind = if library.delayed { "delay" } else { "static" };
        println!(
            "{} -> {} [{kind}, {} symbols, IAT RVA {:#x}] {}",
            library.importer,
            library.name,
            library.symbols.len(),
            library.iat_rva,
            library.provider
        );
        for symbol in &library.symbols {
            match &symbol.resolution {
                Ok(provider) if show_symbols => println!("  {} => {provider}", symbol.symbol),
                Ok(_) => {}
                Err(reason) => println!("  {} => unresolved: {reason}", symbol.symbol),
            }
        }
    }
    for path in &audit.additional_dlls {
        println!("Additional package DLL inspected: {path}");
    }
    for error in &audit.package_errors {
        println!("Package DLL inspection failed: {error}");
    }
    let symbols = audit
        .libraries
        .iter()
        .map(|library| library.symbols.len())
        .sum::<usize>();
    println!(
        "Checked {} import edges and {symbols} symbol references. Unresolved: {}.",
        audit.libraries.len(),
        audit.unresolved()
    );
    Ok(())
}

fn inspect(path: &str, show_symbols: bool) -> Result<()> {
    let executable = loader::load_executable(path)?;
    println!("Image: {}", executable.path);
    println!("Format: AMD64 PE32+ (subsystem {})", executable.subsystem);
    println!("Preferred image base: {:#x}", executable.base_address);
    println!("Preferred entry point: {:#x}", executable.entry_point);
    println!("Image size: {:#x}", executable.image_size);
    println!(
        "Sections ({}): {}",
        executable.sections.len(),
        executable
            .sections
            .iter()
            .map(|section| section.name.as_str())
            .collect::<Vec<_>>()
            .join(", ")
    );

    println!("Direct DLL imports ({}):", executable.imports.len());
    for library in &executable.imports {
        println!("  {} ({} symbols)", library.name, library.symbols.len());
        if show_symbols {
            for symbol in &library.symbols {
                match symbol {
                    loader::ImportSymbol::Name(name) => println!("    {name}"),
                    loader::ImportSymbol::Ordinal(ordinal) => println!("    ordinal {ordinal}"),
                }
            }
        }
    }
    println!(
        "Named exports ({}): {}",
        executable.exports.len(),
        executable.exports.join(", ")
    );
    println!("x64 unwind entries: {}", executable.startup.unwind_entries);
    if let Some(rva) = executable.startup.entry_unwind_rva {
        println!("Entry point unwind info: RVA {rva:#x}");
    }
    for (kind, count) in &executable.startup.base_relocations {
        println!("Base relocations of type {kind}: {count}");
    }
    if let Some(tls) = &executable.startup.tls {
        println!(
            "Static TLS: {} template bytes, {} zero-fill bytes, index RVA {:#x}, {} callbacks",
            tls.template_bytes,
            tls.zero_fill_bytes,
            tls.index_rva,
            tls.callback_rvas.len()
        );
        for rva in &tls.callback_rvas {
            println!("  TLS callback RVA {rva:#x}");
        }
    }
    for (index, name) in [
        (3, "Exception"),
        (5, "Base relocation"),
        (9, "TLS"),
        (10, "Load configuration"),
        (13, "Delay-load import"),
    ] {
        if let Some(directory) = executable.directories.get(index).filter(|d| d.address != 0) {
            println!(
                "{name} directory: RVA {:#x}, size {:#x}",
                directory.address, directory.size
            );
        }
    }
    #[cfg(all(windows, target_arch = "x86_64"))]
    {
        let regions = loader::probe_image_layout(&executable)?;
        println!("Windows image mapping: {} page regions", regions.len());
        for region in regions {
            println!(
                "  RVA {:#010x}..{:#010x}, state {:#06x}, protection {:#04x}",
                region.rva,
                region.rva + region.size,
                region.state,
                region.protection,
            );
        }
    }
    Ok(())
}
