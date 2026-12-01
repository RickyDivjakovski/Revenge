//! Read-only Windows overlapped file access for uncompressed asset ranges.

use crate::memory::CpuAllocation;
use std::fs::{File, OpenOptions};
use std::io;
use std::os::windows::fs::OpenOptionsExt;
use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
use std::path::Path;
use std::ptr;
use std::sync::Arc;
use windows_sys::Win32::Foundation::{ERROR_HANDLE_EOF, ERROR_IO_PENDING};
use windows_sys::Win32::Storage::FileSystem::{ReadFile, FILE_FLAG_OVERLAPPED};
use windows_sys::Win32::System::Threading::CreateEventW;
use windows_sys::Win32::System::IO::{CancelIoEx, GetOverlappedResult, OVERLAPPED};

pub struct AssetFile(Arc<File>);

impl AssetFile {
    pub fn open(path: impl AsRef<Path>) -> io::Result<Self> {
        let file = OpenOptions::new()
            .read(true)
            .custom_flags(FILE_FLAG_OVERLAPPED)
            .open(path)?;
        Ok(Self(Arc::new(file)))
    }

    pub fn read(&self, offset: u64, size: usize) -> io::Result<PendingRead> {
        let bytes = u32::try_from(size).map_err(|_| invalid_range())?;
        if size == 0 || offset.checked_add(u64::from(bytes)).is_none() {
            return Err(invalid_range());
        }
        let buffer = CpuAllocation::new(size, 64)?;
        let event = unsafe { CreateEventW(ptr::null(), 1, 0, ptr::null()) };
        if event.is_null() {
            return Err(io::Error::last_os_error());
        }
        let event = unsafe { OwnedHandle::from_raw_handle(event) };
        let mut operation = Box::new(OVERLAPPED::default());
        operation.hEvent = event.as_raw_handle();
        operation.Anonymous.Anonymous.Offset = offset as u32;
        operation.Anonymous.Anonymous.OffsetHigh = (offset >> 32) as u32;
        let complete = unsafe {
            ReadFile(
                self.0.as_raw_handle(),
                buffer.as_ptr(),
                bytes,
                ptr::null_mut(),
                &mut *operation,
            )
        };
        if complete == 0 {
            let error = io::Error::last_os_error();
            if error.raw_os_error() == Some(ERROR_HANDLE_EOF as i32) {
                return Err(io::Error::new(
                    io::ErrorKind::UnexpectedEof,
                    "asset range begins at EOF",
                ));
            }
            if error.raw_os_error() != Some(ERROR_IO_PENDING as i32) {
                return Err(error);
            }
        }
        Ok(PendingRead {
            file: Arc::clone(&self.0),
            operation,
            _event: event,
            buffer: Some(buffer),
            completed: false,
        })
    }
}

pub struct PendingRead {
    file: Arc<File>,
    operation: Box<OVERLAPPED>,
    _event: OwnedHandle,
    buffer: Option<CpuAllocation>,
    completed: bool,
}

impl PendingRead {
    pub fn wait(mut self) -> io::Result<CpuAllocation> {
        let bytes = self.complete()?;
        let buffer = self.buffer.take().expect("read owns its buffer");
        if bytes as usize != buffer.as_slice().len() {
            return Err(io::Error::new(
                io::ErrorKind::UnexpectedEof,
                "asset range extends beyond EOF",
            ));
        }
        Ok(buffer)
    }

    fn complete(&mut self) -> io::Result<u32> {
        let mut bytes = 0;
        let result = unsafe {
            GetOverlappedResult(self.file.as_raw_handle(), &*self.operation, &mut bytes, 1)
        };
        // The event and file handle are kept alive and this waits for the
        // operation to complete or abort before any of its storage is freed.
        self.completed = true;
        if result == 0 {
            let error = io::Error::last_os_error();
            if error.raw_os_error() == Some(ERROR_HANDLE_EOF as i32) {
                return Err(io::Error::new(
                    io::ErrorKind::UnexpectedEof,
                    "asset range begins at EOF",
                ));
            }
            return Err(error);
        }
        Ok(bytes)
    }
}

impl Drop for PendingRead {
    fn drop(&mut self) {
        if !self.completed {
            unsafe { CancelIoEx(self.file.as_raw_handle(), &*self.operation) };
            let _ = self.complete();
        }
    }
}

fn invalid_range() -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, "invalid asset byte range")
}
