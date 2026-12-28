#include "output.h"
#include "devices.h"
#include <ksmedia.h>
#include <algorithm>
#include <cmath>
using Microsoft::WRL::ComPtr;

namespace {
struct MixFormat {
    WAVEFORMATEX* p = nullptr;
    ~MixFormat() { CoTaskMemFree(p); }
};
bool isFloat32(const WAVEFORMATEX* f) {
    if (f->wBitsPerSample != 32) return false;
    if (f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    return f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22 &&
           reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
}
}  // namespace

Output::~Output() { close(); }

HRESULT Output::find(const std::wstring& wantedId) {
    close();
    device_.Reset();
    id.clear();
    name.clear();
    ComPtr<IMMDeviceEnumerator> en;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (FAILED(hr)) return hr;
    if (FAILED(hr = findOutput(en.Get(), wantedId, device_, fellBack))) return hr;
    id = deviceId(device_.Get());
    name = deviceName(device_.Get());
    hr = activate();
    if (FAILED(hr)) return hr;
    MixFormat mix;
    hr = client_->GetMixFormat(&mix.p);
    if (FAILED(hr)) return hr;
    mixRate = mix.p->nSamplesPerSec;
    mixChannels = mix.p->nChannels;
    client_.Reset();
    return S_OK;
}

HRESULT Output::activate() {
    client_.Reset();
    render_.Reset();
    return device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                             reinterpret_cast<void**>(client_.GetAddressOf()));
}

HRESULT Output::open(unsigned rate, unsigned hostFrames) {
    close();
    if (!device_) return E_UNEXPECTED;
    HRESULT hr = activate();
    if (FAILED(hr)) return hr;
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event_) return HRESULT_FROM_WIN32(GetLastError());

    MixFormat mix;
    hr = client_->GetMixFormat(&mix.p);
    if (FAILED(hr)) return hr;
    mixRate = mix.p->nSamplesPerSec;
    mixChannels = mix.p->nChannels;
    lowLatency = false;

    // Same rate: use the engine's shortest shared period and do channel mapping here.
    if (rate == mixRate && isFloat32(mix.p)) {
        ComPtr<IAudioClient3> c3;
        UINT32 def = 0, step = 0, lo = 0, hi = 0;
        if (SUCCEEDED(client_.As(&c3)) &&
            SUCCEEDED(c3->GetSharedModeEnginePeriod(mix.p, &def, &step, &lo, &hi)) &&
            SUCCEEDED(c3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, lo, mix.p, nullptr))) {
            lowLatency = true;
            period = lo;
            channels_ = mixChannels;
        } else {
            hr = activate();  // a failed Initialize leaves the client unusable
            if (FAILED(hr)) return hr;
        }
    }
    // Otherwise Windows converts rate and channels for our stream only.
    if (!lowLatency) {
        WAVEFORMATEX f{};
        f.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
        f.nChannels = 2;
        f.nSamplesPerSec = rate;
        f.wBitsPerSample = 32;
        f.nBlockAlign = 8;
        f.nAvgBytesPerSec = rate * 8;
        REFERENCE_TIME def = 0, lo = 0;
        hr = client_->GetDevicePeriod(&def, &lo);
        if (FAILED(hr)) return hr;
        const REFERENCE_TIME want = def * 3 + REFERENCE_TIME(hostFrames) * 10000000 / rate;
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                     AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 want, 0, &f, nullptr);
        if (FAILED(hr)) return hr;
        period = UINT32(std::ceil(double(def) * rate / 1e7));
        channels_ = 2;
    }
    if (FAILED(hr = client_->SetEventHandle(event_))) return hr;
    if (FAILED(hr = client_->GetBufferSize(&bufferFrames))) return hr;
    if (FAILED(hr = client_->GetService(IID_PPV_ARGS(&render_)))) return hr;
    // Keep one period for the engine plus headroom for the host's processing time.
    // A bigger host buffer therefore also buys more safety.
    target = (std::min)(bufferFrames, period + (headroom ? headroom : (std::max)(period / 2, UINT32(hostFrames))));
    return S_OK;
}

HRESULT Output::openSilent(unsigned rate, unsigned hostFrames) {
    close();
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event_) return HRESULT_FROM_WIN32(GetLastError());
    silent = true;
    lowLatency = false;
    period = rate / 100;
    target = bufferFrames = period + (std::max)(period / 2, UINT32(hostFrames));
    return S_OK;
}

void Output::close() {
    silent = false;
    if (client_) client_->Stop();
    render_.Reset();
    client_.Reset();
    if (event_) CloseHandle(event_);
    event_ = nullptr;
}

HRESULT Output::prefillAndStart() {
    client_->Stop();
    client_->Reset();
    BYTE* p = nullptr;
    HRESULT hr = render_->GetBuffer(target, &p);
    if (FAILED(hr)) return hr;
    hr = render_->ReleaseBuffer(target, AUDCLNT_BUFFERFLAGS_SILENT);
    return FAILED(hr) ? hr : client_->Start();
}

void Output::stop() {
    if (client_) client_->Stop();
}

HRESULT Output::write(const float* in, UINT32 frames) {
    BYTE* raw = nullptr;
    const HRESULT hr = render_->GetBuffer(frames, &raw);
    if (FAILED(hr)) return hr;
    float* out = reinterpret_cast<float*>(raw);
    if (channels_ == 2) {
        memcpy(out, in, size_t(frames) * 2 * sizeof(float));
    } else {
        memset(out, 0, size_t(frames) * channels_ * sizeof(float));
        for (UINT32 i = 0; i < frames; ++i, out += channels_, in += 2) {
            if (channels_ == 1) {
                out[0] = 0.5f * (in[0] + in[1]);
            } else {
                out[0] = in[0];
                out[1] = in[1];
            }
        }
    }
    return render_->ReleaseBuffer(frames, 0);
}
