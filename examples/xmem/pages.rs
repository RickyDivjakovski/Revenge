//! Shared 64 KiB CPU backing for the Windows development providers.

use std::{
    collections::{HashMap, HashSet},
    ffi::c_void,
    os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle},
    ptr, slice,
    sync::{Arc, LazyLock, RwLock, RwLockReadGuard, RwLockWriteGuard},
};
use windows_sys::Win32::{
    Foundation::{
        GetLastError, SetLastError, ERROR_BUSY, ERROR_INVALID_ADDRESS, ERROR_INVALID_PARAMETER,
        ERROR_NOT_ENOUGH_MEMORY, ERROR_NOT_SUPPORTED, HANDLE, INVALID_HANDLE_VALUE,
    },
    System::{
        Memory::{
            CreateFileMappingW, MapViewOfFile, MapViewOfFile3, UnmapViewOfFile, UnmapViewOfFile2,
            VirtualFree, FILE_MAP_WRITE, MEMORY_BASIC_INFORMATION, MEMORY_MAPPED_VIEW_ADDRESS, MEM_PRIVATE,
            MEM_PRESERVE_PLACEHOLDER, MEM_RELEASE, MEM_REPLACE_PLACEHOLDER, MEM_RESERVE,
            MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, PAGE_READWRITE,
        },
        Threading::GetCurrentProcess,
    },
};

const PAGE: usize = 64 * 1024;
const XMEM_64K_PAGES: u64 = 0x2040_0000;
pub const XMEM_CPU_MAPPABLE: u64 = 0x21;

struct Page {
    section: Arc<OwnedHandle>,
    offset: u64,
    aliases: usize,
    storage_pins: usize,
}

struct AliasSlot {
    page: Option<usize>,
    flags: u64,
}

#[derive(Default)]
struct State {
    next_id: usize,
    peak_pages: usize,
    pages: HashMap<usize, Page>,
    slots: HashMap<usize, AliasSlot>,
    reservations: HashMap<usize, usize>,
}

static STATE: LazyLock<RwLock<State>> = LazyLock::new(|| RwLock::new(State::default()));

fn state() -> RwLockWriteGuard<'static, State> {
    STATE.write().unwrap_or_else(|error| error.into_inner())
}

fn read_state() -> RwLockReadGuard<'static, State> {
    STATE.read().unwrap_or_else(|error| error.into_inner())
}

pub fn snapshot(result: &mut super::diagnostics::XMemSnapshot) {
    let state = read_state();
    result.backing_pages = state.pages.len();
    result.peak_backing_pages = state.peak_pages;
    result.reserved_alias_slots = state.slots.len();
    result.mapped_alias_slots = state.pages.values().map(|page| page.aliases).sum();
}

fn last_error() -> u32 {
    unsafe { GetLastError() }
}

fn report(result: Result<(), u32>) -> i32 {
    match result {
        Ok(()) => 1,
        Err(code) => {
            unsafe { SetLastError(code) };
            0
        }
    }
}

pub fn reserve(
    address: *mut c_void,
    size: usize,
    alignment: Option<usize>,
    address_bits: Option<u32>,
    flags: u64,
) -> Result<*mut c_void, u32> {
    if size == 0 {
        return Err(ERROR_INVALID_PARAMETER);
    }
    let requested = address as usize;
    let start = requested & !(PAGE - 1);
    if requested != 0 && start == 0 {
        return Err(ERROR_INVALID_ADDRESS);
    }
    let size = (requested - start)
        .checked_add(size)
        .and_then(|bytes| bytes.checked_add(PAGE - 1))
        .map(|bytes| bytes & !(PAGE - 1))
        .ok_or(ERROR_INVALID_PARAMETER)?;
    start.checked_add(size).ok_or(ERROR_INVALID_PARAMETER)?;
    let count = size / PAGE;
    let mut state = state();
    state
        .slots
        .try_reserve(count)
        .map_err(|_| ERROR_NOT_ENOUGH_MEMORY)?;
    state
        .reservations
        .try_reserve(1)
        .map_err(|_| ERROR_NOT_ENOUGH_MEMORY)?;
    let base = revenge::kernel::allocate_cpu_pages_with_limits(
        start as *const c_void,
        size,
        MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
        PAGE_NOACCESS,
        alignment,
        address_bits,
    )
    .map_err(|error| error.raw_os_error().unwrap_or(ERROR_INVALID_PARAMETER as i32) as u32)?
        as usize;
    for index in 0..count - 1 {
        let address = base + index * PAGE;
        if unsafe { VirtualFree(address as _, PAGE, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) } == 0 {
            let failure = last_error();
            for prior in 0..=index {
                unsafe { VirtualFree((base + prior * PAGE) as _, 0, MEM_RELEASE) };
            }
            return Err(failure);
        }
    }
    state.reservations.insert(base, count);
    for index in 0..count {
        state.slots.insert(base + index * PAGE, AliasSlot { page: None, flags });
    }
    Ok(base as _)
}

pub fn query_region(process: HANDLE, address: *const c_void) -> std::io::Result<(MEMORY_BASIC_INFORMATION, u64)> {
    if !revenge::kernel::process_is_current(process)? {
        return revenge::kernel::query_process_pages(process, address).map(|info| (info, 0));
    }
    // The native mapping and its XMem ownership must describe the same point in time.
    let state = read_state();
    let info = revenge::kernel::query_process_pages(process, address)?;
    let flags = state.slots.get(&((address as usize) & !(PAGE - 1))).map_or(
        if info.Type == MEM_PRIVATE { super::XMEM_CPU } else { 0 },
        |slot| slot.flags,
    );
    Ok((info, flags))
}

pub(super) fn replace_cpu_placeholder(
    address: *const c_void,
    size: usize,
    allocation: u32,
    protection: u32,
    alignment: Option<usize>,
    address_bits: Option<u32>,
) -> std::io::Result<*mut c_void> {
    let start = address as usize;
    let end = start
        .checked_add(size)
        .ok_or_else(|| std::io::Error::from_raw_os_error(ERROR_INVALID_PARAMETER as i32))?;
    // Keep the managed placeholder arena stable through the Windows call.
    let state = read_state();
    if state.reservations.iter().any(|(&base, &count)| {
        start < base + count * PAGE && base < end
    }) {
        return Err(std::io::Error::from_raw_os_error(ERROR_INVALID_ADDRESS as i32));
    }
    revenge::kernel::allocate_cpu_pages_with_limits(
        address, size, allocation, protection, alignment, address_bits,
    )
}

#[no_mangle]
pub extern "system" fn RevengeReleasePageReservation(base: *mut c_void) -> i32 {
    report((|| {
        let mut state = state();
        let base = base as usize;
        let count = *state.reservations.get(&base).ok_or(ERROR_INVALID_ADDRESS)?;
        if (0..count).any(|i| {
            state
                .slots
                .get(&(base + i * PAGE))
                .is_some_and(|slot| slot.page.is_some())
        }) {
            return Err(ERROR_BUSY);
        }
        for index in 0..count {
            let address = base + index * PAGE;
            if state.slots.contains_key(&address) {
                if unsafe { VirtualFree(address as _, 0, MEM_RELEASE) } == 0 {
                    return Err(last_error());
                }
                state.slots.remove(&address);
            }
        }
        state.reservations.remove(&base);
        Ok(())
    })())
}

#[no_mangle]
pub unsafe extern "system" fn XMemAllocatePhysicalPages(
    flags: u64,
    count: *mut usize,
    out: *mut usize,
) -> i32 {
    report((|| {
        if !matches!(flags, 0 | XMEM_64K_PAGES) {
            return Err(ERROR_NOT_SUPPORTED);
        }
        if count.is_null() || out.is_null() || !count.is_aligned() || !out.is_aligned() {
            return Err(ERROR_INVALID_PARAMETER);
        }
        let count = unsafe { *count };
        let size = count
            .checked_mul(PAGE)
            .filter(|&size| size > 0)
            .ok_or(ERROR_INVALID_PARAMETER)? as u64;
        let mut state = state();
        let end = state
            .next_id
            .checked_add(count)
            .ok_or(ERROR_NOT_ENOUGH_MEMORY)?;
        state
            .pages
            .try_reserve(count)
            .map_err(|_| ERROR_NOT_ENOUGH_MEMORY)?;
        let handle = unsafe {
            CreateFileMappingW(
                INVALID_HANDLE_VALUE,
                ptr::null(),
                PAGE_READWRITE,
                (size >> 32) as u32,
                size as u32,
                ptr::null(),
            )
        };
        if handle.is_null() {
            return Err(last_error());
        }
        let section = Arc::new(unsafe { OwnedHandle::from_raw_handle(handle) });
        for index in 0..count {
            let id = state.next_id + index + 1;
            state.pages.insert(
                id,
                Page {
                    section: section.clone(),
                    offset: (index * PAGE) as u64,
                    aliases: 0,
                    storage_pins: 0,
                },
            );
            unsafe { out.add(index).write(id) };
        }
        state.next_id = end;
        state.peak_pages = state.peak_pages.max(state.pages.len());
        Ok(())
    })())
}

unsafe fn array<'a>(data: *const usize, count: usize) -> Result<&'a [usize], u32> {
    if !data.is_null()
        && data.is_aligned()
        && count > 0
        && count <= isize::MAX as usize / size_of::<usize>()
    {
        Ok(unsafe { slice::from_raw_parts(data, count) })
    } else {
        Err(ERROR_INVALID_PARAMETER)
    }
}

#[no_mangle]
pub unsafe extern "system" fn XMemFreePhysicalPages(count: usize, ids: *const usize) -> i32 {
    report((|| {
        let ids = unsafe { array(ids, count) }?;
        let mut unique = HashSet::new();
        unique
            .try_reserve(ids.len())
            .map_err(|_| ERROR_NOT_ENOUGH_MEMORY)?;
        let mut state = state();
        for &id in ids {
            if !unique.insert(id) {
                return Err(ERROR_INVALID_PARAMETER);
            }
            let page = state.pages.get(&id).ok_or(ERROR_INVALID_ADDRESS)?;
            if page.aliases != 0 || page.storage_pins != 0 {
                return Err(ERROR_BUSY);
            }
        }
        for id in ids {
            state.pages.remove(id);
        }
        Ok(())
    })())
}

/// Holds the process-local page IDs for one asynchronous storage request.
#[no_mangle]
pub unsafe extern "system" fn RevengeRetainPhysicalPages(ids: *const usize, count: usize) -> *mut c_void {
    let retain = || {
        let ids = unsafe { array(ids, count) }?;
        let mut retained = Vec::new();
        retained.try_reserve_exact(ids.len()).map_err(|_| ERROR_NOT_ENOUGH_MEMORY)?;
        retained.extend_from_slice(ids);
        let mut state = state();
        for id in &retained {
            let page = state.pages.get(id).ok_or(ERROR_INVALID_ADDRESS)?;
            // A page can appear more than once in a scatter request.
            if page.storage_pins > usize::MAX - retained.len() {
                return Err(ERROR_NOT_ENOUGH_MEMORY);
            }
        }
        let token = Box::new(retained);
        for id in token.iter() {
            state.pages.get_mut(id).unwrap().storage_pins += 1;
        }
        Ok(Box::into_raw(token).cast::<c_void>())
    };
    match retain() {
        Ok(token) => token,
        Err(error) => {
            unsafe { SetLastError(error) };
            ptr::null_mut()
        }
    }
}

/// Releases a token returned by `RevengeRetainPhysicalPages` exactly once.
#[no_mangle]
pub unsafe extern "system" fn RevengeReleasePhysicalPages(token: *mut c_void) {
    if token.is_null() {
        return;
    }
    let ids = unsafe { Box::from_raw(token.cast::<Vec<usize>>()) };
    let mut state = state();
    for id in ids.iter() {
        state.pages.get_mut(id).unwrap().storage_pins -= 1;
    }
}

fn map(state: &mut State, address: usize, id: usize) -> Result<(), u32> {
    let page = state.pages.get_mut(&id).ok_or(ERROR_INVALID_ADDRESS)?;
    let view = unsafe {
        MapViewOfFile3(
            page.section.as_raw_handle(),
            GetCurrentProcess(),
            address as _,
            page.offset,
            PAGE,
            MEM_REPLACE_PLACEHOLDER,
            PAGE_READWRITE,
            ptr::null_mut(),
            0,
        )
    };
    if view.Value.is_null() {
        return Err(last_error());
    }
    page.aliases += 1;
    state.slots.get_mut(&address).unwrap().page = Some(id);
    Ok(())
}

fn unmap(state: &mut State, address: usize, id: usize) -> Result<(), u32> {
    let view = MEMORY_MAPPED_VIEW_ADDRESS {
        Value: address as _,
    };
    if unsafe { UnmapViewOfFile2(GetCurrentProcess(), view, MEM_PRESERVE_PLACEHOLDER) } == 0 {
        return Err(last_error());
    }
    state.pages.get_mut(&id).unwrap().aliases -= 1;
    state.slots.get_mut(&address).unwrap().page = None;
    Ok(())
}

unsafe fn change(
    addresses: impl Iterator<Item = usize> + Clone,
    count: usize,
    pages: *const usize,
    scatter: bool,
) -> Result<(), u32> {
    let ids = if pages.is_null() {
        None
    } else {
        Some(unsafe { array(pages, count) }?)
    };
    let desired_at = |index: usize| ids.map(|ids| ids[index]).filter(|&id| !scatter || id != 0);
    let mut state = state();
    let mut unique = HashSet::new();
    unique
        .try_reserve(count)
        .map_err(|_| ERROR_NOT_ENOUGH_MEMORY)?;
    let mut previous = Vec::new();
    previous
        .try_reserve(count)
        .map_err(|_| ERROR_NOT_ENOUGH_MEMORY)?;
    for (index, address) in addresses.clone().enumerate() {
        if !unique.insert(address) {
            return Err(ERROR_INVALID_PARAMETER);
        }
        let old = state.slots.get(&address).ok_or(ERROR_INVALID_ADDRESS)?.page;
        if desired_at(index).is_some_and(|id| !state.pages.contains_key(&id)) {
            return Err(ERROR_INVALID_ADDRESS);
        }
        previous.push(old);
    }
    for (index, address) in addresses.clone().enumerate() {
        let desired = desired_at(index);
        if previous[index] == desired {
            continue;
        }
        let result = (|| {
            if let Some(id) = previous[index] {
                unmap(&mut state, address, id)?;
            }
            if let Some(id) = desired {
                map(&mut state, address, id)?;
            }
            Ok(())
        })();
        if let Err(error) = result {
            for (prior, address) in addresses.take(index + 1).enumerate() {
                let current = state.slots[&address].page;
                if current == previous[prior] {
                    continue;
                }
                if let Some(id) = current {
                    if unmap(&mut state, address, id).is_err() {
                        continue;
                    }
                }
                if let Some(id) = previous[prior] {
                    let _ = map(&mut state, address, id);
                }
            }
            return Err(error);
        }
    }
    Ok(())
}

#[no_mangle]
pub unsafe extern "system" fn XMemMapPhysicalPages(
    base: *mut c_void,
    count: usize,
    ids: *const usize,
) -> *mut c_void {
    let address = base as usize;
    if address == 0
        || count == 0
        || count
            .checked_mul(PAGE)
            .and_then(|n| address.checked_add(n))
            .is_none()
    {
        unsafe { SetLastError(ERROR_INVALID_PARAMETER) };
        return ptr::null_mut();
    }
    if report(unsafe { change((0..count).map(|index| address + index * PAGE), count, ids, false) }) != 0 {
        base
    } else {
        ptr::null_mut()
    }
}

#[no_mangle]
pub unsafe extern "system" fn XMemMapPhysicalPagesScatter(
    addresses: *const usize,
    count: usize,
    ids: *const usize,
) -> i32 {
    report(unsafe {
        array(addresses, count).and_then(|slots| change(slots.iter().copied(), count, ids, true))
    })
}

struct View(MEMORY_MAPPED_VIEW_ADDRESS);
impl Drop for View {
    fn drop(&mut self) {
        unsafe { UnmapViewOfFile(self.0) };
    }
}

// Page IDs are validated together while taking views of their backing sections.
#[no_mangle]
pub unsafe extern "system" fn RevengeCopyPhysicalPages(
    ids: *const usize,
    count: usize,
    offset: usize,
    buffer: *mut u8,
    bytes: usize,
    write_to_pages: i32,
) -> i32 {
    report((|| {
        if buffer.is_null()
            || offset >= PAGE
            || bytes == 0
            || bytes > isize::MAX as usize
            || offset.checked_add(bytes).map(|n| n.div_ceil(PAGE)) != Some(count)
        {
            return Err(ERROR_INVALID_PARAMETER);
        }
        let ids = unsafe { array(ids, count) }?;
        // Copies may overlap in physical backing even when their CPU views differ.
        let state = state();
        let mut views = Vec::new();
        views
            .try_reserve(count)
            .map_err(|_| ERROR_NOT_ENOUGH_MEMORY)?;
        for id in ids {
            let page = state.pages.get(id).ok_or(ERROR_INVALID_ADDRESS)?;
            let view = unsafe {
                MapViewOfFile(
                    page.section.as_raw_handle(),
                    FILE_MAP_WRITE,
                    (page.offset >> 32) as u32,
                    page.offset as u32,
                    PAGE,
                )
            };
            if view.Value.is_null() {
                return Err(last_error());
            }
            views.push(View(view));
        }
        let mut copied = 0;
        for (index, view) in views.iter().enumerate() {
            let within = if index == 0 { offset } else { 0 };
            let length = (PAGE - within).min(bytes - copied);
            let page = unsafe { view.0.Value.cast::<u8>().add(within) };
            let buffer = unsafe { buffer.add(copied) };
            unsafe {
                if write_to_pages != 0 {
                    ptr::copy_nonoverlapping(buffer, page, length);
                } else {
                    ptr::copy_nonoverlapping(page, buffer, length);
                }
            }
            copied += length;
        }
        Ok(())
    })())
}
