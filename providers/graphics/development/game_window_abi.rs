#![cfg(all(windows, target_arch = "x86_64"))]

use revenge::game_window::{self, GameWindow};
use std::{
    ffi::{CStr, OsString},
    os::windows::ffi::OsStringExt,
    path::PathBuf,
    ptr,
};
use windows::{
    core::PCWSTR,
    Win32::Foundation::{E_ABORT, E_FAIL, E_POINTER, S_FALSE, S_OK},
};
use windows_sys::Win32::Foundation::HWND;

/// # Safety
/// `path` is a NUL-terminated UTF-16 path. Both output pointers must be writable.
#[no_mangle]
pub unsafe extern "system" fn revenge_game_window_open(
    path: *const u16,
    width: i32,
    height: i32,
    visible: i32,
    window: *mut *mut GameWindow,
    hwnd: *mut HWND,
) -> i32 {
    if path.is_null() || window.is_null() || hwnd.is_null() {
        return E_POINTER.0;
    }
    *window = ptr::null_mut();
    *hwnd = ptr::null_mut();
    let executable = PathBuf::from(OsString::from_wide(PCWSTR(path).as_wide()));
    match GameWindow::open(&executable, width, height, visible != 0) {
        Ok(state) => {
            *hwnd = state.hwnd();
            *window = Box::into_raw(Box::new(state));
            S_OK.0
        }
        Err(error) => {
            eprintln!("Game window initialization failed: {error:#}");
            E_FAIL.0
        }
    }
}

/// # Safety
/// `window` is null or is an unreleased result of `revenge_game_window_open`.
#[no_mangle]
pub unsafe extern "system" fn revenge_game_window_close(window: *mut GameWindow) {
    if !window.is_null() {
        drop(Box::from_raw(window));
    }
}

/// # Safety
/// `window` is null or still owned by the caller.
#[no_mangle]
pub unsafe extern "system" fn revenge_game_window_splash_ms(window: *const GameWindow) -> u64 {
    window.as_ref().map_or(0, GameWindow::startup_elapsed_ms)
}

/// # Safety
/// `window` is null or still owned by the caller.
#[no_mangle]
pub unsafe extern "system" fn revenge_game_window_closing(window: *const GameWindow) -> i32 {
    i32::from(window.as_ref().is_none_or(GameWindow::closing))
}

/// # Safety
/// `window` is owned by the caller and both extent pointers are writable.
#[no_mangle]
pub unsafe extern "system" fn revenge_game_window_extent(
    window: *const GameWindow,
    width: *mut i32,
    height: *mut i32,
) -> i32 {
    if window.is_null() || width.is_null() || height.is_null() {
        return E_POINTER.0;
    }
    match (*window).wait_for_client_extent() {
        Ok(Some((w, h))) => {
            *width = w;
            *height = h;
            S_OK.0
        }
        Ok(None) => E_ABORT.0,
        Err(error) => {
            eprintln!("Native game window size is unavailable: {error:#}");
            E_FAIL.0
        }
    }
}

/// # Safety
/// `window` is owned by the caller and its swap chain has already been released.
/// `message` is NUL-terminated UTF-8. A visible window remains until dismissed.
#[no_mangle]
pub unsafe extern "system" fn revenge_game_window_startup_error(
    window: *const GameWindow,
    message: *const std::ffi::c_char,
    wait: i32,
) {
    if let Some(window) = window.as_ref().filter(|_| !message.is_null()) {
        window.show_error(&CStr::from_ptr(message).to_string_lossy());
        if wait != 0 {
            if let Err(error) = window.wait_for_close() {
                eprintln!("Waiting for game window dismissal failed: {error:#}");
            }
        }
    }
}

/// The same-process owner of the HWND keeps the window alive across this call.
#[no_mangle]
pub extern "system" fn revenge_game_window_prepare(hwnd: HWND) -> i32 {
    match game_window::prepare_surface(hwnd) {
        Ok(true) => S_OK.0,
        Ok(false) => S_FALSE.0,
        Err(error) => {
            eprintln!("Game window presentation handoff failed: {error:#}");
            E_FAIL.0
        }
    }
}
