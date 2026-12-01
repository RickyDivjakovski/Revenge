//! Native window ownership shared by startup and eligible hosted renderers.

use crate::window_icon::{Bitmap, GdiPlus, WindowIcons};
use anyhow::{ensure, Context, Result};
use std::{
    cell::{Cell, RefCell},
    io,
    mem::size_of,
    os::windows::{
        ffi::OsStrExt,
        io::{AsRawHandle, FromRawHandle, OwnedHandle},
    },
    path::{Path, PathBuf},
    ptr,
    sync::{
        atomic::{AtomicBool, AtomicU64, Ordering},
        mpsc, Arc, Mutex,
    },
    thread::{self, JoinHandle},
};
use windows::core::w;
use windows_sys::Win32::{
    Foundation::{HANDLE, HWND, LPARAM, LRESULT, RECT, WAIT_OBJECT_0, WPARAM},
    Graphics::{
        Dwm::DwmFlush,
        Gdi::{
            BeginPaint, DrawTextW, EndPaint, FillRect, GdiFlush, GetMonitorInfoW, GetStockObject,
            InvalidateRect, MonitorFromWindow, SelectObject, SetBkMode, SetTextColor, UpdateWindow,
            BLACK_BRUSH, DEFAULT_GUI_FONT, DT_NOPREFIX, DT_WORDBREAK, MONITORINFO,
            MONITOR_DEFAULTTONEAREST, PAINTSTRUCT, TRANSPARENT,
        },
    },
    System::{
        LibraryLoader::GetModuleHandleW,
        SystemInformation::GetTickCount64,
        Threading::{
            CreateEventW, GetCurrentProcessId, GetCurrentThreadId, ResetEvent, SetEvent,
            WaitForSingleObject, INFINITE,
        },
    },
    UI::{HiDpi::*, WindowsAndMessaging::*},
};

const STARTUP_MS: u32 = 3000;
const SPLASH_TIMER: usize = 1;
const UPDATE_ERROR: u32 = WM_APP + 100;
const REQUEST_SURFACE: u32 = WM_APP + 101;
const TAKE_SURFACE: u32 = WM_APP + 102;
const DISPOSE: u32 = WM_APP + 103;
const SPLASH_COMPOSED: u32 = WM_APP + 104;
const WINDOW_CLASS: windows::core::PCWSTR = w!("Revenge.NativeGameWindow");
pub(crate) const SURFACE_EVENT: windows::core::PCWSTR = w!("Revenge.GameWindow.PresentationReady");

struct Shared {
    ready: OwnedHandle,
    closed: OwnedHandle,
    drawable: OwnedHandle,
    close_requested: AtomicBool,
    client_extent: AtomicU64,
    splash_at: AtomicU64,
    splash_elapsed: AtomicU64,
    diagnostic: Mutex<Option<Vec<u16>>>,
}

pub struct GameWindow {
    hwnd: isize,
    ui_thread: Option<JoinHandle<()>>,
    shared: Arc<Shared>,
}

impl GameWindow {
    pub fn open(executable: &Path, width: i32, height: i32, visible: bool) -> Result<Self> {
        ensure!(
            width > 0 && height > 0,
            "Expected a positive native game-window size"
        );
        let target = std::path::absolute(executable)?;
        let title = crate::development_layout::game_title(&target).unwrap_or_else(|| {
            target
                .file_stem()
                .unwrap_or_default()
                .to_string_lossy()
                .into_owned()
        });
        target.parent().context("Executable has no parent directory")?;
        let title = wide(&title);
        let shared = Arc::new(Shared {
            ready: event()?,
            closed: event()?,
            drawable: event()?,
            close_requested: AtomicBool::new(false),
            client_extent: AtomicU64::new(0),
            splash_at: AtomicU64::new(0),
            splash_elapsed: AtomicU64::new(0),
            diagnostic: Mutex::new(None),
        });
        let ui = shared.clone();
        let (output, input) = mpsc::sync_channel(1);
        let worker = thread::Builder::new()
            .name("Revenge game window".into())
            .spawn(move || {
                let state = Ui::new(ui, target);
                match state.create(&title, width, height) {
                    Ok(hwnd) => {
                        let _ = output.send(Ok(hwnd as isize));
                        state.run(hwnd, visible);
                    }
                    Err(err) => {
                        let _ = output.send(Err(err));
                    }
                }
            })?;
        match input.recv() {
            Ok(Ok(hwnd)) => Ok(Self {
                hwnd,
                ui_thread: Some(worker),
                shared,
            }),
            Ok(Err(error)) => {
                let _ = worker.join();
                Err(error).context("Creating the native game window")
            }
            Err(error) => {
                let _ = worker.join();
                Err(error).context("Native game window thread stopped during startup")
            }
        }
    }

    pub fn hwnd(&self) -> HWND {
        self.hwnd as HWND
    }

    pub fn closing(&self) -> bool {
        self.shared.close_requested.load(Ordering::Acquire)
    }

    /// The caller releases any active swap chain before returning to startup painting.
    pub fn show_error(&self, failure: &str) {
        log::error!("{failure}");
        *self.shared.diagnostic.lock().unwrap() = Some(wide(failure));
        unsafe { PostMessageW(self.hwnd(), UPDATE_ERROR, 0, 0) };
    }

    pub fn wait_for_close(&self) -> Result<()> {
        wait(self.shared.closed.as_raw_handle(), INFINITE)
    }

    pub fn startup_elapsed_ms(&self) -> u64 {
        self.shared.splash_elapsed.load(Ordering::Acquire)
    }

    /// The render thread sleeps while minimized and wakes for resize or close.
    pub fn wait_for_client_extent(&self) -> Result<Option<(i32, i32)>> {
        loop {
            if self.closing() {
                return Ok(None);
            }
            let extent = self.shared.client_extent.load(Ordering::Acquire);
            if extent != 0 {
                return Ok(Some(((extent >> 32) as i32, extent as i32)));
            }
            wait(self.shared.drawable.as_raw_handle(), INFINITE)?;
        }
    }

    pub fn wait_for_startup(&self, timeout: u32) -> Result<()> {
        wait(self.shared.ready.as_raw_handle(), timeout)
    }
}

impl Drop for GameWindow {
    fn drop(&mut self) {
        unsafe { PostMessageW(self.hwnd(), DISPOSE, 0, 0) };
        if let Some(thread) = self.ui_thread.take() {
            let _ = thread.join();
        }
    }
}

fn wide(value: &str) -> Vec<u16> {
    std::ffi::OsStr::new(value)
        .encode_wide()
        .filter(|&unit| unit != 0)
        .chain([0])
        .collect()
}

fn event() -> io::Result<OwnedHandle> {
    let handle = unsafe { CreateEventW(ptr::null(), 1, 0, ptr::null()) };
    if handle.is_null() {
        return Err(io::Error::last_os_error());
    }
    Ok(unsafe { OwnedHandle::from_raw_handle(handle) })
}

fn wait(handle: HANDLE, timeout: u32) -> Result<()> {
    match unsafe { WaitForSingleObject(handle, timeout) } {
        WAIT_OBJECT_0 => Ok(()),
        windows_sys::Win32::Foundation::WAIT_TIMEOUT => {
            anyhow::bail!("Timed out waiting for the native game window")
        }
        _ => Err(io::Error::last_os_error()).context("Waiting for the native game window"),
    }
}

fn send_window_message(hwnd: HWND, message: u32, parameter: WPARAM) -> Result<usize> {
    let mut result = 0;
    let sent = unsafe {
        SendMessageTimeoutW(
            hwnd,
            message,
            parameter,
            0,
            SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT,
            5000,
            &mut result,
        )
    };
    ensure!(
        sent != 0,
        "Native game window did not process message {message:#x}"
    );
    Ok(result)
}

/// Called immediately before DXGI creates the HWND's swap chain. Unmanaged
/// HWNDs keep the existing path. The UI thread keeps pumping while a renderer
/// that has finished startup waits for the splash's first-paint deadline.
pub fn prepare_surface(hwnd: HWND) -> Result<bool> {
    let ready = unsafe { GetPropW(hwnd, SURFACE_EVENT.as_ptr()) };
    if ready.is_null() {
        return Ok(false);
    }
    let mut process = 0;
    let thread = unsafe { GetWindowThreadProcessId(hwnd, &mut process) };
    ensure!(
        thread != 0
            && process == unsafe { GetCurrentProcessId() }
            && thread != unsafe { GetCurrentThreadId() },
        "A hosted game surface needs the game's message-pump thread"
    );
    let call = |message| -> Result<()> {
        ensure!(
            send_window_message(hwnd, message, 0)? == 1,
            "Native game window closed or could not hand off presentation"
        );
        Ok(())
    };
    call(REQUEST_SURFACE)?;
    wait(ready, INFINITE)?;
    call(TAKE_SURFACE)?;
    Ok(true)
}

struct Ui {
    shared: Arc<Shared>,
    executable: PathBuf,
    splash: RefCell<Option<Bitmap>>,
    icons: RefCell<WindowIcons>,
    splash_finished: Cell<bool>,
    compositor: RefCell<Option<JoinHandle<()>>>,
    surface_requested: Cell<bool>,
    rendering: Cell<bool>,
    restore: Cell<Option<WINDOWPLACEMENT>>,
}

impl Ui {
    fn new(shared: Arc<Shared>, executable: PathBuf) -> Self {
        Self {
            shared,
            executable,
            splash: RefCell::new(None),
            icons: RefCell::new(WindowIcons::default()),
            splash_finished: Cell::new(false),
            surface_requested: Cell::new(false),
            compositor: RefCell::new(None),
            rendering: Cell::new(false),
            restore: Cell::new(None),
        }
    }

    fn create(&self, title: &[u16], width: i32, height: i32) -> io::Result<HWND> {
        unsafe {
            if SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2).is_null() {
                return Err(io::Error::last_os_error());
            }
            let module = GetModuleHandleW(ptr::null());
            let class = WNDCLASSW {
                lpfnWndProc: Some(window_proc),
                hInstance: module,
                hCursor: LoadCursorW(ptr::null_mut(), IDC_ARROW),
                lpszClassName: WINDOW_CLASS.as_ptr(),
                ..Default::default()
            };
            if RegisterClassW(&class) == 0
                && windows_sys::Win32::Foundation::GetLastError()
                    != windows_sys::Win32::Foundation::ERROR_CLASS_ALREADY_EXISTS
            {
                return Err(io::Error::last_os_error());
            }
            let style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
            let mut bounds = RECT {
                left: 0,
                top: 0,
                right: width,
                bottom: height,
            };
            if AdjustWindowRectExForDpi(&mut bounds, style, 0, WS_EX_APPWINDOW, GetDpiForSystem())
                == 0
            {
                return Err(io::Error::last_os_error());
            }
            let hwnd = CreateWindowExW(
                WS_EX_APPWINDOW,
                WINDOW_CLASS.as_ptr(),
                title.as_ptr(),
                style,
                CW_USEDEFAULT,
                CW_USEDEFAULT,
                bounds.right - bounds.left,
                bounds.bottom - bounds.top,
                ptr::null_mut(),
                ptr::null_mut(),
                module,
                ptr::from_ref(self).cast(),
            );
            if hwnd.is_null() {
                return Err(io::Error::last_os_error());
            }
            if SetPropW(
                hwnd,
                SURFACE_EVENT.as_ptr(),
                self.shared.ready.as_raw_handle(),
            ) == 0
            {
                let err = io::Error::last_os_error();
                DestroyWindow(hwnd);
                return Err(err);
            }
            self.publish_extent(hwnd, false);
            self.update_icons(hwnd);
            Ok(hwnd)
        }
    }

    fn run(&self, hwnd: HWND, visible: bool) {
        let gdiplus = visible.then(GdiPlus::start).flatten();
        if gdiplus.is_some() {
            let path = self.executable.with_file_name("xbs_splash.png");
            *self.splash.borrow_mut() = Bitmap::load_png(&path, 32 * 1024 * 1024, 8192);
            if self.splash.borrow().is_some() {
                log::info!("Loaded startup splash {}", path.display());
            }
        }
        if self.splash.borrow().is_none() {
            self.finish_splash(hwnd);
        }
        unsafe {
            if visible {
                ShowWindow(hwnd, SW_SHOWNORMAL);
                UpdateWindow(hwnd);
            }
            let mut message = MSG::default();
            while GetMessageW(&mut message, ptr::null_mut(), 0, 0) > 0 {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            if let Some(compositor) = self.compositor.borrow_mut().take() {
                let _ = compositor.join();
            }
            if IsWindow(hwnd) != 0 {
                DestroyWindow(hwnd);
            }
        }
        self.splash.borrow_mut().take();
    }

    fn update_icons(&self, hwnd: HWND) {
        if let Ok(mut icons) = self.icons.try_borrow_mut() {
            icons.update(&[hwnd]);
        }
    }

    fn finish_splash(&self, hwnd: HWND) {
        self.splash_finished.set(true);
        let start = self.shared.splash_at.load(Ordering::Acquire);
        if start != 0 {
            let elapsed = unsafe { GetTickCount64() }.saturating_sub(start);
            self.shared.splash_elapsed.store(elapsed, Ordering::Release);
            log::info!("Startup splash finished after {elapsed} ms");
        }
        unsafe {
            KillTimer(hwnd, SPLASH_TIMER);
            SetEvent(self.shared.ready.as_raw_handle());
            if !self.surface_requested.get() {
                InvalidateRect(hwnd, ptr::null(), 0);
            }
        }
    }

    fn end_rendering(&self, hwnd: HWND) {
        self.surface_requested.set(false);
        self.rendering.set(false);
        self.icons.borrow_mut().use_app_title();
        self.update_icons(hwnd);
    }

    fn close(&self, hwnd: HWND) {
        self.shared.close_requested.store(true, Ordering::Release);
        self.end_rendering(hwnd);
        unsafe {
            ShowWindow(hwnd, SW_HIDE);
            SetEvent(self.shared.ready.as_raw_handle());
            SetEvent(self.shared.drawable.as_raw_handle());
            SetEvent(self.shared.closed.as_raw_handle());
        }
    }

    unsafe fn publish_extent(&self, hwnd: HWND, minimized: bool) {
        let mut client = RECT::default();
        if !minimized
            && GetClientRect(hwnd, &mut client) != 0
            && client.right > 0
            && client.bottom > 0
        {
            let extent = ((client.right as u64) << 32) | client.bottom as u64;
            self.shared.client_extent.store(extent, Ordering::Release);
            SetEvent(self.shared.drawable.as_raw_handle());
        } else if !self.shared.close_requested.load(Ordering::Acquire) {
            ResetEvent(self.shared.drawable.as_raw_handle());
            self.shared.client_extent.store(0, Ordering::Release);
        }
    }

    unsafe fn paint(&self, hwnd: HWND) {
        let mut paint = PAINTSTRUCT::default();
        let dc = BeginPaint(hwnd, &mut paint);
        let mut drew_splash = false;
        if !dc.is_null() && !self.rendering.get() {
            let mut client = RECT::default();
            GetClientRect(hwnd, &mut client);
            FillRect(dc, &client, GetStockObject(BLACK_BRUSH).cast());
            if !self.splash_finished.get() || self.surface_requested.get() {
                if let Some(splash) = self.splash.borrow().as_ref() {
                    drew_splash = splash.draw(dc, client.right, client.bottom);
                }
            }
            if !drew_splash {
                let diagnostic = self.shared.diagnostic.lock().unwrap();
                let message = if self.splash_finished.get() {
                    diagnostic.as_deref()
                } else {
                    None
                };
                let text = message.map_or(w!("Loading…").as_ptr(), |text| text.as_ptr());
                let padding = (GetDpiForWindow(hwnd).max(96) as i32 / 4).min(client.right / 4);
                client.left += padding;
                client.right -= padding;
                client.top = padding;
                let font = SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
                SetBkMode(dc, TRANSPARENT as i32);
                SetTextColor(dc, 0x00eeeeee);
                // DrawText calculates only the requested flow in the client area.
                DrawTextW(dc, text, -1, &mut client, DT_WORDBREAK | DT_NOPREFIX);
                SelectObject(dc, font);
            }
        }
        EndPaint(hwnd, &paint);
        if self.splash_finished.get()
            || self.rendering.get()
            || IsWindowVisible(hwnd) == 0
            || IsIconic(hwnd) != 0
        {
            return;
        }
        if !drew_splash {
            self.splash.borrow_mut().take();
            self.finish_splash(hwnd);
        } else if self.shared.splash_at.load(Ordering::Acquire) == 0
            && self.compositor.borrow().is_none()
        {
            GdiFlush();
            let window = hwnd as isize;
            match thread::Builder::new()
                .name("Revenge splash composition".into())
                .spawn(move || {
                    let status = DwmFlush();
                    if status < 0 {
                        log::debug!("Startup DWM flush returned HRESULT {status:#x}");
                    }
                    PostMessageW(window as HWND, SPLASH_COMPOSED, 0, 0);
                }) {
                Ok(compositor) => *self.compositor.borrow_mut() = Some(compositor),
                Err(_) => self.start_splash_timer(hwnd),
            }
        }
    }

    unsafe fn start_splash_timer(&self, hwnd: HWND) {
        if self.splash_finished.get() || IsWindowVisible(hwnd) == 0 || IsIconic(hwnd) != 0 {
            return;
        }
        self.shared
            .splash_at
            .store(GetTickCount64(), Ordering::Release);
        log::info!("Startup splash first visible paint acknowledged");
        if SetTimer(hwnd, SPLASH_TIMER, STARTUP_MS, None) == 0 {
            self.finish_splash(hwnd);
        }
    }

    unsafe fn fullscreen(&self, hwnd: HWND) {
        if let Some(placement) = self.restore.take() {
            SetWindowLongPtrW(
                hwnd,
                GWL_STYLE,
                (WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_VISIBLE) as isize,
            );
            SetWindowPlacement(hwnd, &placement);
            SetWindowPos(
                hwnd,
                ptr::null_mut(),
                0,
                0,
                0,
                0,
                SWP_NOSIZE | SWP_NOMOVE | SWP_NOZORDER | SWP_FRAMECHANGED,
            );
        } else {
            let mut placement = WINDOWPLACEMENT {
                length: size_of::<WINDOWPLACEMENT>() as u32,
                ..Default::default()
            };
            let mut monitor = MONITORINFO {
                cbSize: size_of::<MONITORINFO>() as u32,
                ..Default::default()
            };
            if GetWindowPlacement(hwnd, &mut placement) == 0
                || GetMonitorInfoW(
                    MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST),
                    &mut monitor,
                ) == 0
            {
                return;
            }
            self.restore.set(Some(placement));
            let r = monitor.rcMonitor;
            SetWindowLongPtrW(
                hwnd,
                GWL_STYLE,
                (WS_POPUP | WS_CLIPCHILDREN | WS_VISIBLE) as isize,
            );
            SetWindowPos(
                hwnd,
                HWND_TOP,
                r.left,
                r.top,
                r.right - r.left,
                r.bottom - r.top,
                SWP_NOOWNERZORDER | SWP_FRAMECHANGED,
            );
        }
    }
}

unsafe extern "system" fn window_proc(
    hwnd: HWND,
    message: u32,
    wparam: WPARAM,
    lparam: LPARAM,
) -> LRESULT {
    if message == WM_NCCREATE {
        let create = &*(lparam as *const CREATESTRUCTW);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, create.lpCreateParams as isize);
    }
    let state = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *const Ui;
    let Some(ui) = state.as_ref() else {
        return DefWindowProcW(hwnd, message, wparam, lparam);
    };
    match message {
        WM_PAINT => ui.paint(hwnd),
        WM_ERASEBKGND => return 1,
        WM_TIMER if wparam == SPLASH_TIMER => {
            let age = GetTickCount64().saturating_sub(ui.shared.splash_at.load(Ordering::Acquire));
            if age >= u64::from(STARTUP_MS) {
                ui.finish_splash(hwnd);
            } else {
                SetTimer(hwnd, SPLASH_TIMER, STARTUP_MS - age as u32, None);
            }
        }
        SPLASH_COMPOSED => {
            if let Some(compositor) = ui.compositor.borrow_mut().take() {
                let _ = compositor.join();
            }
            ui.start_splash_timer(hwnd);
        }
        WM_SIZE => {
            let minimized = wparam == SIZE_MINIMIZED as usize;
            ui.publish_extent(hwnd, minimized);
            if !ui.rendering.get() && !minimized {
                InvalidateRect(hwnd, ptr::null(), 0);
            }
        }
        WM_DPICHANGED => {
            if ui.restore.get().is_none() {
                let r = &*(lparam as *const RECT);
                SetWindowPos(
                    hwnd,
                    ptr::null_mut(),
                    r.left,
                    r.top,
                    r.right - r.left,
                    r.bottom - r.top,
                    SWP_NOZORDER | SWP_NOACTIVATE,
                );
            }
            ui.update_icons(hwnd);
        }
        WM_SYSKEYDOWN if wparam == 0x0d && (lparam & (1 << 29)) != 0 => {
            if lparam & (1 << 30) == 0 {
                ui.fullscreen(hwnd);
            }
        }
        WM_KEYDOWN if wparam == 0x7a || (wparam == 0x1b && ui.restore.get().is_some()) => {
            if lparam & (1 << 30) == 0 {
                ui.fullscreen(hwnd);
            }
        }
        WM_CLOSE => ui.close(hwnd),
        UPDATE_ERROR => {
            ui.end_rendering(hwnd);
            if ui.splash_finished.get() {
                InvalidateRect(hwnd, ptr::null(), 0);
            }
        }
        REQUEST_SURFACE => {
            if ui.shared.close_requested.load(Ordering::Acquire) {
                return 0;
            }
            ui.surface_requested.set(true);
            return 1;
        }
        TAKE_SURFACE => {
            if !ui.splash_finished.get() || ui.shared.close_requested.load(Ordering::Acquire) {
                return 0;
            }
            ui.rendering.set(true);
            ui.splash.borrow_mut().take();
            ui.icons.borrow_mut().use_game_title(&ui.executable);
            ui.update_icons(hwnd);
            return 1;
        }
        DISPOSE => {
            ui.end_rendering(hwnd);
            PostQuitMessage(0);
        }
        WM_DESTROY => {
            RemovePropW(hwnd, SURFACE_EVENT.as_ptr());
            ui.shared.close_requested.store(true, Ordering::Release);
            SetEvent(ui.shared.ready.as_raw_handle());
            SetEvent(ui.shared.drawable.as_raw_handle());
            SetEvent(ui.shared.closed.as_raw_handle());
            PostQuitMessage(0);
        }
        WM_NCDESTROY => {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            return DefWindowProcW(hwnd, message, wparam, lparam);
        }
        _ => return DefWindowProcW(hwnd, message, wparam, lparam),
    }
    0
}
