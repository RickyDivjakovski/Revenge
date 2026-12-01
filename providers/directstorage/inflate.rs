use miniz_oxide::inflate::{
    core::{decompress, inflate_flags, DecompressorOxide},
    TINFLStatus,
};

#[path = "../audio/opus.rs"]
mod opus;

/// Expands one RFC 1950 stream into a buffer of exactly the requested size.
///
/// # Safety
/// The input and output must be valid, nonoverlapping buffers of the given sizes.
#[no_mangle]
pub unsafe extern "C" fn revenge_inflate_zlib(
    input: *const u8,
    input_size: usize,
    output: *mut u8,
    output_size: usize,
) -> u32 {
    let input = unsafe { std::slice::from_raw_parts(input, input_size) };
    let output = unsafe { std::slice::from_raw_parts_mut(output, output_size) };
    let (status, read, written) = decompress(
        &mut DecompressorOxide::new(),
        input,
        output,
        0,
        inflate_flags::TINFL_FLAG_PARSE_ZLIB_HEADER
            | inflate_flags::TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF,
    );
    match status {
        TINFLStatus::Done if read == input_size && written == output_size => 0,
        TINFLStatus::Adler32Mismatch => 2,
        _ => 1,
    }
}
