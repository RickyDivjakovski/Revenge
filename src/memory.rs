//! Aligned, owned CPU storage shared by the native providers and asset I/O.

use std::alloc::{alloc_zeroed, dealloc, Layout};
use std::io;
use std::ptr::NonNull;

pub struct CpuAllocation {
    data: NonNull<u8>,
    layout: Layout,
    len: usize,
}

impl CpuAllocation {
    pub fn new(len: usize, alignment: usize) -> io::Result<Self> {
        let layout = Layout::from_size_align(len.max(1), alignment).map_err(|_| {
            io::Error::new(io::ErrorKind::InvalidInput, "invalid CPU allocation layout")
        })?;
        let data = NonNull::new(unsafe { alloc_zeroed(layout) })
            .ok_or_else(|| io::Error::new(io::ErrorKind::OutOfMemory, "CPU allocation failed"))?;
        Ok(Self { data, layout, len })
    }

    pub fn as_ptr(&self) -> *mut u8 {
        self.data.as_ptr()
    }

    pub fn allocated_bytes(&self) -> usize {
        self.layout.size()
    }

    pub fn as_slice(&self) -> &[u8] {
        // The allocation is initialized; callers with a raw pointer must obey
        // Rust's aliasing rules while this reference is live.
        unsafe { std::slice::from_raw_parts(self.data.as_ptr(), self.len) }
    }

    pub fn as_mut_slice(&mut self) -> &mut [u8] {
        unsafe { std::slice::from_raw_parts_mut(self.data.as_ptr(), self.len) }
    }
}

// The allocation has unique ownership and the system allocator can free it on
// any thread. Access through an escaped raw pointer remains the caller's duty.
unsafe impl Send for CpuAllocation {}

impl Drop for CpuAllocation {
    fn drop(&mut self) {
        unsafe { dealloc(self.data.as_ptr(), self.layout) };
    }
}
