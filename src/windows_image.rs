//! Windows image view validation. The view stays private and is only queried.

use crate::loader::XboxExecutable;
use anyhow::{ensure, Context, Result};
use std::ffi::c_void;
use std::fs::File;
use std::io;
use std::os::windows::ffi::OsStrExt;
use std::os::windows::fs::{MetadataExt, OpenOptionsExt};
use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
use std::{path::Path, ptr, slice};
use windows_sys::Win32::Storage::FileSystem::{
    CopyFileExW, GetFinalPathNameByHandleW, COPY_FILE_FAIL_IF_EXISTS, FILE_ATTRIBUTE_REPARSE_POINT,
    FILE_FLAG_OPEN_REPARSE_POINT, FILE_SHARE_READ,
};
use windows_sys::Win32::System::Memory::{
    CreateFileMappingW, MapViewOfFile, UnmapViewOfFile, FILE_MAP_READ, MEMORY_MAPPED_VIEW_ADDRESS,
    MEM_IMAGE, PAGE_READONLY, SEC_IMAGE,
};

#[derive(Debug)]
pub struct ImageRegion {
    pub rva: usize,
    pub size: usize,
    pub state: u32,
    pub protection: u32,
}

/// Ask Windows to map the PE and report its page ranges. The file handle has
/// read access only. The function never calls into the mapped image.
pub fn probe_image_layout(image: &XboxExecutable) -> Result<Vec<ImageRegion>> {
    let opened;
    let file = if let Some(file) = &image.file {
        file
    } else {
        opened = PeFile::open(Path::new(&image.path), false)?;
        &opened
    };
    let view = ImageView::map(&file.0, PAGE_READONLY | SEC_IMAGE)
        .context("Windows rejected the PE image mapping")?;
    let base = view.0.Value as usize;
    let image_end = image.image_size as usize;
    let mut regions = Vec::new();
    let mut rva = 0;
    while rva < image_end {
        let address = base
            .checked_add(rva)
            .context("Image view address overflow")?;
        let info = crate::kernel::query_pages(address as *const c_void)
            .context("Could not query the image view")?;
        ensure!(
            info.AllocationBase as usize == base && info.Type == MEM_IMAGE,
            "SizeOfImage extends beyond the Windows image view (RVA {rva:#x})"
        );
        let end = (info.BaseAddress as usize)
            .checked_add(info.RegionSize)
            .and_then(|end| end.checked_sub(base))
            .context("Invalid Windows image region")?
            .min(image_end);
        ensure!(end > rva, "Empty Windows image region at RVA {rva:#x}");
        regions.push(ImageRegion {
            rva,
            size: end - rva,
            state: info.State,
            protection: info.Protect,
        });
        rva = end;
    }
    Ok(regions)
}

/// A read-only Windows handle that keeps the selected file stable across parsing and copying.
#[derive(Debug)]
pub(crate) struct PeFile(File);

impl PeFile {
    pub(crate) fn open(path: &Path, for_staging: bool) -> Result<Self> {
        let file = File::options()
            .read(true)
            .share_mode(FILE_SHARE_READ)
            .custom_flags(if for_staging {
                FILE_FLAG_OPEN_REPARSE_POINT
            } else {
                0
            })
            .open(path)
            .with_context(|| format!("Opening PE file {} for a stable read", path.display()))?;
        let metadata = file.metadata()?;
        ensure!(
            metadata.is_file()
                && (!for_staging || metadata.file_attributes() & FILE_ATTRIBUTE_REPARSE_POINT == 0),
            "Expected an ordinary PE file at {}",
            path.display()
        );
        Ok(Self(file))
    }

    pub(crate) fn read<T>(&self, read_bytes: impl FnOnce(&[u8]) -> Result<T>) -> Result<T> {
        let length = usize::try_from(self.0.metadata()?.len())?;
        ensure!(
            length <= isize::MAX as usize,
            "The PE file is too large to map"
        );
        if length == 0 {
            return read_bytes(&[]);
        }
        let view = ImageView::map(&self.0, PAGE_READONLY).context("Mapping read-only PE data")?;
        // The mapping covers the stable file. The view lives through the callback and
        // the handle's share mode excludes concurrent writers and writable mappings.
        let bytes = unsafe { slice::from_raw_parts(view.0.Value.cast::<u8>(), length) };
        read_bytes(bytes)
    }

    pub(crate) fn copy_to(&self, path: &Path) -> Result<()> {
        let handle = self.0.as_raw_handle();
        let needed = unsafe { GetFinalPathNameByHandleW(handle, ptr::null_mut(), 0, 0) };
        if needed == 0 {
            return Err(io::Error::last_os_error()).context("Resolving the audited PE file path");
        }
        let mut source = vec![0u16; needed as usize];
        let length = unsafe { GetFinalPathNameByHandleW(handle, source.as_mut_ptr(), needed, 0) };
        if length == 0 {
            return Err(io::Error::last_os_error()).context("Reading the audited PE file path");
        }
        ensure!(
            length < needed,
            "The audited PE file path changed during lookup"
        );

        // Native copy keeps file attributes and named streams such as Zone.Identifier.
        let destination: Vec<_> = path.as_os_str().encode_wide().chain([0]).collect();
        let copied = unsafe {
            CopyFileExW(
                source.as_ptr(),
                destination.as_ptr(),
                None,
                ptr::null(),
                ptr::null_mut(),
                COPY_FILE_FAIL_IF_EXISTS,
            )
        };
        if copied == 0 {
            return Err(io::Error::last_os_error())
                .context("Copying the audited PE with Windows file metadata");
        }
        Ok(())
    }
}

struct ImageView(MEMORY_MAPPED_VIEW_ADDRESS);

impl ImageView {
    fn map(file: &File, protection: u32) -> io::Result<Self> {
        let section = unsafe {
            CreateFileMappingW(
                file.as_raw_handle(),
                ptr::null(),
                protection,
                0,
                0,
                ptr::null(),
            )
        };
        if section.is_null() {
            return Err(io::Error::last_os_error());
        }
        let section = unsafe { OwnedHandle::from_raw_handle(section) };
        let view = unsafe { MapViewOfFile(section.as_raw_handle(), FILE_MAP_READ, 0, 0, 0) };
        if view.Value.is_null() {
            return Err(io::Error::last_os_error());
        }
        Ok(Self(view))
    }
}

impl Drop for ImageView {
    fn drop(&mut self) {
        unsafe { UnmapViewOfFile(self.0) };
    }
}
