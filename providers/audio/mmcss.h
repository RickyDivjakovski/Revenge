#pragma once

#include <windows.h>
#include <avrt.h>

namespace revenge::audio {
class MultimediaThread {
public:
    explicit MultimediaThread(bool playback) {
        DWORD task = 0;
        if (playback) handle_ = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        if (!handle_) {
            task = 0;
            handle_ = AvSetMmThreadCharacteristicsW(L"Audio", &task);
        }
        if (handle_ && playback) AvSetMmThreadPriority(handle_, AVRT_PRIORITY_HIGH);
    }
    ~MultimediaThread() { if (handle_) AvRevertMmThreadCharacteristics(handle_); }
    MultimediaThread(const MultimediaThread&) = delete;
    MultimediaThread& operator=(const MultimediaThread&) = delete;
    bool active() const { return handle_ != nullptr; }

private:
    HANDLE handle_ = nullptr;
};
}
