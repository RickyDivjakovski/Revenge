//! Apply launch branding to the actual game window without changing its executable.

use std::{
    collections::HashMap,
    io::{self, Read},
    os::windows::{ffi::OsStrExt, fs::MetadataExt, io::AsRawHandle},
    path::Path,
    process::{Child, ExitStatus},
    ptr,
};
use windows_sys::{
    core::BOOL,
    Win32::{
        Foundation::{HWND, LPARAM, WAIT_TIMEOUT},
        Graphics::{Gdi::HDC, GdiPlus::*},
        Storage::FileSystem::FILE_ATTRIBUTE_REPARSE_POINT,
        System::Threading::WaitForSingleObject,
        UI::{HiDpi::*, Shell::ExtractIconExW, WindowsAndMessaging::*},
    },
};

// GdiplusPixelFormats.h: 32-bit blue, green, red and straight alpha.
const ARGB32: i32 = 0x0026_200a;
const LOGO_MAX_BYTES: u64 = 8 * 1024 * 1024;
const LOGO_MAX_EDGE: u32 = 4096;
const BASE_EDGE: i32 = 256;

pub(crate) struct GdiPlus(usize);

impl GdiPlus {
    pub(crate) fn start() -> Option<Self> {
        let options = GdiplusStartupInput {
            GdiplusVersion: 1,
            SuppressExternalCodecs: 1,
            ..Default::default()
        };
        let mut token = 0;
        (unsafe { GdiplusStartup(&mut token, &options, ptr::null_mut()) } == Ok)
            .then_some(Self(token))
    }
}

impl Drop for GdiPlus {
    fn drop(&mut self) {
        if self.0 != 0 {
            unsafe { GdiplusShutdown(self.0) };
        }
    }
}

pub(crate) struct Bitmap(*mut GpBitmap);

impl Bitmap {
    fn blank(width: i32, height: i32) -> Option<Self> {
        let mut image = ptr::null_mut();
        let status =
            unsafe { GdipCreateBitmapFromScan0(width, height, 0, ARGB32, ptr::null(), &mut image) };
        (status == Ok && !image.is_null()).then(|| Self(image))
    }

    fn load(path: &Path) -> Option<Self> {
        let source = Self::load_png(path, LOGO_MAX_BYTES, LOGO_MAX_EDGE)?;
        let (width, height) = source.dimensions()?;
        let (scaled_width, scaled_height) = fit_image(width, height, BASE_EDGE, BASE_EDGE);
        // Materialize the decoded pixels once. Later DPI changes rescale this bitmap.
        source.scale(BASE_EDGE, BASE_EDGE, scaled_width, scaled_height)
    }

    pub(crate) fn load_png(path: &Path, max_bytes: u64, max_edge: u32) -> Option<Self> {
        let metadata = std::fs::symlink_metadata(path).ok()?;
        if !metadata.is_file()
            || metadata.len() > max_bytes
            || metadata.file_attributes() & FILE_ATTRIBUTE_REPARSE_POINT != 0
        {
            return None;
        }
        let mut header = [0; 24];
        std::fs::File::open(path)
            .ok()?
            .read_exact(&mut header)
            .ok()?;
        if &header[..16] != b"\x89PNG\r\n\x1a\n\0\0\0\x0dIHDR" {
            return None;
        }
        let width = u32::from_be_bytes(header[16..20].try_into().ok()?);
        let height = u32::from_be_bytes(header[20..24].try_into().ok()?);
        if !(1..=max_edge).contains(&width) || !(1..=max_edge).contains(&height) {
            return None;
        }
        let filename: Vec<_> = path.as_os_str().encode_wide().chain([0]).collect();
        let mut source = ptr::null_mut();
        if unsafe { GdipCreateBitmapFromFile(filename.as_ptr(), &mut source) } != Ok
            || source.is_null()
        {
            return None;
        }
        let source = Self(source);
        (source.dimensions()? == (width, height)).then_some(source)
    }

    fn dimensions(&self) -> Option<(u32, u32)> {
        let mut width = 0;
        let mut height = 0;
        unsafe {
            if GdipGetImageWidth(self.0.cast(), &mut width) != Ok
                || GdipGetImageHeight(self.0.cast(), &mut height) != Ok
                || width == 0
                || height == 0
            {
                return None;
            }
        }
        Some((width, height))
    }

    /// Draw an aspect-fitted image over a background the window has already painted.
    pub(crate) unsafe fn draw(&self, dc: HDC, width: i32, height: i32) -> bool {
        let Some((source_width, source_height)) = self.dimensions() else {
            return false;
        };
        if width < 1 || height < 1 {
            return false;
        }
        let (w, h) = fit_image(source_width, source_height, width, height);
        let mut graphics = ptr::null_mut();
        if GdipCreateFromHDC(dc, &mut graphics) != Ok || graphics.is_null() {
            return false;
        }
        let drawn = GdipSetInterpolationMode(graphics, InterpolationModeHighQualityBicubic) == Ok
            && GdipDrawImageRectI(
                graphics,
                self.0.cast(),
                (width - w) / 2,
                (height - h) / 2,
                w,
                h,
            ) == Ok;
        GdipDeleteGraphics(graphics);
        drawn
    }

    fn scale(&self, width: i32, height: i32, inner_width: i32, inner_height: i32) -> Option<Self> {
        let image = Self::blank(width, height)?;
        let mut graphics = ptr::null_mut();
        unsafe {
            if GdipGetImageGraphicsContext(image.0.cast(), &mut graphics) != Ok
                || graphics.is_null()
            {
                return None;
            }
            let success = GdipGraphicsClear(graphics, 0) == Ok
                && GdipSetCompositingMode(graphics, CompositingModeSourceCopy) == Ok
                && GdipSetInterpolationMode(graphics, InterpolationModeHighQualityBicubic) == Ok
                && GdipDrawImageRectI(
                    graphics,
                    self.0.cast(),
                    (width - inner_width) / 2,
                    (height - inner_height) / 2,
                    inner_width,
                    inner_height,
                ) == Ok;
            GdipDeleteGraphics(graphics);
            success.then_some(image)
        }
    }

    fn icon(&self, width: i32, height: i32) -> Option<Icon> {
        let edge = width.min(height);
        let bitmap = self.scale(width, height, edge, edge)?;
        let mut icon = ptr::null_mut();
        let status = unsafe { GdipCreateHICONFromBitmap(bitmap.0, &mut icon) };
        (status == Ok && !icon.is_null()).then(|| Icon(icon))
    }
}

fn fit_image(width: u32, height: u32, bound_width: i32, bound_height: i32) -> (i32, i32) {
    let (w, h) = (i64::from(width), i64::from(height));
    let (bw, bh) = (i64::from(bound_width), i64::from(bound_height));
    if w * bh >= h * bw {
        (bound_width, ((bw * h) / w).max(1) as i32)
    } else {
        (((bh * w) / h).max(1) as i32, bound_height)
    }
}

impl Drop for Bitmap {
    fn drop(&mut self) {
        unsafe { GdipDisposeImage(self.0.cast()) };
    }
}

struct Icon(HICON);

impl Drop for Icon {
    fn drop(&mut self) {
        unsafe { DestroyIcon(self.0) };
    }
}

fn app_icon(width: i32, height: i32) -> Option<Icon> {
    let stock = unsafe { LoadIconW(ptr::null_mut(), IDI_APPLICATION) };
    if stock.is_null() {
        return None;
    }
    let icon = unsafe { CopyImage(stock, IMAGE_ICON, width, height, 0) };
    (!icon.is_null()).then(|| Icon(icon))
}

enum GameIcon {
    Logo { bitmap: Bitmap, _gdiplus: GdiPlus },
    Embedded(Icon),
}

impl GameIcon {
    fn load(executable: &Path) -> Option<Self> {
        if let Some(gdiplus) = GdiPlus::start() {
            for name in ["xbs_logo_480.png", "xbs_logo_store.png"] {
                let logo = executable.with_file_name(name);
                if let Some(bitmap) = Bitmap::load(&logo) {
                    log::info!("Using game title bar logo {}", logo.display());
                    return Some(Self::Logo {
                        bitmap,
                        _gdiplus: gdiplus,
                    });
                }
            }
        }
        let filename: Vec<_> = executable.as_os_str().encode_wide().chain([0]).collect();
        let mut icon = ptr::null_mut();
        let count = unsafe { ExtractIconExW(filename.as_ptr(), 0, ptr::null_mut(), &mut icon, 1) };
        let icon = (!icon.is_null()).then(|| Icon(icon))?;
        (count == 1).then_some(Self::Embedded(icon))
    }

    fn icon(&self, width: i32, height: i32) -> Option<Icon> {
        match self {
            Self::Logo { bitmap, .. } => bitmap.icon(width, height),
            Self::Embedded(original) => {
                let icon = unsafe { CopyImage(original.0, IMAGE_ICON, width, height, 0) };
                (!icon.is_null()).then(|| Icon(icon))
            }
        }
    }
}

#[derive(Default)]
pub(crate) struct WindowIcons {
    game: Option<GameIcon>,
    game_title: bool,
    icons: HashMap<(i32, i32, bool), Icon>,
    windows: HashMap<HWND, (u32, bool)>,
}

impl WindowIcons {
    pub(crate) fn use_game_title(&mut self, executable: &Path) {
        if self.game.is_none() {
            self.game = GameIcon::load(executable);
        }
        self.game_title = self.game.is_some();
    }

    pub(crate) fn use_app_title(&mut self) {
        self.game_title = false;
    }

    pub(crate) fn update(&mut self, windows: &[HWND]) {
        self.apply(windows, false);
    }

    fn apply(&mut self, windows: &[HWND], preserve_caption: bool) {
        self.windows.retain(|window, _| windows.contains(window));
        for &window in windows {
            let dpi = unsafe { GetDpiForWindow(window) }.clamp(96, 768);
            let game_title = self.game_title;
            if self.windows.get(&window) == Some(&(dpi, game_title)) {
                continue;
            }
            if self.set(window, dpi, ICON_BIG, SM_CXICON, SM_CYICON, false)
                && ((preserve_caption && !game_title && has_caption_icon(window))
                    || self.set(
                        window,
                        dpi,
                        ICON_SMALL,
                        SM_CXSMICON,
                        SM_CYSMICON,
                        game_title,
                    ))
            {
                self.windows.insert(window, (dpi, game_title));
            }
        }
    }

    fn set(&mut self, window: HWND, dpi: u32, kind: u32, x: i32, y: i32, game: bool) -> bool {
        let (width, height) = unsafe {
            (
                GetSystemMetricsForDpi(x, dpi).clamp(1, BASE_EDGE),
                GetSystemMetricsForDpi(y, dpi).clamp(1, BASE_EDGE),
            )
        };
        let icon = match self.icons.entry((width, height, game)) {
            std::collections::hash_map::Entry::Occupied(icon) => icon.into_mut(),
            std::collections::hash_map::Entry::Vacant(entry) => {
                let selected = if game {
                    self.game
                        .as_ref()
                        .and_then(|source| source.icon(width, height))
                } else {
                    app_icon(width, height)
                };
                let Some(icon) = selected else {
                    return false;
                };
                entry.insert(icon)
            }
        };
        // The child borrows these handles. Keep them alive through process exit.
        unsafe {
            SendMessageTimeoutW(
                window,
                WM_SETICON,
                kind as usize,
                icon.0 as isize,
                SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT,
                100,
                ptr::null_mut(),
            ) != 0
        }
    }
}

fn has_caption_icon(window: HWND) -> bool {
    let mut icon = 0;
    (unsafe {
        SendMessageTimeoutW(
            window,
            WM_GETICON,
            ICON_SMALL as usize,
            0,
            SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT,
            100,
            &mut icon,
        )
    }) != 0 && icon != 0
}

struct GameWindows {
    pid: u32,
    handles: Vec<HWND>,
}

unsafe extern "system" fn collect_window(window: HWND, parameter: LPARAM) -> BOOL {
    let result = &mut *(parameter as *mut GameWindows);
    let mut pid = 0;
    GetWindowThreadProcessId(window, &mut pid);
    if pid != result.pid || !GetPropW(window, crate::game_window::SURFACE_EVENT.as_ptr()).is_null()
    {
        // The hosted window changes its own caption after the presentation handoff.
        return 1;
    }
    let style = GetWindowLongW(window, GWL_STYLE) as u32;
    if (IsWindowVisible(window) != 0 || style & WS_CAPTION == WS_CAPTION)
        && GetWindow(window, GW_OWNER).is_null()
        && GetWindowLongW(window, GWL_EXSTYLE) as u32 & WS_EX_TOOLWINDOW == 0
    {
        result.handles.push(window);
    }
    1
}

pub(crate) fn wait_with_game_icon(child: &mut Child, executable: &Path) -> io::Result<ExitStatus> {
    let mut windows = GameWindows {
        pid: child.id(),
        handles: Vec::new(),
    };
    let mut icons = None;
    while unsafe { WaitForSingleObject(child.as_raw_handle(), 250) } == WAIT_TIMEOUT {
        windows.handles.clear();
        unsafe {
            EnumWindows(
                Some(collect_window),
                &mut windows as *mut GameWindows as LPARAM,
            )
        };
        if windows.handles.is_empty() {
            continue;
        }
        let icons = icons.get_or_insert_with(|| {
            let mut icons = WindowIcons::default();
            icons.use_game_title(executable);
            icons
        });
        icons.apply(&windows.handles, true);
    }
    child.wait()
}
