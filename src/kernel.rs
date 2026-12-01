//! Windows kernel services used by the supported runtime providers.

use anyhow::{Context, Result};
use std::{
    ffi::c_void,
    fmt,
    io,
    mem::{size_of, MaybeUninit},
    path,
    process::{Command, ExitStatus},
};
use windows_sys::Win32::Foundation::{ERROR_INVALID_PARAMETER, ERROR_NOT_SUPPORTED, HANDLE};
use windows_sys::Win32::System::Memory::{
    MemExtendedParameterAddressRequirements, VirtualAlloc, VirtualAlloc2, VirtualQueryEx,
    MEMORY_BASIC_INFORMATION, MEM_ADDRESS_REQUIREMENTS, MEM_COMMIT, MEM_EXTENDED_PARAMETER,
    MEM_EXTENDED_PARAMETER_0, MEM_EXTENDED_PARAMETER_1, MEM_REPLACE_PLACEHOLDER, MEM_RESERVE,
    MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, PAGE_READONLY, PAGE_READWRITE,
};
use windows_sys::Win32::System::SystemInformation::{GetSystemInfo, SYSTEM_INFO};
use windows_sys::Win32::System::Threading::{GetCurrentProcess, GetCurrentProcessId, GetProcessId};

pub fn user_address_bounds() -> (usize, usize) {
    let mut info = SYSTEM_INFO::default();
    unsafe { GetSystemInfo(&mut info) };
    (
        info.lpMinimumApplicationAddress as usize,
        info.lpMaximumApplicationAddress as usize,
    )
}

/// Reserve and commit ordinary, non-executable CPU memory in this process.
pub fn allocate_cpu_pages(
    address: *const c_void,
    size: usize,
    allocation: u32,
    protection: u32,
) -> io::Result<*mut c_void> {
    allocate_cpu_pages_with_alignment(address, size, allocation, protection, None)
}

pub fn allocate_cpu_pages_with_alignment(
    address: *const c_void,
    size: usize,
    allocation: u32,
    protection: u32,
    alignment: Option<usize>,
) -> io::Result<*mut c_void> {
    allocate_cpu_pages_with_limits(address, size, allocation, protection, alignment, None)
}

/// Allocate ordinary CPU pages with optional alignment and an inclusive VA ceiling.
pub fn allocate_cpu_pages_with_limits(
    address: *const c_void,
    size: usize,
    allocation: u32,
    protection: u32,
    alignment: Option<usize>,
    address_bits: Option<u32>,
) -> io::Result<*mut c_void> {
    let invalid = || io::Error::from_raw_os_error(ERROR_INVALID_PARAMETER as i32);
    if !matches!(protection, PAGE_NOACCESS | PAGE_READONLY | PAGE_READWRITE) {
        return Err(io::Error::from_raw_os_error(ERROR_NOT_SUPPORTED as i32));
    }
    let placeholder = allocation & (MEM_RESERVE_PLACEHOLDER | MEM_REPLACE_PLACEHOLDER);
    if size == 0 || allocation == 0 || allocation & !(MEM_RESERVE | MEM_COMMIT | placeholder) != 0 {
        return Err(invalid());
    }
    match placeholder {
        0 => {}
        MEM_RESERVE_PLACEHOLDER
            if allocation == (MEM_RESERVE | MEM_RESERVE_PLACEHOLDER)
                && protection == PAGE_NOACCESS => {}
        MEM_REPLACE_PLACEHOLDER if allocation & MEM_RESERVE != 0 && !address.is_null() => {}
        _ => return Err(invalid()),
    }
    let address = if alignment.is_some() || address_bits.is_some() || placeholder != 0 {
        let mut info = SYSTEM_INFO::default();
        unsafe { GetSystemInfo(&mut info) };
        let granularity = info.dwAllocationGranularity as usize;
        let page_size = info.dwPageSize as usize;
        if alignment.is_some_and(|value| !value.is_power_of_two() || value < granularity) {
            return Err(invalid());
        }
        let highest = match address_bits {
            Some(bits) => Some(1usize.checked_shl(bits).filter(|&end| end >= granularity).ok_or_else(invalid)? - 1),
            None => None,
        };
        let size = if address.is_null() || placeholder == MEM_RESERVE_PLACEHOLDER {
            size.checked_next_multiple_of(page_size).ok_or_else(invalid)?
        } else {
            size
        };
        if address.is_null() {
            if allocation & MEM_RESERVE == 0 {
                return Err(invalid());
            }
            let mut limits = MEM_ADDRESS_REQUIREMENTS {
                Alignment: alignment.unwrap_or_default(),
                HighestEndingAddress: highest.unwrap_or_default() as *mut c_void,
                LowestStartingAddress: std::ptr::null_mut(),
            };
            let mut parameter = MEM_EXTENDED_PARAMETER {
                Anonymous1: MEM_EXTENDED_PARAMETER_0 {
                    _bitfield: MemExtendedParameterAddressRequirements as u64,
                },
                Anonymous2: MEM_EXTENDED_PARAMETER_1 {
                    Pointer: (&mut limits as *mut MEM_ADDRESS_REQUIREMENTS).cast(),
                },
            };
            unsafe {
                VirtualAlloc2(
                    std::ptr::null_mut(),
                    address,
                    size,
                    allocation,
                    protection,
                    &mut parameter,
                    1,
                )
            }
        } else {
            let base = address as usize;
            if alignment.is_some_and(|value| base % value != 0)
                || highest.is_some_and(|max| base.checked_add(size - 1).is_none_or(|last| last > max))
            {
                return Err(invalid());
            }
            if placeholder == 0 {
                unsafe { VirtualAlloc(address, size, allocation, protection) }
            } else {
                if !base.is_multiple_of(page_size) || !size.is_multiple_of(page_size) {
                    return Err(invalid());
                }
                unsafe {
                    VirtualAlloc2(
                        std::ptr::null_mut(),
                        address,
                        size,
                        allocation,
                        protection,
                        std::ptr::null_mut(),
                        0,
                    )
                }
            }
        }
    } else {
        unsafe { VirtualAlloc(address, size, allocation, protection) }
    };
    if address.is_null() {
        return Err(io::Error::last_os_error());
    }
    Ok(address)
}

pub fn query_pages(address: *const c_void) -> io::Result<MEMORY_BASIC_INFORMATION> {
    query_process_pages(unsafe { GetCurrentProcess() }, address)
}

/// Identify a process without replacing the caller's handle or access rights.
pub fn process_is_current(process: HANDLE) -> io::Result<bool> {
    if process == unsafe { GetCurrentProcess() } {
        return Ok(true);
    }
    let pid = unsafe { GetProcessId(process) };
    if pid == 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(pid == unsafe { GetCurrentProcessId() })
}

/// Query a handle that must identify this process.
pub fn query_current_process_pages(process: HANDLE, address: *const c_void) -> io::Result<MEMORY_BASIC_INFORMATION> {
    if !process_is_current(process)? {
        return Err(io::Error::from_raw_os_error(ERROR_NOT_SUPPORTED as i32));
    }
    query_process_pages(process, address)
}

/// Query native region metadata with the access granted to the supplied handle.
pub fn query_process_pages(process: HANDLE, address: *const c_void) -> io::Result<MEMORY_BASIC_INFORMATION> {
    let mut info = MaybeUninit::<MEMORY_BASIC_INFORMATION>::uninit();
    let size = size_of::<MEMORY_BASIC_INFORMATION>();
    match unsafe { VirtualQueryEx(process, address, info.as_mut_ptr(), size) } {
        0 => Err(io::Error::last_os_error()),
        written if written == size => Ok(unsafe { info.assume_init() }),
        _ => Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "truncated Windows memory information",
        )),
    }
}

/// The status returned by Windows after the child process exits.
#[derive(Debug)]
pub struct NativeProcessExit(ExitStatus);

impl NativeProcessExit {
    pub fn code(&self) -> Option<i32> {
        self.0.code()
    }
}

impl fmt::Display for NativeProcessExit {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "Native process exited with {}", self.0)
    }
}

impl std::error::Error for NativeProcessExit {}

pub(crate) fn run_windows_process(
    path: &str,
    source: &path::Path,
    args: &[&str],
    development_cache: Option<&path::Path>,
) -> Result<()> {
    let image = path::absolute(path)?;
    let directory = image
        .parent()
        .context("Executable has no parent directory")?;
    let mut command = Command::new(&image);
    command.args(args).current_dir(directory)
        .env_remove("REVENGE_DEVELOPMENT_CACHE")
        .env_remove("REVENGE_DEVELOPMENT_SOURCE");
    if image != source {
        command.env("REVENGE_DEVELOPMENT_SOURCE", source);
    }
    if let Some(cache) = development_cache {
        command.env("REVENGE_DEVELOPMENT_CACHE", cache);
    }
    let mut child = command
        .spawn()
        .with_context(|| format!("Windows process startup failed for {}", image.display()))?;
    let status = crate::window_icon::wait_with_game_icon(&mut child, source)?;
    if !status.success() {
        return Err(NativeProcessExit(status).into());
    }
    Ok(())
}
