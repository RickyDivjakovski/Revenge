//! Windows development provider for the documented CPU-only XMem contracts.
#![cfg(all(windows, target_arch = "x86_64"))]

use revenge::memory::CpuAllocation;
use std::{
    collections::HashMap,
    ffi::c_void,
    ptr,
    sync::{LazyLock, Mutex, OnceLock},
};
use windows_sys::Win32::Foundation::{
    SetLastError, ERROR_INVALID_ADDRESS, ERROR_INVALID_PARAMETER, ERROR_NOT_ENOUGH_MEMORY,
    ERROR_NOT_SUPPORTED, HANDLE,
};
use windows_sys::Win32::System::LibraryLoader::{GetModuleHandleW, GetProcAddress};
use windows_sys::Win32::System::Memory::{
    VirtualFree, MEM_COMMIT, MEM_FREE, MEM_IMAGE, MEM_RELEASE, MEM_REPLACE_PLACEHOLDER,
    MEM_RESERVE, MEM_RESERVE_PLACEHOLDER,
    PAGE_EXECUTE, PAGE_EXECUTE_READ, PAGE_EXECUTE_READWRITE, PAGE_EXECUTE_WRITECOPY, PAGE_READONLY,
    PAGE_READWRITE, PAGE_WRITECOPY,
};

const XMEM_CPU: u64 = 1;
// The Scarlett SDK combines its 2 MiB selector with the physical-page bit.
const XBOX_MEM_64K_PAGES: u32 = 0x2040_0000;
#[path = "xmem/diagnostics.rs"]
mod diagnostics;
#[path = "xmem/pages.rs"]
mod xmem_pages;
use diagnostics::XMemSnapshot;
const XMEM_CPU_2MB_ALIGN: u64 = XMEM_CPU | 0x40;
const XMEM_ADDRESS_MASK: u64 = 0x7000;
const ALIGN_2MB: usize = 2 * 1024 * 1024;

enum HeapAllocation {
    Ordinary(CpuAllocation),
    LowAddress { base: usize, bytes: usize },
}

impl HeapAllocation {
    fn new(size: usize, alignment: usize, low_address: bool) -> std::io::Result<Self> {
        if !low_address {
            return CpuAllocation::new(size, alignment).map(Self::Ordinary);
        }
        let bytes = size.max(1);
        if bytes >= (1usize << 32) {
            return Err(std::io::Error::from_raw_os_error(ERROR_INVALID_PARAMETER as i32));
        }
        let base = revenge::kernel::allocate_cpu_pages_with_limits(
            ptr::null(),
            bytes,
            MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE,
            (alignment >= 64 * 1024).then_some(alignment),
            Some(32),
        )?;
        Ok(Self::LowAddress { base: base as usize, bytes })
    }

    fn as_ptr(&self) -> *mut c_void {
        match self {
            Self::Ordinary(allocation) => allocation.as_ptr().cast(),
            Self::LowAddress { base, .. } => *base as *mut c_void,
        }
    }

    fn allocated_bytes(&self) -> usize {
        match self {
            Self::Ordinary(allocation) => allocation.allocated_bytes(),
            Self::LowAddress { bytes, .. } => *bytes,
        }
    }
}

impl Drop for HeapAllocation {
    fn drop(&mut self) {
        if let Self::LowAddress { base, .. } = self {
            unsafe { VirtualFree(*base as *mut c_void, 0, MEM_RELEASE) };
        }
    }
}

#[derive(Default)]
struct Heap {
    allocations: HashMap<usize, HeapAllocation>,
    bytes: usize,
    peak_bytes: usize,
    created: usize,
    released: usize,
}
static HEAP: LazyLock<Mutex<Heap>> = LazyLock::new(|| Mutex::new(Heap::default()));
static HOOKS: OnceLock<Result<Option<Hooks>, u32>> = OnceLock::new();

#[derive(Clone, Copy)]
struct Hooks {
    allocate: unsafe extern "system" fn(usize, u64) -> *mut c_void,
    free: unsafe extern "system" fn(*mut c_void, u64),
}

fn allocation_failure(code: u32) -> *mut c_void {
    unsafe { SetLastError(code) };
    ptr::null_mut()
}

fn allocation_hooks() -> Result<Option<Hooks>, u32> {
    *HOOKS.get_or_init(|| {
        let module = unsafe { GetModuleHandleW(ptr::null()) };
        if module.is_null() {
            return Err(ERROR_INVALID_ADDRESS);
        }
        let entry = unsafe { GetProcAddress(module, c"__XMemAllocationHooks__".as_ptr().cast()) };
        let Some(entry) = entry else {
            return Ok(None);
        };
        let address = entry as usize;
        let info = revenge::kernel::query_pages(address as *const c_void)
            .map_err(|_| ERROR_INVALID_ADDRESS)?;
        let offset = address
            .checked_sub(info.BaseAddress as usize)
            .ok_or(ERROR_INVALID_ADDRESS)?;
        let readable = matches!(
            info.Protect,
            PAGE_READONLY
                | PAGE_READWRITE
                | PAGE_WRITECOPY
                | PAGE_EXECUTE_READ
                | PAGE_EXECUTE_READWRITE
                | PAGE_EXECUTE_WRITECOPY
        );
        if info.State != MEM_COMMIT
            || info.Type != MEM_IMAGE
            || !readable
            || info.RegionSize.saturating_sub(offset) < std::mem::size_of::<[usize; 2]>()
        {
            return Err(ERROR_INVALID_ADDRESS);
        }
        let [allocate, free] = unsafe { ptr::read_unaligned(address as *const [usize; 2]) };
        for function in [allocate, free] {
            let info = revenge::kernel::query_pages(function as *const c_void)
                .map_err(|_| ERROR_INVALID_ADDRESS)?;
            if info.State != MEM_COMMIT
                || info.Type != MEM_IMAGE
                || !matches!(
                    info.Protect,
                    PAGE_EXECUTE
                        | PAGE_EXECUTE_READ
                        | PAGE_EXECUTE_READWRITE
                        | PAGE_EXECUTE_WRITECOPY
                )
            {
                return Err(ERROR_INVALID_ADDRESS);
            }
        }
        Ok(Some(Hooks {
            allocate: unsafe {
                std::mem::transmute::<usize, unsafe extern "system" fn(usize, u64) -> *mut c_void>(
                    allocate,
                )
            },
            free: unsafe {
                std::mem::transmute::<usize, unsafe extern "system" fn(*mut c_void, u64)>(free)
            },
        }))
    })
}

#[no_mangle]
pub extern "system" fn XMemAlloc(size: usize, attributes: u64) -> *mut c_void {
    match allocation_hooks() {
        Ok(Some(hooks)) => unsafe { (hooks.allocate)(size, attributes) },
        Ok(None) => XMemAllocDefault(size, attributes),
        Err(error) => allocation_failure(error),
    }
}

#[no_mangle]
pub extern "system" fn XMemFree(address: *mut c_void, attributes: u64) {
    match allocation_hooks() {
        Ok(Some(hooks)) => unsafe { (hooks.free)(address, attributes) },
        Ok(None) => XMemFreeDefault(address, attributes),
        Err(error) => unsafe { SetLastError(error) },
    }
}

#[no_mangle]
pub extern "system" fn XMemAllocDefault(size: usize, attributes: u64) -> *mut c_void {
    // Object type and allocator ID are labels. The remaining bits select
    // policies that affect the returned storage and must be validated.
    const ADDRESS_32_BIT: u64 = 1 << 33;
    const PAGE_AND_MEMORY_POLICIES: u64 = (3 << 14) | (0xf << 29) | (!0 << 34);
    if attributes & PAGE_AND_MEMORY_POLICIES != 0 {
        return allocation_failure(ERROR_NOT_SUPPORTED);
    }
    let alignment = match (attributes >> 24) & 0x1f {
        0 => 16,
        code @ 2..=19 => 16.max(1 << code),
        _ => return allocation_failure(ERROR_INVALID_PARAMETER),
    };
    let allocation = match HeapAllocation::new(size, alignment, attributes & ADDRESS_32_BIT != 0) {
        Ok(allocation) => allocation,
        Err(error) => {
            let code = error.raw_os_error().map(|error| error as u32).unwrap_or_else(|| {
                if error.kind() == std::io::ErrorKind::InvalidInput {
                    ERROR_INVALID_PARAMETER
                } else {
                    ERROR_NOT_ENOUGH_MEMORY
                }
            });
            return allocation_failure(code);
        }
    };
    let address = allocation.as_ptr();
    let mut heap = HEAP.lock().unwrap_or_else(|e| e.into_inner());
    if heap.allocations.try_reserve(1).is_err() {
        return allocation_failure(ERROR_NOT_ENOUGH_MEMORY);
    }
    heap.bytes += allocation.allocated_bytes();
    heap.peak_bytes = heap.peak_bytes.max(heap.bytes);
    heap.created += 1;
    heap.allocations.insert(address as usize, allocation);
    address
}

#[no_mangle]
pub extern "system" fn XMemFreeDefault(address: *mut c_void, _attributes: u64) {
    if address.is_null() {
        return;
    }
    let mut heap = HEAP.lock().unwrap_or_else(|e| e.into_inner());
    if let Some(allocation) = heap.allocations.remove(&(address as usize)) {
        heap.bytes -= allocation.allocated_bytes();
        heap.released += 1;
        drop(allocation);
    } else {
        unsafe { SetLastError(ERROR_INVALID_ADDRESS) };
    }
}

/// Snapshot process-local XMem provider memory. Title hooks and unrelated
/// Windows virtual allocations are outside the heap ledger.
///
/// # Safety
/// `out`, if non-null, must be writable for a complete aligned snapshot.
#[no_mangle]
pub unsafe extern "system" fn RevengeGetXMemSnapshot(out: *mut XMemSnapshot) -> i32 {
    if out.is_null() || !out.is_aligned() {
        unsafe { SetLastError(ERROR_INVALID_PARAMETER) };
        return 0;
    }
    let mut result = {
        let heap = HEAP.lock().unwrap_or_else(|e| e.into_inner());
        XMemSnapshot {
            heap_bytes: heap.bytes,
            heap_peak_bytes: heap.peak_bytes,
            heap_allocations: heap.allocations.len(),
            heap_created: heap.created,
            heap_released: heap.released,
            ..XMemSnapshot::default()
        }
    };
    xmem_pages::snapshot(&mut result);
    unsafe { out.write(result) };
    1
}

#[no_mangle]
pub extern "system" fn XMemVirtualAlloc(
    address: *mut c_void,
    size: usize,
    allocation: u32,
    flags: u64,
    protection: u32,
) -> *mut c_void {
    let address_selector = ((flags & XMEM_ADDRESS_MASK) >> 12) as u32;
    let address_bits = (address_selector != 0).then_some(47 - address_selector);
    let policy = flags & !XMEM_ADDRESS_MASK;
    const CPU_MAPPABLE: u64 = xmem_pages::XMEM_CPU_MAPPABLE;
    const CPU_MAPPABLE_ALIGNED: u64 = CPU_MAPPABLE | 0x40;
    if matches!(policy, CPU_MAPPABLE | CPU_MAPPABLE_ALIGNED) {
        use windows_sys::Win32::System::Memory::PAGE_NOACCESS;
        if !matches!(protection, PAGE_NOACCESS | PAGE_READWRITE)
            || (allocation != MEM_RESERVE && allocation != (MEM_RESERVE | XBOX_MEM_64K_PAGES))
        {
            return allocation_failure(ERROR_NOT_SUPPORTED);
        }
        let alignment = (policy == CPU_MAPPABLE_ALIGNED).then_some(ALIGN_2MB);
        return xmem_pages::reserve(address, size, alignment, address_bits, flags).unwrap_or_else(allocation_failure);
    }
    let alignment = match policy {
        XMEM_CPU if allocation & MEM_RESERVE_PLACEHOLDER == 0 => None,
        XMEM_CPU | XMEM_CPU_2MB_ALIGN => Some(ALIGN_2MB),
        _ => return allocation_failure(ERROR_NOT_SUPPORTED),
    };
    let result = if allocation & MEM_REPLACE_PLACEHOLDER != 0 {
        xmem_pages::replace_cpu_placeholder(address, size, allocation, protection, alignment, address_bits)
    } else {
        revenge::kernel::allocate_cpu_pages_with_limits(address, size, allocation, protection, alignment, address_bits)
    };
    match result {
        Ok(address) => address,
        Err(error) => allocation_failure(
            error
                .raw_os_error()
                .unwrap_or(ERROR_INVALID_PARAMETER as i32) as u32,
        ),
    }
}

#[repr(C)]
#[derive(Default)]
pub struct CpuVirtualInformation {
    base: *mut c_void,
    allocation_base: *mut c_void,
    allocation_protection: u32,
    region_size: usize,
    state: u32,
    protection: u32,
    kind: u32,
    flags: u64,
    tag: u32,
    tag_text: [u8; 4],
}

/// # Safety
/// `out` must be a writable, aligned pointer to a complete result structure.
#[no_mangle]
pub unsafe extern "system" fn XMemVirtualQuery(
    process: HANDLE,
    address: *const c_void,
    out: *mut CpuVirtualInformation,
) -> i32 {
    if out.is_null() || !out.is_aligned() {
        unsafe { SetLastError(ERROR_INVALID_PARAMETER) };
        return 0;
    }
    let (info, flags) = match xmem_pages::query_region(process, address) {
        Ok(info) => info,
        Err(error) => {
            unsafe {
                SetLastError(error.raw_os_error().unwrap_or(ERROR_INVALID_ADDRESS as i32) as u32)
            };
            return 0;
        }
    };
    let mut region = CpuVirtualInformation {
        base: info.BaseAddress,
        region_size: info.RegionSize,
        state: info.State,
        ..Default::default()
    };
    if info.State != MEM_FREE {
        region.allocation_base = info.AllocationBase;
        region.allocation_protection = info.AllocationProtect;
        region.kind = info.Type;
        // Win32 defines the current protection only for committed pages.
        if info.State == MEM_COMMIT {
            region.protection = info.Protect;
        }
        region.flags = flags;
    }
    unsafe { out.write(region) };
    1
}
