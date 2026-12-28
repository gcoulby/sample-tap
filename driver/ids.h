#pragma once
#include <windows.h>
// {7C1E5B0A-93D4-4E57-8A3B-5D2F6E90C4B1}  Keep in step with installer/SampleTap.iss
static const CLSID CLSID_SampleTap =
    {0x7c1e5b0a, 0x93d4, 0x4e57, {0x8a, 0x3b, 0x5d, 0x2f, 0x6e, 0x90, 0xc4, 0xb1}};

// Private future() selector used by the test host to read counters.
constexpr int kSampleTapStats = 0x53545354;
// Test only: frames of headroom above one device period (int*). 0 = automatic.
constexpr int kSampleTapHeadroom = 0x53544852;
// Test only: capture this exe (const wchar_t*) instead of the saved choice. Before start().
constexpr int kSampleTapTestApp = 0x53544150;
struct SampleTapStats {
    unsigned long long callbacks, underruns, lateHost;
    unsigned mixRate, mixChannels, periodFrames, deviceBufferFrames, targetFrames;
    int lowLatencyPath, usesOutputReady;
    long lastError;
    int inputState;
    unsigned long long inputGaps;
    double inputPpm, inputFill;
    long inputError;
};
