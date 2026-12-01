use opus_pure::{packet, OpusDecoder};

#[no_mangle]
pub extern "C" fn revenge_opus_open(channels: u32) -> *mut OpusDecoder {
    OpusDecoder::new(48_000, channels as usize)
        .map(|decoder| Box::into_raw(Box::new(decoder)))
        .unwrap_or(std::ptr::null_mut())
}

#[no_mangle]
pub unsafe extern "C" fn revenge_opus_close(decoder: *mut OpusDecoder) {
    if !decoder.is_null() {
        drop(unsafe { Box::from_raw(decoder) });
    }
}

#[no_mangle]
pub unsafe extern "C" fn revenge_opus_reset(decoder: *mut OpusDecoder) -> i32 {
    i32::from(unsafe { &mut *decoder }.reset_state().is_ok())
}

#[no_mangle]
pub unsafe extern "C" fn revenge_opus_frames(input: *const u8, input_bytes: usize) -> i32 {
    let input = unsafe { std::slice::from_raw_parts(input, input_bytes) };
    match packet::samples_48k(input) {
        Ok(frames @ (120 | 240 | 480 | 960)) => frames as i32,
        _ => -1,
    }
}

#[no_mangle]
pub unsafe extern "C" fn revenge_opus_decode(
    decoder: *mut OpusDecoder,
    input: *const u8,
    input_bytes: usize,
    output: *mut f32,
    output_samples: usize,
) -> i32 {
    let input = unsafe { std::slice::from_raw_parts(input, input_bytes) };
    let output = unsafe { std::slice::from_raw_parts_mut(output, output_samples) };
    unsafe { &mut *decoder }
        .decode(input, 960, output)
        .map_or(-1, |frames| frames as i32)
}

