#include <windows.h>
#include <mf_x/xapu.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include "mmcss.h"
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

extern "C" void* revenge_opus_open(UINT32 channels);
extern "C" void revenge_opus_close(void* decoder);
extern "C" int revenge_opus_reset(void* decoder);
extern "C" int revenge_opus_frames(const void* input, size_t bytes);
extern "C" int revenge_opus_decode(void* decoder, const void* input, size_t bytes, float* out, size_t samples);

namespace {
static_assert(sizeof(XApuConnectInputParameters) == 24 && sizeof(XApuConnectOutputParameters) == 16);
static_assert(alignof(XApuCommandId) == 1 && sizeof(XApuCommandId) == 24);
static_assert(sizeof(XApuDecodeConvertActivateCommand) == 56 && sizeof(XApuDecodeConvertCommand) == 64);
static_assert(alignof(XApuResult) == 1 && sizeof(XApuResult) == 80);

template<class T> bool has(T flags, T option) {
    return (static_cast<UINT32>(flags) & static_cast<UINT32>(option)) != 0;
}
struct Command {
    XApuCommandId id{};
    XApuDecodeConvertActivateCommand activation{};
    XApuDecodeConvertCommand process{};
};
struct Stream {
    std::unique_ptr<void, decltype(&revenge_opus_close)> decoder{nullptr, revenge_opus_close};
    UINT32 channels = 0;
    float* processing = nullptr;
    UINT32 processing_bytes = 0, input_frames = 0, output_frames = 0;
    double position = 0, start_pitch = 1, pitch = 1;
    bool saturated = false;
};

constexpr UINT32 pcm_input_capacity = 1920;
constexpr int filter_radius = 8;
constexpr UINT32 filter_phases = 64;

bool supported_pitch(float pitch) { return pitch >= 0.125f && pitch <= 8.f; }
bool overlaps(const void* first, size_t first_bytes, const void* second, size_t second_bytes) {
    if (!first_bytes || !second_bytes) return false;
    const auto a = reinterpret_cast<uintptr_t>(first);
    const auto b = reinterpret_cast<uintptr_t>(second);
    return a <= b ? b - a < first_bytes : a - b < second_bytes;
}

const std::array<float, filter_radius * 2>& pcm_filter(double pitch, double fraction) {
    using Phase = std::array<float, filter_radius * 2>;
    // Use the next lower cutoff for each pitch bin so downsampling suppresses aliases.
    static const auto table = [] {
        std::array<std::array<Phase, filter_phases>, 29> filters{};
        constexpr double pi = 3.14159265358979323846;
        for (size_t band = 0; band < filters.size(); ++band) {
            const double cutoff = 4.0 / (band + 4);
            for (UINT32 phase = 0; phase < filter_phases; ++phase) {
                auto& taps = filters[band][phase];
                double sum = 0;
                for (size_t i = 0; i < taps.size(); ++i) {
                    const double delta = static_cast<double>(i) - (filter_radius - 1) -
                        static_cast<double>(phase) / filter_phases;
                    const double angle = pi * delta;
                    const double sinc = delta ? std::sin(cutoff * angle) / angle : cutoff;
                    taps[i] = static_cast<float>(sinc * (0.5 + 0.5 * std::cos(angle / filter_radius)));
                    sum += taps[i];
                }
                for (float& tap : taps) tap = static_cast<float>(tap / sum);
            }
        }
        return filters;
    }();
    const size_t band = static_cast<size_t>(std::ceil((std::max)(1.0, pitch) * 4)) - 4;
    return table[band][static_cast<UINT32>(fraction * filter_phases)];
}

void reset_pcm(Stream& stream) {
    stream.input_frames = stream.output_frames = 0;
    stream.position = 0;
    stream.pitch = stream.start_pitch;
    stream.saturated = false;
}
struct Session {
    explicit Session(const XApuConnectInputParameters& config)
        : config(config), streams(config.maxStreamCount), outstanding(config.maxStreamCount) {}
    ~Session() { release_storage(); }

    void release_storage() {
        if (const HANDLE handle = std::exchange(event, nullptr)) CloseHandle(handle);
        if (void* const buffer = std::exchange(memory, nullptr)) VirtualFree(buffer, 0, MEM_RELEASE);
    }
    XApuConnectInputParameters config;
    void* memory = nullptr;
    HANDLE event = nullptr;
    std::vector<Stream> streams;
    std::vector<UINT32> outstanding;
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<Command> commands;
    std::vector<XApuResult> results;
    size_t next_command = 0;
    size_t command_count = 0;
    size_t next_result = 0;
    size_t result_count = 0;
    UINT32 submitted = 0;
    UINT32 completed = 0;
    bool stopping = false;
    std::thread worker;

    bool owns(const void* pointer, size_t bytes) const {
        auto begin = reinterpret_cast<uintptr_t>(memory);
        auto address = reinterpret_cast<uintptr_t>(pointer);
        return address >= begin && address % 16 == 0 && bytes % 16 == 0 &&
            address - begin <= config.baseDataLength && bytes <= config.baseDataLength - (address - begin);
    }

    bool converts() const { return config.processType != XApuProcessType::DecodeOpus; }
    bool decodes() const { return config.processType != XApuProcessType::ConvertPCM; }

    bool touches_processing(const void* data, size_t bytes) const {
        return std::any_of(streams.begin(), streams.end(), [&](const Stream& active) {
            return overlaps(data, bytes, active.processing, active.processing_bytes);
        });
    }

    HRESULT validate_conversion(const Stream& stream, const XApuDecodeConvertCommand& command, UINT32 frames) const {
        if (!supported_pitch(command.targetPitch) || !std::isfinite(command.pitchRampRate) || command.pitchRampRate < 0 ||
            touches_processing(command.inputData, command.inputDataLength) ||
            touches_processing(command.outputData, command.maxOutputDataLength)) return E_INVALIDARG;
        if (command.maxOutputDataLength < config.maxFrameCountPerOutput * stream.channels * sizeof(float) ||
            frames > pcm_input_capacity - stream.input_frames) return XAPU_E_BUFFER_TOO_SMALL;
        return S_OK;
    }

    void process_conversion(Stream& stream, const XApuDecodeConvertCommand& command, const float* source,
                            UINT32 frames, bool planar_input, XApuResult& result) {
        const UINT32 channels = stream.channels;
        const UINT32 maximum = config.maxFrameCountPerOutput;
        const bool flush = has(command.id.options, XApuCommandOptions::Flush);
        const bool planar_output = channels == 2 && has(config.options, XApuConnectOptions::DeinterleavedOutput);
        auto* input = stream.processing;
        auto* working_output = input + pcm_input_capacity * channels;
        auto* append = input + stream.input_frames * channels;
        if (planar_input) {
            for (UINT32 frame = 0; frame < frames; ++frame) {
                append[frame * 2] = source[frame];
                append[frame * 2 + 1] = source[frames + frame];
            }
        } else if (frames) {
            std::memcpy(append, source, frames * channels * sizeof(float));
        }
        stream.input_frames += frames;
        const UINT32 starting_frame = (std::min)(stream.input_frames, static_cast<UINT32>(stream.position));

        const auto available = [&] {
            return stream.position < stream.input_frames &&
                (flush || stream.position + filter_radius < stream.input_frames);
        };
        while (stream.output_frames < maximum && available()) {
            const int center = static_cast<int>(stream.position);
            const auto& taps = pcm_filter(stream.pitch, stream.position - center);
            double filtered[2]{};
            for (size_t i = 0; i < taps.size(); ++i) {
                const auto frame = std::clamp(center + static_cast<int>(i) - filter_radius + 1,
                    0, static_cast<int>(stream.input_frames) - 1);
                for (UINT32 channel = 0; channel < channels; ++channel)
                    filtered[channel] += static_cast<double>(input[frame * channels + channel]) * taps[i];
            }
            for (UINT32 channel = 0; channel < channels; ++channel) {
                const double value = filtered[channel];
                stream.saturated |= value < -1.0 || value > 1.0;
                working_output[stream.output_frames * channels + channel] = static_cast<float>(std::clamp(value, -1.0, 1.0));
            }
            ++stream.output_frames;
            stream.position += stream.pitch;
            const double ramp = command.pitchRampRate;
            stream.pitch += std::clamp(static_cast<double>(command.targetPitch) - stream.pitch, -ramp, ramp);
        }

        result.currentPitch = static_cast<float>(stream.pitch);
        result.state = available() ? XApuStateOptions::MoreOutputAvailable : XApuStateOptions::NeedMoreInput;
        if (stream.output_frames && (flush || stream.output_frames == maximum)) {
            auto* output = static_cast<float*>(command.outputData);
            result.outputFrameCount = stream.output_frames;
            result.outputDataLength = stream.output_frames * channels * sizeof(float);
            if (planar_output) {
                for (UINT32 frame = 0; frame < stream.output_frames; ++frame) {
                    output[frame] = working_output[frame * 2];
                    output[maximum + frame] = working_output[frame * 2 + 1];
                }
            } else {
                std::memcpy(output, working_output, result.outputDataLength);
            }
            result.state |= XApuStateOptions::OutputReady;
            if (stream.saturated) result.state |= XApuStateOptions::OutputSaturation;
            stream.output_frames = 0;
            stream.saturated = false;
        }
        const UINT32 center = static_cast<UINT32>(stream.position);
        if (decodes()) {
            const UINT32 converted = (std::min)(stream.input_frames, center);
            result.stateData = UINT64{stream.output_frames} | (UINT64{converted - starting_frame} << 16) |
                (UINT64{stream.input_frames - converted} << 48);
        }
        if (center > filter_radius) {
            const UINT32 used = (std::min)(center - filter_radius, stream.input_frames);
            stream.input_frames -= used;
            stream.position -= used;
            std::memmove(input, input + used * channels, stream.input_frames * channels * sizeof(float));
        }
    }

    HRESULT convert_pcm(Stream& stream, const XApuDecodeConvertCommand& command, XApuResult& result) {
        const bool planar = stream.channels == 2 && has(config.options, XApuConnectOptions::DeinterleavedInput);
        const UINT32 granularity = stream.channels == 2 && !planar ? 8 : 4;
        if (command.firstFrameIndex) return E_NOTIMPL;
        if (command.frameCount > 960 || command.frameCount % granularity ||
            (!command.frameCount && !has(command.id.options, XApuCommandOptions::Flush)) ||
            command.inputDataLength != command.frameCount * stream.channels * sizeof(float)) return E_INVALIDARG;
        const HRESULT status = validate_conversion(stream, command, command.frameCount);
        if (FAILED(status)) return status;
        const auto* source = static_cast<const float*>(command.inputData);
        const UINT32 samples = command.frameCount * stream.channels;
        if (samples && !std::all_of(source, source + samples, [](float value) { return std::isfinite(value); }))
            return E_INVALIDARG;
        process_conversion(stream, command, source, command.frameCount, planar, result);
        return S_OK;
    }

    HRESULT execute(const Command& command, XApuResult& result) {
        auto& stream = streams[command.id.streamIndex];
        switch (command.id.type) {
        case XApuCommandType::Activate:
            if (stream.channels) return XAPU_E_ALREADY_ACTIVE;
            if (converts()) {
                const auto& activate = command.activation;
                if (touches_processing(activate.processingBuffer, activate.processingBufferLength)) return E_INVALIDARG;
            }
            if (decodes()) {
                stream.decoder.reset(revenge_opus_open(command.activation.channelCount));
                if (!stream.decoder) return E_OUTOFMEMORY;
            }
            if (converts()) {
                const auto& activate = command.activation;
                stream.processing = static_cast<float*>(activate.processingBuffer);
                stream.processing_bytes = activate.processingBufferLength;
                stream.start_pitch = activate.startPitch;
                reset_pcm(stream);
            }
            stream.channels = command.activation.channelCount;
            return S_OK;
        case XApuCommandType::Deactivate:
            if (!stream.channels) return XAPU_E_INVALID_COMMAND;
            stream = {};
            return S_OK;
        case XApuCommandType::Reset:
            if (!stream.channels) return XAPU_E_INVALID_COMMAND;
            if (decodes() && !revenge_opus_reset(stream.decoder.get())) return XAPU_E_PROCESSING_ERROR;
            if (converts() && !has(command.id.options, XApuCommandOptions::Decoder)) reset_pcm(stream);
            return S_OK;
        case XApuCommandType::Process:
            break;
        default:
            return XAPU_E_INVALID_COMMAND;
        }
        if (!stream.channels) return XAPU_E_INVALID_COMMAND;
        const auto& input = command.process;
        result.inputData = input.inputData;
        result.inputDataLength = input.inputDataLength;
        result.outputData = input.outputData;
        if (!decodes()) return convert_pcm(stream, input, result);
        if (!input.inputDataLength) {
            if (!converts() || input.firstFrameIndex || input.frameCount ||
                !has(input.id.options, XApuCommandOptions::Flush)) return E_INVALIDARG;
            const HRESULT status = validate_conversion(stream, input, 0);
            if (FAILED(status)) return status;
            process_conversion(stream, input, nullptr, 0, false, result);
            return S_OK;
        }
        const int frame_count = revenge_opus_frames(input.inputData, input.inputDataLength);
        if (frame_count < 0) return XAPU_E_BAD_OPUS_PACKET;
        const UINT32 start = input.firstFrameIndex;
        if (start > static_cast<UINT32>(frame_count)) return E_INVALIDARG;
        const UINT32 available = static_cast<UINT32>(frame_count) - start;
        const UINT32 frames = std::min(input.frameCount, available);
        const UINT32 bytes = frames * stream.channels * sizeof(float);
        if (converts()) {
            const HRESULT status = validate_conversion(stream, input, frames);
            if (FAILED(status)) return status;
        } else if (bytes > input.maxOutputDataLength) return XAPU_E_BUFFER_TOO_SMALL;
        std::array<float, 1920> pcm{};
        if (revenge_opus_decode(stream.decoder.get(), input.inputData, input.inputDataLength,
            pcm.data(), 960 * stream.channels) != frame_count) return XAPU_E_BAD_OPUS_PACKET;
        if (converts()) {
            process_conversion(stream, input, pcm.data() + start * stream.channels, frames, false, result);
            return S_OK;
        }
        auto* out = static_cast<float*>(input.outputData);
        if (stream.channels == 2 && has(config.options, XApuConnectOptions::DeinterleavedOutput)) {
            for (UINT32 i = 0; i < frames; ++i) {
                out[i] = pcm[(start + i) * 2];
                out[i + frames] = pcm[(start + i) * 2 + 1];
            }
        } else {
            std::memcpy(out, pcm.data() + start * stream.channels, bytes);
        }
        result.outputFrameCount = frames;
        result.outputDataLength = bytes;
        return S_OK;
    }

    void run() {
        SetThreadDescription(GetCurrentThread(), L"Revenge XApu decode");
        revenge::audio::MultimediaThread scheduling(false);
        std::unique_lock lock(mutex);
        for (;;) {
            wake.wait(lock, [&] { return stopping || command_count != 0; });
            if (stopping) return;
            Command command = commands[next_command];
            next_command = (next_command + 1) % commands.size();
            --command_count;
            lock.unlock();
            const auto start = std::chrono::steady_clock::now();
            XApuResult result{};
            result.id = command.id;
            result.errorCode = execute(command, result);
            result.totalExecutionTime = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start).count();
            lock.lock();
            results[(next_result + result_count) % results.size()] = result;
            ++result_count;
            ++completed;
            if (event && has(command.id.options, XApuCommandOptions::SignalOnCompletion)) SetEvent(event);
        }
    }
};

std::mutex registry_mutex;
std::unordered_map<XApuHandle, std::shared_ptr<Session>> sessions;
uintptr_t next_handle = 1;

std::shared_ptr<Session> find(XApuHandle handle) {
    std::lock_guard lock(registry_mutex);
    const auto entry = sessions.find(handle);
    return entry == sessions.end() ? nullptr : entry->second;
}
}

STDAPI XApuConnect(XApuConnectInputParameters* config, XApuConnectOutputParameters* out, XApuHandle* handle) {
    if (!out || !handle) return E_POINTER;
    *out = {};
    *handle = nullptr;
    if (!config) return E_POINTER;
    const bool pcm = config->processType == XApuProcessType::ConvertPCM;
    const bool convert = pcm || config->processType == XApuProcessType::DecodeConvertOpus;
    if (!convert && config->processType != XApuProcessType::DecodeOpus) return E_NOTIMPL;
    const UINT32 supported = static_cast<UINT32>(XApuConnectOptions::DeinterleavedOutput) |
        static_cast<UINT32>(XApuConnectOptions::EnableResultReadyEvent) |
        (pcm ? static_cast<UINT32>(XApuConnectOptions::DeinterleavedInput) : 0u);
    if (static_cast<UINT32>(config->options) & ~supported) return E_NOTIMPL;
    constexpr UINT32 output_sizes[]{256, 480, 512, 960, 1024};
    const bool valid_output = convert ? std::find(std::begin(output_sizes), std::end(output_sizes), config->maxFrameCountPerOutput) !=
        std::end(output_sizes) : config->maxFrameCountPerOutput == 0;
    if (!config->maxStreamCount || config->maxStreamCount > 500 || !config->baseDataLength ||
        !config->maxQueuedCommandsPerStream || config->maxQueuedCommandsPerStream > 16 ||
        !valid_output) return E_INVALIDARG;
    try {
        auto session = std::make_shared<Session>(*config);
        const size_t capacity = static_cast<size_t>(config->maxStreamCount) * config->maxQueuedCommandsPerStream;
        session->commands.resize(capacity);
        session->results.resize(capacity);
        session->memory = VirtualAlloc(nullptr, config->baseDataLength, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!session->memory) return HRESULT_FROM_WIN32(GetLastError());
        if (has(config->options, XApuConnectOptions::EnableResultReadyEvent)) {
            session->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (!session->event) return HRESULT_FROM_WIN32(GetLastError());
        }
        std::lock_guard lock(registry_mutex);
        if (!next_handle) return E_OUTOFMEMORY;
        auto key = reinterpret_cast<XApuHandle>(next_handle++);
        sessions.emplace(key, session);
        try { session->worker = std::thread([session] { session->run(); }); }
        catch (...) { sessions.erase(key); throw; }
        *out = {session->memory, session->event};
        *handle = key;
        return S_OK;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    catch (const std::system_error&) { return E_FAIL; }
}

STDAPI XApuDisconnect(XApuHandle handle) {
    std::shared_ptr<Session> session;
    {
        std::lock_guard lock(registry_mutex);
        const auto entry = sessions.find(handle);
        if (entry == sessions.end()) return E_INVALIDARG;
        session = std::move(entry->second);
        sessions.erase(entry);
    }
    bool pending;
    {
        std::lock_guard lock(session->mutex);
        pending = session->submitted != session->completed;
        session->stopping = true;
        session->wake.notify_one();
    }
    session->worker.join();
    session->release_storage();
    return pending ? XAPU_E_PENDING_RESULTS : S_OK;
}

STDAPI XApuEnqueueCommand(XApuHandle handle, XApuCommandId* id, UINT32* total) {
    auto session = find(handle);
    if (!session || !id) return E_INVALIDARG;
    std::lock_guard lock(session->mutex);
    if (session->stopping) return E_INVALIDARG;
    if (id->streamIndex >= session->config.maxStreamCount) return XAPU_E_INVALID_STREAM_INDEX;
    auto supported = XApuCommandOptions::SignalOnCompletion;
    if (session->converts() && id->type == XApuCommandType::Process) supported |= XApuCommandOptions::Flush;
    if (session->converts() && session->decodes() && id->type == XApuCommandType::Reset) supported |= XApuCommandOptions::Decoder;
    if (static_cast<UINT32>(id->options) & ~static_cast<UINT32>(supported)) {
        return E_NOTIMPL;
    }
    if (has(id->options, XApuCommandOptions::SignalOnCompletion) && !session->event) return E_INVALIDARG;
    Command command{};
    command.id = *id;
    switch (id->type) {
    case XApuCommandType::Activate:
        command.activation = *reinterpret_cast<XApuDecodeConvertActivateCommand*>(id);
        if (command.activation.channelCount < 1 || command.activation.channelCount > 2 ||
            command.activation.initializeData || command.activation.initializeDataLength) return E_INVALIDARG;
        if (session->converts()) {
            const auto& activation = command.activation;
            const auto required_bytes = (pcm_input_capacity + session->config.maxFrameCountPerOutput) *
                activation.channelCount * sizeof(float);
            if (!supported_pitch(activation.startPitch) || activation.processingBufferLength < required_bytes ||
                !session->owns(activation.processingBuffer, activation.processingBufferLength)) return E_INVALIDARG;
        } else if (command.activation.processingBuffer || command.activation.processingBufferLength) return E_INVALIDARG;
        break;
    case XApuCommandType::Process:
        command.process = *reinterpret_cast<XApuDecodeConvertCommand*>(id);
        if ((session->decodes() && command.process.inputDataLength > 1280) ||
            (!session->converts() && !command.process.inputDataLength) ||
            (command.process.inputDataLength && !session->owns(command.process.inputData, command.process.inputDataLength)) ||
            !session->owns(command.process.outputData, command.process.maxOutputDataLength)) return E_INVALIDARG;
        break;
    case XApuCommandType::Reset:
    case XApuCommandType::Deactivate:
        break;
    default:
        return XAPU_E_INVALID_COMMAND;
    }
    auto& count = session->outstanding[command.id.streamIndex];
    if (count >= session->config.maxQueuedCommandsPerStream) return XAPU_E_QUEUE_FULL;
    // Outstanding counts bound the queued, executing and unread commands together.
    session->commands[(session->next_command + session->command_count) % session->commands.size()] = command;
    ++session->command_count;
    ++count;
    ++session->submitted;
    if (total) *total = session->submitted;
    session->wake.notify_one();
    return S_OK;
}

STDAPI XApuDequeueResult(XApuHandle handle, XApuResult* result) {
    auto session = find(handle);
    if (!session || !result) return E_INVALIDARG;
    std::lock_guard lock(session->mutex);
    if (session->stopping) return E_INVALIDARG;
    if (!session->result_count) return XAPU_E_PENDING_RESULTS;
    *result = session->results[session->next_result];
    session->next_result = (session->next_result + 1) % session->results.size();
    --session->result_count;
    --session->outstanding[result->id.streamIndex];
    return S_OK;
}

STDAPI_(UINT32) XApuGetResultCount(XApuHandle handle, UINT32* total) {
    auto session = find(handle);
    if (!session) { if (total) *total = 0; return 0; }
    std::lock_guard lock(session->mutex);
    if (session->stopping) { if (total) *total = 0; return 0; }
    if (total) *total = session->completed;
    return static_cast<UINT32>(session->result_count);
}
