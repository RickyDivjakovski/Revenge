#include "playback.h"
#include "mmcss.h"

#include <xaudio2.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <system_error>
#include <thread>

namespace revenge::audio {
namespace {
constexpr UINT32 ring_size = 16;
constexpr UINT32 min_depth = 4;
constexpr UINT32 max_depth = 8;
constexpr UINT32 max_streams = 4;
constexpr UINT32 max_block_bytes = pcm_block_frames * 2 * sizeof(float);
static_assert(std::atomic<UINT64>::is_always_lock_free);

struct Event {
    HANDLE handle = nullptr;
    HRESULT open() {
        handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return handle ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    }
    ~Event() { if (handle) CloseHandle(handle); }
};

struct Slot {
    std::array<BYTE, max_block_bytes> pcm;
    UINT32 frames;
    bool last;
};

struct Stream final : IXAudio2VoiceCallback {
    StreamFormat format{};
    std::array<Slot, ring_size> slots;
    Event space;
    HANDLE wake = nullptr;
    std::atomic<HRESULT>* device_error = nullptr;
    std::atomic<UINT64> published{0}, completed{0}, reclaimed{0};
    std::atomic<UINT64> played{0}, retired{0}, hash{pcm_hash_initial};
    std::atomic<UINT32> underruns{0}, depth{min_depth};
    std::atomic<bool> monitor{false}, closing_voice{false};
    // Producer-only, callback-only, and playback-worker-only state respectively.
    bool sealed = false;
    bool starved = false;
    IXAudio2SourceVoice* voice = nullptr;
    UINT64 submitted = 0, epoch_start = 0, last_adapt = 0;
    UINT32 seen_underruns = 0, resume_frames = 0;
    bool started = false, final_submitted = false;

    UINT32 frame_bytes() const { return format.channels * (format.floating ? sizeof(float) : sizeof(INT16)); }

    void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32 bytes) override {
        const bool needs_pcm = bytes != 0 && monitor.load(std::memory_order_relaxed);
        if (needs_pcm && !starved) underruns.fetch_add(1, std::memory_order_relaxed);
        starved = needs_pcm;
    }
    void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnStreamEnd() override {}
    void STDMETHODCALLTYPE OnBufferStart(void*) override {}
    void STDMETHODCALLTYPE OnBufferEnd(void*) override {
        if (closing_voice.load(std::memory_order_relaxed)) return;
        completed.fetch_add(1, std::memory_order_release);
        SetEvent(wake);
    }
    void STDMETHODCALLTYPE OnLoopEnd(void*) override {}
    void STDMETHODCALLTYPE OnVoiceError(void*, HRESULT error) override {
        if (closing_voice.load(std::memory_order_relaxed)) return;
        device_error->store(error, std::memory_order_release);
        SetEvent(wake);
    }
};
}

UINT64 hash_pcm(UINT64 seed, const void* pcm, size_t bytes) {
    const auto* data = static_cast<const BYTE*>(pcm);
    for (size_t i = 0; i < bytes; ++i) seed = (seed ^ data[i]) * 1099511628211ull;
    return seed;
}

struct Playback::State final : IXAudio2EngineCallback {
    std::array<Stream, max_streams> streams;
    Event wake, ready;
    std::thread worker;
    std::atomic<HRESULT> result{E_PENDING}, device_error{S_OK};
    std::atomic<bool> stopping{false}, mmcss{false}, reopen{false};
    std::atomic<UINT> recoveries{0};
    UINT count = 0;
    bool measure_pcm = false;
    Microsoft::WRL::ComPtr<IXAudio2> engine;
    IXAudio2MasteringVoice* master = nullptr;
    bool registered = false;

    ~State() {
        if (!worker.joinable()) return;
        stopping.store(true, std::memory_order_release);
        SetEvent(wake.handle);
        worker.join();
    }

    void STDMETHODCALLTYPE OnProcessingPassStart() override {}
    void STDMETHODCALLTYPE OnProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnCriticalError(HRESULT error) override {
        device_error.store(error, std::memory_order_release);
        SetEvent(wake.handle);
    }

    void account(Stream& stream) {
        const UINT64 complete = stream.completed.load(std::memory_order_acquire);
        UINT64 reclaimed = stream.reclaimed.load(std::memory_order_relaxed);
        if (complete == reclaimed) return;
        UINT64 frames = stream.retired.load(std::memory_order_relaxed);
        UINT64 check = stream.hash.load(std::memory_order_relaxed);
        for (; reclaimed < complete; ++reclaimed) {
            const auto& slot = stream.slots[reclaimed % ring_size];
            frames += slot.frames;
            if (measure_pcm) check = hash_pcm(check, slot.pcm.data(), slot.frames * stream.frame_bytes());
        }
        stream.hash.store(check, std::memory_order_relaxed);
        stream.retired.store(frames, std::memory_order_release);
        stream.reclaimed.store(reclaimed, std::memory_order_release);
        SetEvent(stream.space.handle);
    }

    HRESULT create_endpoint() {
        HRESULT hr = XAudio2Create(&engine, 0, XAUDIO2_DEFAULT_PROCESSOR);
        if (FAILED(hr)) return hr;
        hr = engine->RegisterForCallbacks(this);
        if (FAILED(hr)) return hr;
        registered = true;
        hr = engine->CreateMasteringVoice(&master);
        if (FAILED(hr)) return hr;
        for (UINT i = 0; i < count; ++i) {
            auto& stream = streams[i];
            stream.starved = false;
            stream.closing_voice.store(false, std::memory_order_relaxed);
            const auto& format = stream.format;
            const auto align = static_cast<WORD>(stream.frame_bytes());
            const WAVEFORMATEX native{static_cast<WORD>(format.floating ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM),
                format.channels, format.rate, format.rate * align, align,
                static_cast<WORD>(8 * align / format.channels), 0};
            hr = engine->CreateSourceVoice(&stream.voice, &native, XAUDIO2_VOICE_NOPITCH, 1.f, &stream);
            if (FAILED(hr)) return hr;
            hr = stream.voice->SetVolume(format.gain);
            if (FAILED(hr)) return hr;
        }
        return engine->StartEngine();
    }

    void close_endpoint() {
        for (UINT i = 0; i < count; ++i) {
            auto& stream = streams[i];
            stream.monitor.store(false, std::memory_order_relaxed);
            stream.closing_voice.store(true, std::memory_order_relaxed);
            if (stream.voice) {
                stream.voice->DestroyVoice(); // Joins native callbacks before releasing the ring.
                stream.voice = nullptr;
            }
            account(stream);
            stream.submitted = stream.reclaimed.load(std::memory_order_relaxed);
            stream.epoch_start = stream.retired.load(std::memory_order_relaxed);
            stream.resume_frames = 0;
            if (stream.format.continuous && stream.submitted < stream.published.load(std::memory_order_acquire)) {
                const auto sampled = stream.played.load(std::memory_order_relaxed);
                const auto played_in_first = (std::max)(sampled, stream.epoch_start) - stream.epoch_start;
                const auto frames = stream.slots[stream.submitted % ring_size].frames;
                // Only resume from a sampled position inside the oldest pending
                // block. Retire it normally when the new voice consumes its end.
                stream.resume_frames = static_cast<UINT32>((std::min)(played_in_first, UINT64{frames - 1}));
            }
            stream.started = stream.final_submitted = false;
        }
        if (master) {
            master->DestroyVoice();
            master = nullptr;
        }
        if (registered) {
            engine->UnregisterForCallbacks(this);
            registered = false;
        }
        engine.Reset();
    }

    HRESULT process(Stream& stream, bool& ticking) {
        account(stream);
        const UINT64 retired = stream.retired.load(std::memory_order_relaxed);
        UINT64 now_played = retired;
        const UINT64 written = stream.published.load(std::memory_order_acquire);
        const UINT64 complete = stream.reclaimed.load(std::memory_order_relaxed);
        if (stream.started && stream.format.continuous && !(stream.final_submitted && complete == written)) {
            XAUDIO2_VOICE_STATE state{};
            stream.voice->GetState(&state);
            now_played = (std::max)(retired, stream.epoch_start + state.SamplesPlayed);
            ticking = true;
        }
        stream.played.store((std::max)(now_played, stream.played.load(std::memory_order_relaxed)),
            std::memory_order_release);
        auto depth = stream.depth.load(std::memory_order_relaxed);
        const auto underruns = stream.underruns.load(std::memory_order_relaxed);
        if (underruns != stream.seen_underruns) {
            depth = (std::min)(depth + 1, max_depth);
            stream.seen_underruns = underruns;
            stream.last_adapt = complete;
        } else if (depth > min_depth && complete - stream.last_adapt >= 256) {
            --depth;
            stream.last_adapt = complete;
        }
        stream.depth.store(depth, std::memory_order_relaxed);
        // Keep the source voice started during starvation. A new submission
        // resumes at the same rate, with the larger buffer target after a gap.
        const UINT32 limit = stream.format.continuous ? depth : 2;
        for (; stream.submitted < written && stream.submitted - complete < limit; ++stream.submitted) {
            const auto& slot = stream.slots[stream.submitted % ring_size];
            XAUDIO2_BUFFER buffer{};
            buffer.AudioBytes = slot.frames * stream.frame_bytes();
            buffer.pAudioData = slot.pcm.data();
            buffer.PlayBegin = stream.resume_frames;
            buffer.PlayLength = slot.frames - stream.resume_frames;
            if (slot.last || !stream.format.continuous) buffer.Flags = XAUDIO2_END_OF_STREAM;
            if (slot.last) stream.monitor.store(false, std::memory_order_relaxed);
            const HRESULT hr = stream.voice->SubmitSourceBuffer(&buffer);
            if (FAILED(hr)) return hr;
            stream.epoch_start += stream.resume_frames;
            stream.resume_frames = 0;
            stream.final_submitted |= slot.last;
        }
        if (!stream.started && stream.submitted != complete &&
            (!stream.format.continuous || stream.submitted - complete >= limit || stream.final_submitted)) {
            stream.monitor.store(stream.format.continuous && !stream.final_submitted, std::memory_order_relaxed);
            const HRESULT hr = stream.voice->Start();
            if (FAILED(hr)) return hr;
            stream.started = true;
        }
        return S_OK;
    }

    HRESULT reopen_endpoint() {
        close_endpoint();
        HRESULT hr = E_FAIL;
        for (UINT attempt = 0; attempt < 6 && !stopping.load(std::memory_order_acquire); ++attempt) {
            device_error.store(S_OK, std::memory_order_relaxed);
            hr = create_endpoint();
            if (SUCCEEDED(hr)) {
                recoveries.fetch_add(1, std::memory_order_release);
                return hr;
            }
            close_endpoint();
            const ULONGLONG deadline = GetTickCount64() + 200;
            while (!stopping.load(std::memory_order_acquire)) {
                const auto now = GetTickCount64();
                if (now >= deadline) break;
                WaitForSingleObject(wake.handle, static_cast<DWORD>(deadline - now));
            }
        }
        return hr;
    }

    void run() {
        SetThreadDescription(GetCurrentThread(), L"Revenge XAudio2 playback");
        MultimediaThread scheduling(true);
        mmcss.store(scheduling.active(), std::memory_order_relaxed);
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        HRESULT hr = SUCCEEDED(com) ? create_endpoint() : com;
        result.store(hr, std::memory_order_release);
        SetEvent(ready.handle);
        UINT recent_failures = 0;
        ULONGLONG last_failure = 0;
        while (SUCCEEDED(hr) && !stopping.load(std::memory_order_acquire)) {
            const bool requested = reopen.exchange(false, std::memory_order_acq_rel);
            hr = device_error.exchange(S_OK, std::memory_order_acq_rel);
            bool ticking = false;
            if (!requested) for (UINT i = 0; i < count && SUCCEEDED(hr); ++i) hr = process(streams[i], ticking);
            if (requested || FAILED(hr)) {
                if (FAILED(hr)) {
                    const auto now = GetTickCount64();
                    if (now - last_failure > 2000) recent_failures = 0;
                    if (++recent_failures > 4) break;
                    last_failure = now;
                }
                hr = reopen_endpoint();
                continue;
            }
            WaitForSingleObject(wake.handle, ticking ? 10 : INFINITE);
        }
        close_endpoint();
        if (FAILED(hr)) result.store(hr, std::memory_order_release);
        for (UINT i = 0; i < count; ++i) SetEvent(streams[i].space.handle);
        if (SUCCEEDED(com)) CoUninitialize();
    }
};

Playback::Playback() = default;
Playback::~Playback() = default;

HRESULT Playback::open(std::initializer_list<StreamFormat> formats, bool measure_pcm) {
    if (state_ || !formats.size() || formats.size() > max_streams) return E_INVALIDARG;
    try {
        auto state = std::make_unique<State>();
        HRESULT hr = state->wake.open();
        if (SUCCEEDED(hr)) hr = state->ready.open();
        if (FAILED(hr)) return hr;
        for (const auto& format : formats) {
            if (!format.channels || format.channels > 2 || format.rate < 8000 || format.rate > 192000 ||
                !(format.gain >= 0.f && format.gain <= 1.f)) return E_INVALIDARG;
            auto& stream = state->streams[state->count++];
            stream.format = format;
            stream.wake = state->wake.handle;
            stream.device_error = &state->device_error;
            hr = stream.space.open();
            if (FAILED(hr)) return hr;
        }
        state->measure_pcm = measure_pcm;
        state->worker = std::thread([worker = state.get()] { worker->run(); });
        const auto waited = WaitForSingleObject(state->ready.handle, 5000);
        if (waited != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(waited == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError());
        hr = state->result.load(std::memory_order_acquire);
        if (FAILED(hr)) return hr;
        state_ = std::move(state);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (const std::system_error&) {
        return E_FAIL;
    }
}

HRESULT Playback::try_write(UINT index, const void* samples, UINT32 frames, bool final_block) {
    if (!state_ || index >= state_->count || !samples || !frames || frames > pcm_block_frames) return E_INVALIDARG;
    const HRESULT hr = status();
    if (FAILED(hr)) return hr;
    auto& stream = state_->streams[index];
    if (stream.sealed || (final_block && !stream.format.continuous)) return E_INVALIDARG;
    const UINT64 written = stream.published.load(std::memory_order_relaxed);
    if (written - stream.reclaimed.load(std::memory_order_acquire) == ring_size) return S_FALSE;
    auto& slot = stream.slots[written % ring_size];
    std::memcpy(slot.pcm.data(), samples, frames * stream.frame_bytes());
    slot.frames = frames;
    slot.last = final_block;
    stream.sealed = final_block;
    stream.published.store(written + 1, std::memory_order_release);
    SetEvent(state_->wake.handle);
    return S_OK;
}

HANDLE Playback::space_event(UINT stream) const {
    return state_ && stream < state_->count ? state_->streams[stream].space.handle : nullptr;
}

StreamClock Playback::clock(UINT index) const {
    if (!state_ || index >= state_->count) return {};
    const auto& stream = state_->streams[index];
    const auto retired = stream.retired.load(std::memory_order_acquire);
    return {(std::max)(retired, stream.played.load(std::memory_order_acquire)), retired,
        stream.hash.load(std::memory_order_relaxed), stream.underruns.load(std::memory_order_relaxed),
        stream.depth.load(std::memory_order_relaxed)};
}

HRESULT Playback::status() const { return state_ ? state_->result.load(std::memory_order_acquire) : E_UNEXPECTED; }
bool Playback::mmcss_active() const { return state_ && state_->mmcss.load(std::memory_order_acquire); }
UINT Playback::device_recoveries() const { return state_ ? state_->recoveries.load(std::memory_order_acquire) : 0; }
void Playback::request_endpoint_reopen() {
    if (!state_) return;
    state_->reopen.store(true, std::memory_order_release);
    SetEvent(state_->wake.handle);
}
}
