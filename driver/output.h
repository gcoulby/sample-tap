#pragma once
#include <windows.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <string>

// A shared-mode WASAPI output. Never exclusive: other apps must keep playing.
class Output {
public:
    // Finds the chosen device, or Windows' default if it isn't there (fellBack).
    HRESULT find(const std::wstring& wantedId);
    // Opens the stream at `rate`. Frames below are all at `rate`.
    HRESULT open(unsigned rate, unsigned hostFrames);
    // No usable device: keeps the same timing figures, plays nothing.
    HRESULT openSilent(unsigned rate, unsigned hostFrames);
    void close();
    HRESULT prefillAndStart();
    void stop();
    HRESULT padding(UINT32& frames) { return client_->GetCurrentPadding(&frames); }
    // Writes interleaved stereo float, spread to the device's channels.
    HRESULT write(const float* stereo, UINT32 frames);

    HANDLE event() const { return event_; }
    unsigned mixRate = 0, mixChannels = 0;
    UINT32 period = 0, bufferFrames = 0, target = 0;
    UINT32 headroom = 0;  // 0 = automatic
    bool lowLatency = false;
    std::wstring id, name;
    bool fellBack = false, silent = false;

    Output() = default;
    ~Output();
    Output(const Output&) = delete;
    Output& operator=(const Output&) = delete;

private:
    HRESULT activate();
    Microsoft::WRL::ComPtr<IMMDevice> device_;
    Microsoft::WRL::ComPtr<IAudioClient> client_;
    Microsoft::WRL::ComPtr<IAudioRenderClient> render_;
    HANDLE event_ = nullptr;
    unsigned channels_ = 2;
};
