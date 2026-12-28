#include "input.h"
#include <audioclientactivationparams.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <wrl/implements.h>
#include <algorithm>
#include <cmath>
#include "apps.h"
#include "config.h"
using namespace Microsoft::WRL;

namespace {
double seconds() noexcept {
    static const double tick = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1.0 / double(f.QuadPart);
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return double(c.QuadPart) * tick;
}
double bessel0(double x) {
    double sum = 1, term = 1;
    for (int k = 1; k < 40; ++k) sum += term *= (x / (2 * k)) * (x / (2 * k));
    return sum;
}
struct ComThread {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComThread() { if (SUCCEEDED(hr)) CoUninitialize(); }
};
// Owns the activation parameters too, so a slow activation can be abandoned safely.
struct Activation : RuntimeClass<RuntimeClassFlags<ClassicCom>, FtmBase, IActivateAudioInterfaceCompletionHandler> {
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    PROPVARIANT value{};
    ~Activation() { CloseHandle(done); }
    STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation*) override {
        SetEvent(done);
        return S_OK;
    }
};
WAVEFORMATEX stereoFloat(unsigned rate) { return {WAVE_FORMAT_IEEE_FLOAT, 2, rate, rate * 8, 8, 32, 0}; }
}  // namespace

Input::Input()
    : quit_(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
      changed_(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
      retarget_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
    // Windowed-sinc interpolation table: one row per fractional position, plus one to blend into.
    table_.resize(size_t(kPhases + 1) * kTaps);
    const double pi = 3.14159265358979323846, beta = 9;
    for (unsigned p = 0; p <= kPhases; ++p) {
        double sum = 0;
        double row[kTaps];
        for (unsigned k = 0; k < kTaps; ++k) {
            const double x = double(k) - (kTaps / 2 - 1) - double(p) / kPhases;
            const double u = x / (kTaps / 2);
            const double win = std::fabs(u) < 1 ? bessel0(beta * std::sqrt(1 - u * u)) / bessel0(beta) : 0;
            row[k] = (std::fabs(x) < 1e-9 ? 1 : std::sin(pi * x) / (pi * x)) * win;
            sum += row[k];
        }
        for (unsigned k = 0; k < kTaps; ++k) table_[size_t(p) * kTaps + k] = float(row[k] / sum);
    }
}
Input::~Input() {
    stop();
    CloseHandle(quit_);
    CloseHandle(changed_);
    CloseHandle(retarget_);
}

void Input::prepare(unsigned rate, unsigned hostFrames, unsigned outputPeriod) {
    ring_.assign(size_t(kRing) * 2, 0.f);
    rate_ = rate;
    // One burst of host blocks, one 10 ms capture packet, 10 ms of scheduling slack, the filter.
    target_ = hostFrames + outputPeriod + rate / 50 + kTaps;
}

void Input::start() {
    stop();
    ResetEvent(quit_);
    written_ = pos_ = 0;
    frac_ = 0;
    primed_ = false;
    gaps_ = 0;
    ppm_ = 0;
    average_ = 0;
    state_ = Waiting;
    want_ = {};
    controlThread_ = std::thread([this] { control(); });
    captureThread_ = std::thread([this] { capture(); });
}
void Input::stop() {
    SetEvent(quit_);
    if (controlThread_.joinable()) controlThread_.join();
    if (captureThread_.joinable()) captureThread_.join();
}

// Works out what to capture, once a second and whenever the settings change.
void Input::control() {
    const ComThread com;
    try {
        const HANDLE waits[] = {quit_, changed_};
        do {
            // A fresh one each time, so a restart of Windows' audio service can't strand us.
            ComPtr<IMMDeviceEnumerator> en;
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) continue;
            Config cfg = loadConfig();
            if (!testApp.empty()) {
                cfg.inputIsDevice = 0;
                cfg.inputId = testApp;
            }
            Target t;
            if (cfg.inputIsDevice) t.device = cfg.inputId;
            else if (!blockedApp(cfg.inputId)) t.pid = captureTarget(en.Get(), cfg.inputId);
            const std::lock_guard lock(targetLock_);
            if (!(t == want_)) {
                want_ = t;
                SetEvent(retarget_);
            }
        } while (WaitForMultipleObjects(2, waits, FALSE, 1000) != WAIT_OBJECT_0);
    } catch (...) {
        state_ = Failed;
    }
}

void Input::capture() {
    const ComThread com;
    DWORD task = 0;
    const HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
    try {
        for (;;) {
            Target t;
            {
                const std::lock_guard lock(targetLock_);
                t = want_;
            }
            HRESULT hr = S_OK;
            if (t.pid || !t.device.empty()) hr = session(t);
            if (FAILED(hr)) error_ = hr;
            state_ = FAILED(hr) ? Failed : Waiting;
            const HANDLE waits[] = {quit_, retarget_};
            // After an error, or with nothing to capture, wait for news; retry errors anyway.
            if (WaitForSingleObject(quit_, 0) == WAIT_OBJECT_0) break;
            if (hr == S_FALSE) continue;  // retargeted
            if (WaitForMultipleObjects(2, waits, FALSE, 500) == WAIT_OBJECT_0) break;
        }
    } catch (...) {
        state_ = Failed;
    }
    if (mm) AvRevertMmThreadCharacteristics(mm);
}

HRESULT Input::openApp(DWORD pid, IAudioClient** out) {
    auto a = Make<Activation>();
    if (!a || !a->done) return E_OUTOFMEMORY;
    a->params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    a->params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
    a->params.ProcessLoopbackParams.TargetProcessId = pid;
    a->value.vt = VT_BLOB;
    a->value.blob.cbSize = sizeof a->params;
    a->value.blob.pBlobData = reinterpret_cast<BYTE*>(&a->params);
    ComPtr<IActivateAudioInterfaceAsyncOperation> op;
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &a->value, a.Get(), &op);
    if (FAILED(hr)) return hr;
    const HANDLE waits[] = {quit_, a->done};
    const DWORD w = WaitForMultipleObjects(2, waits, FALSE, 5000);
    if (w == WAIT_OBJECT_0) return E_ABORT;
    if (w != WAIT_OBJECT_0 + 1) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    HRESULT inner = E_FAIL;
    ComPtr<IUnknown> unk;
    if (FAILED(hr = op->GetActivateResult(&inner, &unk))) return hr;
    if (FAILED(inner)) return inner;
    ComPtr<IAudioClient> c;
    if (FAILED(hr = unk.As(&c))) return hr;
    const WAVEFORMATEX f = stereoFloat(rate_);
    hr = c->Initialize(AUDCLNT_SHAREMODE_SHARED,
                       AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                           AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                       2000000, 0, &f, nullptr);
    if (SUCCEEDED(hr)) *out = c.Detach();
    return hr;
}

HRESULT Input::openDevice(const std::wstring& id, IAudioClient** out) {
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDevice> d;
    ComPtr<IAudioClient> c;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
    if (FAILED(hr) || FAILED(hr = en->GetDevice(id.c_str(), &d)) ||
        FAILED(hr = d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(c.GetAddressOf()))))
        return hr;
    const WAVEFORMATEX f = stereoFloat(rate_);
    hr = c->Initialize(AUDCLNT_SHAREMODE_SHARED,
                       AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                       2000000, 0, &f, nullptr);
    if (SUCCEEDED(hr)) *out = c.Detach();
    return hr;
}

// Captures one target until it goes away. S_FALSE means the target changed.
HRESULT Input::session(const Target& t) {
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> cap;
    HRESULT hr = t.pid ? openApp(t.pid, &client) : openDevice(t.device, &client);
    if (FAILED(hr)) return hr;
    struct Event {
        HANDLE h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ~Event() { CloseHandle(h); }
    } data;
    if (FAILED(hr = client->SetEventHandle(data.h)) || FAILED(hr = client->GetService(IID_PPV_ARGS(&cap))) || FAILED(hr = client->Start())) return hr;
    state_ = Attached;
    const HANDLE waits[] = {quit_, retarget_, data.h};
    for (;;) {
        const DWORD w = WaitForMultipleObjects(3, waits, FALSE, 1000);
        if (w == WAIT_OBJECT_0 || w == WAIT_OBJECT_0 + 1) {
            client->Stop();
            return w == WAIT_OBJECT_0 ? S_OK : S_FALSE;
        }
        UINT32 n = 0;
        while (SUCCEEDED(hr = cap->GetNextPacketSize(&n)) && n) {
            BYTE* p = nullptr;
            DWORD flags = 0;
            if (FAILED(hr = cap->GetBuffer(&p, &n, &flags, nullptr, nullptr))) break;
            push((flags & AUDCLNT_BUFFERFLAGS_SILENT) ? nullptr : reinterpret_cast<const float*>(p), n);
            cap->ReleaseBuffer(n);
        }
        if (FAILED(hr)) return hr;
    }
}

void Input::push(const float* in, UINT32 frames) noexcept {
    unsigned long long w = written_.load(std::memory_order_relaxed);
    for (UINT32 i = 0; i < frames; ++i, ++w) {
        float* slot = &ring_[size_t(w & (kRing - 1)) * 2];
        slot[0] = in ? in[i * 2] : 0.f;
        slot[1] = in ? in[i * 2 + 1] : 0.f;
    }
    origin_.store(seconds() - double(w) / rate_, std::memory_order_relaxed);
    written_.store(w, std::memory_order_release);
}

void Input::read(float* out, unsigned frames) noexcept {
    const unsigned long long w = written_.load(std::memory_order_acquire);
    // Where the capture clock is now, not just at its last packet. Packets arrive in 10 ms
    // steps, so counting them alone would make the correction wobble.
    const double arrived = (seconds() - origin_.load(std::memory_order_relaxed)) * rate_;
    const double fill = arrived - double(pos_) - frac_;
    if (!primed_) {
        if (w == pos_ || fill < target_) {
            memset(out, 0, size_t(frames) * 2 * sizeof(float));
            return;
        }
        primed_ = true;
        if (fill > target_ + rate_ / 50.0 && double(w) > target_) pos_ += static_cast<unsigned long long>(fill - target_);
        average_ = target_;
        settleSum_ = 0;
        settleCount_ = settleFrames_ = 0;
    }
    // For two seconds just measure where the level naturally sits, then hold it there.
    double step = 0;
    if (settleFrames_ < rate_ * 2) {
        settleSum_ += fill;
        ++settleCount_;
        settleFrames_ += frames;
        average_ = settleSum_ / settleCount_;
        setpoint_ = (std::max)(average_.load(), target_ - rate_ / 200.0);
    } else {
        average_ = average_ + (fill - average_) * (std::min)(1.0, frames / (rate_ * 2.0));
        // Close any error over about ten seconds; 0.05 % at most, far below an audible pitch change.
        step = std::clamp((average_ - setpoint_) / (rate_ * 10.0), -0.0005, 0.0005);
    }
    ppm_ = step * 1e6;

    const bool starved = w < pos_ + static_cast<unsigned long long>(frames * (1 + step) + frac_) + kTaps + 1;
    const bool flooded = w - pos_ > kRing - rate_ / 10;
    if (starved || flooded) {
        // The source stopped, or this thread was held up. Begin again from fresh data.
        ++gaps_;
        primed_ = false;
        pos_ = w;
        frac_ = 0;
        ppm_ = 0;
        memset(out, 0, size_t(frames) * 2 * sizeof(float));
        return;
    }
    for (unsigned i = 0; i < frames; ++i) {
        const double p = frac_ * kPhases;
        const auto row = unsigned(p);
        const float blend = float(p - row);
        const float *a = &table_[size_t(row) * kTaps], *b = a + kTaps;
        float l = 0, r = 0;
        for (unsigned k = 0; k < kTaps; ++k) {
            const float c = a[k] + blend * (b[k] - a[k]);
            const float* s = &ring_[size_t((pos_ + k) & (kRing - 1)) * 2];
            l += c * s[0];
            r += c * s[1];
        }
        out[i * 2] = l;
        out[i * 2 + 1] = r;
        frac_ += 1 + step;
        const auto whole = static_cast<unsigned long long>(frac_);
        pos_ += whole;
        frac_ -= double(whole);
    }
}
