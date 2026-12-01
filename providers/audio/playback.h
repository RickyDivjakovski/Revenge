#pragma once

#include <windows.h>
#include <initializer_list>
#include <memory>

namespace revenge::audio {
inline constexpr UINT32 pcm_block_frames = 1920;

struct StreamFormat {
    UINT32 rate;
    UINT16 channels;
    bool floating;
    bool continuous;
    float gain = 1.f;
};

struct StreamClock {
    UINT64 played = 0;
    UINT64 retired = 0;
    UINT64 pcm_hash = 0;
    UINT32 underruns = 0;
    UINT32 buffered_blocks = 0;
};

// The worker owns all XAudio2 objects. Each stream has one producer and a
// bounded PCM ring. Stop/join that producer before destroying Playback.
class Playback {
public:
    Playback();
    ~Playback();
    Playback(const Playback&) = delete;
    Playback& operator=(const Playback&) = delete;

    HRESULT open(std::initializer_list<StreamFormat> formats, bool measure_pcm = false);
    // Copies complete frames. S_FALSE means backpressure and no frames accepted.
    HRESULT try_write(UINT stream, const void* samples, UINT32 frames, bool final_block = false);
    // An optional auto-reset notification for this stream's producer. Check
    // try_write and status after waking. Wait on a separate cancellation event.
    HANDLE space_event(UINT stream) const;
    StreamClock clock(UINT stream) const;
    HRESULT status() const;
    bool mmcss_active() const;
    UINT device_recoveries() const;
    // Reopen the default endpoint on the audio worker. Outstanding PCM is retained.
    void request_endpoint_reopen();

private:
    struct State;
    std::unique_ptr<State> state_;
};

// Shared by the producer and retirement diagnostics. No PCM inspection is
// performed on XAudio2's callback thread.
inline constexpr UINT64 pcm_hash_initial = 14695981039346656037ull;
UINT64 hash_pcm(UINT64 seed, const void* pcm, size_t bytes);
}
