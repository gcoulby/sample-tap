#pragma once
// Live status the driver publishes in shared memory for the settings window.
// The audio thread only ever stores to the atomics.
#include <windows.h>
#include <atomic>
#include "config.h"

inline const wchar_t* statusName() {
    static const std::wstring name = L"Local\\SampleTap.Status.2" + testSuffix();
    return name.c_str();
}

enum : unsigned { kOutputChosen, kOutputFellBack, kOutputLost };  // Status::fellBack

struct Status {
    std::atomic<unsigned long long> heartbeat;  // GetTickCount64 while audio runs
    std::atomic<unsigned> rate, frames, latencyFrames, dropouts, fellBack, inputState;  // inputState: Input::State
    std::atomic<float> outPeak[2], inPeak[2];  // inPeak is after the gain; above 1 means clipped
    wchar_t outputId[256], outputName[128];     // written before audio starts
};
static_assert(std::atomic<unsigned long long>::is_always_lock_free && std::atomic<float>::is_always_lock_free);
