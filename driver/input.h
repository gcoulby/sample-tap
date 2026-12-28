#pragma once
#include <windows.h>
#include <audioclient.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Copies one app's sound, or a recording device, into a ring buffer and hands it to the
// audio thread in step with the output device's clock.
class Input {
public:
    enum State : unsigned { Waiting, Attached, Failed };

    Input();
    ~Input();
    Input(const Input&) = delete;
    Input& operator=(const Input&) = delete;

    void prepare(unsigned rate, unsigned hostFrames, unsigned outputPeriod);  // allocates
    void start();
    void stop();
    std::wstring testApp;  // tests only; overrides the saved choice
    void settingsChanged() { SetEvent(changed_); }

    // Audio thread. Always fills `frames` stereo frames, with silence where there is nothing.
    void read(float* stereo, unsigned frames) noexcept;

    unsigned latency() const { return target_; }
    State state() const { return state_; }
    double ppm() const { return ppm_; }          // current speed correction
    double fill() const { return average_; }
    unsigned long long gaps() const { return gaps_; }
    long lastError() const { return error_; }

private:
    static constexpr unsigned kTaps = 64, kPhases = 512, kRing = 1u << 16;
    struct Target {
        DWORD pid = 0;
        std::wstring device;
        bool operator==(const Target&) const = default;
    };
    void control();
    void capture();
    HRESULT session(const Target& t);
    HRESULT openApp(DWORD pid, IAudioClient** out);
    HRESULT openDevice(const std::wstring& id, IAudioClient** out);
    void push(const float* stereo, UINT32 frames) noexcept;

    std::vector<float> ring_, table_;
    std::atomic<unsigned long long> written_{0};
    std::atomic<double> origin_{0};  // time at which frame 0 would have arrived
    // Audio thread only
    unsigned long long pos_ = 0;
    double frac_ = 0;
    bool primed_ = false;
    double setpoint_ = 0, settleSum_ = 0;
    unsigned settleCount_ = 0, settleFrames_ = 0;
    std::atomic<double> average_{0}, ppm_{0};

    unsigned rate_ = 48000, target_ = 0;
    std::atomic<unsigned long long> gaps_{0};
    std::atomic<State> state_{Waiting};
    std::atomic<long> error_{0};
    std::thread controlThread_, captureThread_;
    std::mutex targetLock_;  // never taken on the audio thread
    Target want_;
    HANDLE quit_, changed_, retarget_;
};
