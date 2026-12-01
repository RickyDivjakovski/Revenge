//! Shared Windows root-signature operations for the development runtime.
#![cfg(all(windows, target_arch = "x86_64"))]

use std::{ffi::c_void, ptr, sync::OnceLock};
use windows_sys::core::GUID;
use windows_sys::Win32::Foundation::{GetLastError, HMODULE};
use windows_sys::Win32::System::LibraryLoader::{
    GetProcAddress, LoadLibraryExW, LOAD_LIBRARY_SEARCH_SYSTEM32,
};

type Serialize =
    unsafe extern "system" fn(*const c_void, *mut *mut c_void, *mut *mut c_void) -> i32;
type Deserialize =
    unsafe extern "system" fn(*const c_void, usize, *const GUID, *mut *mut c_void) -> i32;

struct Functions {
    serialize: Serialize,
    deserialize: Deserialize,
}

#[repr(C)]
struct VersionedDescriptor {
    version: u32,
    desc: RootDescriptor,
}

#[repr(C)]
struct RootDescriptor {
    parameter_count: u32,
    parameters: *const c_void,
    sampler_count: u32,
    samplers: *const c_void,
    flags: u32,
}

const E_INVALIDARG: i32 = 0x80070057_u32 as i32;
const PORTABLE_FLAGS: u32 = 0x0fff;

static FUNCTIONS: OnceLock<Result<Functions, i32>> = OnceLock::new();

fn host_functions() -> Result<&'static Functions, i32> {
    FUNCTIONS
        .get_or_init(|| {
            let name: Vec<u16> = "d3d12.dll\0".encode_utf16().collect();
            // Keep the system module loaded as long as returned COM interfaces
            // can hold vtables owned by it.
            let module = unsafe {
                LoadLibraryExW(name.as_ptr(), ptr::null_mut(), LOAD_LIBRARY_SEARCH_SYSTEM32)
            };
            if module.is_null() {
                return Err(last_hresult());
            }
            let serialize = symbol(module, c"D3D12SerializeVersionedRootSignature")?;
            let deserialize = symbol(module, c"D3D12CreateRootSignatureDeserializer")?;
            Ok(Functions {
                serialize: unsafe {
                    std::mem::transmute::<unsafe extern "system" fn() -> isize, Serialize>(
                        serialize,
                    )
                },
                deserialize: unsafe {
                    std::mem::transmute::<unsafe extern "system" fn() -> isize, Deserialize>(
                        deserialize,
                    )
                },
            })
        })
        .as_ref()
        .map_err(|error| *error)
}

fn symbol(
    module: HMODULE,
    name: &std::ffi::CStr,
) -> Result<unsafe extern "system" fn() -> isize, i32> {
    unsafe { GetProcAddress(module, name.as_ptr().cast()) }.ok_or_else(last_hresult)
}

fn last_hresult() -> i32 {
    let error = unsafe { GetLastError() };
    if error == 0 {
        0x80004005_u32 as i32
    } else {
        (0x80070000 | (error & 0xffff)) as i32
    }
}

/// # Safety
/// Arguments must satisfy the Windows D3D12 root-signature ABI.
#[no_mangle]
pub unsafe extern "system" fn D3D12SerializeVersionedRootSignature(
    desc: *const c_void,
    blob: *mut *mut c_void,
    error: *mut *mut c_void,
) -> i32 {
    unsafe { RevengeSerializePortableRootSignature(desc, blob, error) }
}

/// # Safety
/// Arguments must satisfy the Windows D3D12 root-signature ABI.
#[no_mangle]
pub unsafe extern "system" fn RevengeSerializePortableRootSignature(
    desc: *const c_void,
    blob: *mut *mut c_void,
    error: *mut *mut c_void,
) -> i32 {
    if desc.is_null() || blob.is_null() {
        return E_INVALIDARG;
    }
    let desc = desc.cast::<VersionedDescriptor>();
    // D3D12 can serialize flags that it cannot act on. Gate the verified
    // desktop descriptor versions and flags before forwarding this ABI.
    let version = unsafe { (*desc).version };
    if !matches!(version, 1 | 2) || unsafe { (*desc).desc.flags } & !PORTABLE_FLAGS != 0 {
        unsafe {
            blob.write(ptr::null_mut());
            if !error.is_null() {
                error.write(ptr::null_mut());
            }
        }
        return E_INVALIDARG;
    }
    match host_functions() {
        Ok(functions) => unsafe { (functions.serialize)(desc.cast(), blob, error) },
        Err(status) => status,
    }
}

/// # Safety
/// Arguments must satisfy the Windows D3D12 root-signature ABI.
#[no_mangle]
pub unsafe extern "system" fn D3D12CreateRootSignatureDeserializer(
    source: *const c_void,
    bytes: usize,
    iid: *const GUID,
    out: *mut *mut c_void,
) -> i32 {
    unsafe { RevengeDeserializePortableRootSignature(source, bytes, iid, out) }
}

/// # Safety
/// Arguments must satisfy the Windows D3D12 root-signature ABI.
#[no_mangle]
pub unsafe extern "system" fn RevengeDeserializePortableRootSignature(
    source: *const c_void,
    bytes: usize,
    iid: *const GUID,
    out: *mut *mut c_void,
) -> i32 {
    match host_functions() {
        Ok(functions) => unsafe { (functions.deserialize)(source, bytes, iid, out) },
        Err(status) => status,
    }
}
