#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct XMemSnapshot {
    pub heap_bytes: usize,
    pub heap_peak_bytes: usize,
    pub heap_allocations: usize,
    pub heap_created: usize,
    pub heap_released: usize,
    pub backing_pages: usize,
    pub peak_backing_pages: usize,
    pub reserved_alias_slots: usize,
    pub mapped_alias_slots: usize,
}
