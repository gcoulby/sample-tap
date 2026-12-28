#pragma once
// Live status the driver publishes in shared memory for the settings window.
// The audio thread only ever stores to the atomics.
#include <windows.h>
#include <atomic>

constexpr wchar_t kStatusName[] = L"Local\\SampleTap.Status.1";

struct Status {
    std::atomic<unsigned long long> heartbeat;  // GetTickCount64 while audio runs
    std::atomic<unsigned> rate, frames, latencyFrames, dropouts, fellBack;
    std::atomic<float> outPeak[2], inPeak[2];
    wchar_t outputId[256], outputName[128];     // written before audio starts
};
static_assert(std::atomic<unsigned long long>::is_always_lock_free && std::atomic<float>::is_always_lock_free);
