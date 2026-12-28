// Minimal host for the SampleTap driver, so most debugging doesn't need Maschine.
//   testhost tone    [rate] [frames] [seconds] [--no-ready] [--registered]
//   testhost latency [rate] [frames] [seconds]
//   testhost live    [rate] [frames] [seconds] obeys reset requests, like a real host
//   testhost panel                            opens the settings window
//   testhost cycle   [rate] [frames]          repeated create/start/stop/dispose
// Also: --load <ms> busy time per callback, --headroom <frames> override the safety margin.
#include <windows.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>
#include "asiosys.h"
#include "asio.h"
#include "iasiodrv.h"
#include "ids.h"
#include "status.h"
using namespace Microsoft::WRL;

static double qpcMs() {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return double(c.QuadPart) * 1000 / double(f.QuadPart);
}

// ---- capture -------------------------------------------------------------
struct Activated : RuntimeClass<RuntimeClassFlags<ClassicCom>, FtmBase, IActivateAudioInterfaceCompletionHandler> {
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~Activated() { CloseHandle(done); }
    STDMETHOD(ActivateCompleted)(IActivateAudioInterfaceAsyncOperation*) override { SetEvent(done); return S_OK; }
};

struct Capture {
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> cap;
    unsigned rate = 48000, ch = 2;
    std::vector<float> left;                         // first channel only
    std::vector<std::pair<size_t, double>> stamps;   // index in `left`, time in ms
    std::vector<DWORD> flags;
    std::atomic<bool> run{false};
    std::thread th;

    HRESULT openOwnProcess() {
        AUDIOCLIENT_ACTIVATION_PARAMS p{};
        p.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        p.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;
        p.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
        PROPVARIANT v{};
        v.vt = VT_BLOB;
        v.blob.cbSize = sizeof p;
        v.blob.pBlobData = reinterpret_cast<BYTE*>(&p);
        auto h = Make<Activated>();
        ComPtr<IActivateAudioInterfaceAsyncOperation> op;
        HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &v, h.Get(), &op);
        if (FAILED(hr)) return hr;
        if (WaitForSingleObject(h->done, 5000) != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        HRESULT inner = E_FAIL;
        ComPtr<IUnknown> unk;
        if (FAILED(hr = op->GetActivateResult(&inner, &unk))) return hr;
        if (FAILED(inner)) return inner;
        if (FAILED(hr = unk.As(&client))) return hr;
        WAVEFORMATEX f{WAVE_FORMAT_IEEE_FLOAT, 2, rate, rate * 8, 8, 32, 0};
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 2000000, 0, &f, nullptr);
        return FAILED(hr) ? hr : client->GetService(IID_PPV_ARGS(&cap));
    }
    HRESULT openEndpoint(const wchar_t* match) {
        ComPtr<IMMDeviceEnumerator> en;
        ComPtr<IMMDeviceCollection> all;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en));
        if (FAILED(hr) || FAILED(hr = en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &all))) return hr;
        UINT n = 0;
        all->GetCount(&n);
        for (UINT i = 0; i < n && !client; ++i) {
            ComPtr<IMMDevice> d;
            ComPtr<IPropertyStore> ps;
            PROPVARIANT v{};
            if (FAILED(all->Item(i, &d)) || FAILED(d->OpenPropertyStore(STGM_READ, &ps))) continue;
            if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR && wcsstr(v.pwszVal, match))
                hr = d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
            PropVariantClear(&v);
        }
        if (!client) return FAILED(hr) ? hr : E_FAIL;
        WAVEFORMATEX* f = nullptr;
        if (FAILED(hr = client->GetMixFormat(&f))) return hr;
        rate = f->nSamplesPerSec;
        ch = f->nChannels;
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 2000000, 0, f, nullptr);
        CoTaskMemFree(f);
        return FAILED(hr) ? hr : client->GetService(IID_PPV_ARGS(&cap));
    }
    void start() {
        run = true;
        client->Start();
        th = std::thread([this] {
            CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            while (run) {
                Sleep(3);
                UINT32 n = 0;
                while (SUCCEEDED(cap->GetNextPacketSize(&n)) && n) {
                    BYTE* p = nullptr;
                    DWORD fl = 0;
                    UINT64 pos = 0, qpc = 0;
                    if (FAILED(cap->GetBuffer(&p, &n, &fl, &pos, &qpc))) break;
                    stamps.push_back({left.size(), double(qpc) / 10000});
                    flags.push_back(fl);
                    for (UINT32 i = 0; i < n; ++i)
                        left.push_back((fl & AUDCLNT_BUFFERFLAGS_SILENT) ? 0.f : reinterpret_cast<float*>(p)[size_t(i) * ch]);
                    cap->ReleaseBuffer(n);
                }
            }
            CoUninitialize();
        });
    }
    void stop() {
        run = false;
        if (th.joinable()) th.join();
        if (client) client->Stop();
    }
};

// ---- host ----------------------------------------------------------------
static IASIO* g_drv;
static ASIOBufferInfo g_buf[4];
static int g_frames = 256;
static double g_rate = 48000;
static bool g_clicks, g_ready = true;
static double g_loadMs;
static bool g_verbose;
constexpr double kChirpSecs = 0.02;
static double chirp(double t) { return sin(2 * 3.14159265358979 * (1000 * t + 7000 / (2 * kChirpSecs) * t * t)); }
static unsigned long long g_pos;
static std::atomic<int> g_resets;
static std::vector<double> g_times, g_sent;
static long long g_inputNonZero;

static void onSwitch(ASIOInt32 half, ASIOBool) {
    const double t = qpcMs();
    if (g_times.size() < g_times.capacity()) g_times.push_back(t);
    const auto every = static_cast<unsigned long long>(g_rate / 2);
    for (int c = 0; c < 2; ++c) {
        auto* in = static_cast<ASIOInt32*>(g_buf[c].buffers[half]);
        auto* out = static_cast<ASIOInt32*>(g_buf[2 + c].buffers[half]);
        for (int i = 0; i < g_frames; ++i) {
            if (in[i]) ++g_inputNonZero;
            double v = 0;
            const unsigned long long p = g_pos + i;
            if (g_clicks) {
                // Short 1-8 kHz chirp starting on a block boundary, twice a second.
                const auto blocks = every / g_frames;
                const auto off = p % (blocks * g_frames);
                if (off == 0 && c == 0 && g_sent.size() < g_sent.capacity()) g_sent.push_back(t);
                if (off < g_rate * kChirpSecs) v = 0.05 * chirp(double(off) / g_rate);
            } else {
                v = 0.01 * sin(2 * 3.14159265358979 * 440 * double(p) / g_rate);
            }
            out[i] = ASIOInt32(v * 2147483647.0);
        }
    }
    g_pos += g_frames;
    while (g_loadMs > 0 && qpcMs() - t < g_loadMs) YieldProcessor();
    if (g_ready) g_drv->outputReady();
}
static ASIOTime* onSwitchTime(ASIOTime* t, ASIOInt32 half, ASIOBool d) { onSwitch(half, d); return t; }
static void onRate(ASIOSampleRate) {}
static ASIOInt32 onMessage(ASIOInt32 sel, ASIOInt32 value, void*, double*) {
    switch (sel) {
        case kAsioSelectorSupported: return value == kAsioResetRequest || value == kAsioSupportsTimeInfo;
        case kAsioResetRequest: ++g_resets; return 1;
        case kAsioSupportsTimeInfo: return 1;
        case kAsioEngineVersion: return 2;
    }
    return 0;
}
static ASIOCallbacks g_cb{onSwitch, onRate, onMessage, onSwitchTime};

static bool create() {
    for (int i = 0; i < 4; ++i) g_buf[i] = {i < 2 ? ASIOTrue : ASIOFalse, i % 2, {nullptr, nullptr}};
    const auto e = g_drv->createBuffers(g_buf, 4, g_frames, &g_cb);
    if (e != ASE_OK) {
        char m[124] = "";
        g_drv->getErrorMessage(m);
        printf("createBuffers failed %d: %s\n", e, m);
    }
    return e == ASE_OK;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::vector<std::string> a;
    bool registered = false;
    int headroom = 0;
    for (int i = 1; i < argc; ++i) {
        const std::string s = argv[i];
        if (s == "--no-ready") g_ready = false;
        else if (s == "--registered") registered = true;
        else if (s == "--verbose") g_verbose = true;
        else if (s == "--load" && i + 1 < argc) g_loadMs = atof(argv[++i]);
        else if (s == "--headroom" && i + 1 < argc) headroom = atoi(argv[++i]);
        else a.push_back(s);
    }
    const std::string mode = a.size() > 0 ? a[0] : "tone";
    if (a.size() > 1) g_rate = atof(a[1].c_str());
    if (a.size() > 2) g_frames = atoi(a[2].c_str());
    const int secs = a.size() > 3 ? atoi(a[3].c_str()) : 5;
    g_clicks = mode == "latency";

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);  // as a typical host does
    HRESULT hr;
    if (registered) {
        hr = CoCreateInstance(CLSID_SampleTap, nullptr, CLSCTX_INPROC_SERVER, CLSID_SampleTap, reinterpret_cast<void**>(&g_drv));
    } else {
        wchar_t path[MAX_PATH];
        GetModuleFileNameW(nullptr, path, MAX_PATH);
        *(wcsrchr(path, L'\\') + 1) = 0;
        wcscat_s(path, L"SampleTap.dll");
        const HMODULE dll = LoadLibraryW(path);
        if (!dll) return printf("cannot load the DLL: %lu\n", GetLastError()), 1;
        const auto get = reinterpret_cast<HRESULT(STDAPICALLTYPE*)(REFCLSID, REFIID, void**)>(
            reinterpret_cast<void*>(GetProcAddress(dll, "DllGetClassObject")));
        ComPtr<IClassFactory> cf;
        hr = get ? get(CLSID_SampleTap, IID_PPV_ARGS(&cf)) : E_FAIL;
        if (SUCCEEDED(hr)) hr = cf->CreateInstance(nullptr, CLSID_SampleTap, reinterpret_cast<void**>(&g_drv));
    }
    if (FAILED(hr)) return printf("cannot create the driver: %08lX\n", hr), 1;
    if (!g_drv->init(GetDesktopWindow())) {
        char m[124] = "";
        g_drv->getErrorMessage(m);
        return printf("init failed: %s\n", m), 1;
    }
    if (headroom) g_drv->future(kSampleTapHeadroom, &headroom);
    if (g_drv->setSampleRate(g_rate) != ASE_OK) return printf("rate refused\n"), 1;

    if (mode == "panel") {
        const auto e = g_drv->controlPanel();
        g_drv->Release();
        return printf("controlPanel returned %d\n", e), e == ASE_OK ? 0 : 1;
    }
    if (mode == "live") {
        const HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, kStatusName);
        const auto* st = m ? static_cast<const Status*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(Status))) : nullptr;
        if (!st) return printf("no status memory\n"), 1;
        int handled = -1;
        const double end = qpcMs() + secs * 1000.0;
        while (qpcMs() < end) {
            if (handled != g_resets) {
                handled = g_resets;
                g_drv->stop();
                g_drv->disposeBuffers();
                ASIOInt32 lo = 0, hi = 0, step = 0;
                g_drv->getBufferSize(&lo, &hi, &g_frames, &step);
                if (!create() || g_drv->start() != ASE_OK) return printf("restart failed\n"), 1;
                printf("open #%d: %d frames, %ls, fell back %u, latency %u\n", handled, g_frames, st->outputName, st->fellBack.load(), st->latencyFrames.load());
            }
            Sleep(20);
        }
        printf("meters %.4f %.4f, dropouts %u\n", st->outPeak[0].load(), st->outPeak[1].load(), st->dropouts.load());
        g_drv->stop();
        g_drv->disposeBuffers();
        g_drv->Release();
        return 0;
    }
    if (mode == "cycle") {
        const double t0 = qpcMs();
        for (int i = 0; i < 20; ++i) {
            if (!create() || g_drv->start() != ASE_OK) return printf("cycle %d failed\n", i), 1;
            Sleep(i % 4 * 40);
            if (i % 2) g_drv->stop();
            g_drv->disposeBuffers();
        }
        g_drv->Release();
        printf("PASS 20 cycles in %.0f ms\n", qpcMs() - t0);
        return 0;
    }

    Capture cap;
    hr = g_clicks ? cap.openEndpoint(L"Atlas Air") : cap.openOwnProcess();
    if (FAILED(hr)) return printf("capture failed: %08lX\n", hr), 1;
    if (!create()) return 1;
    g_times.reserve(size_t(g_rate / g_frames * (secs + 2)));
    g_sent.reserve(size_t(secs) * 4 + 8);
    ASIOInt32 li = 0, lo = 0;
    g_drv->getLatencies(&li, &lo);
    cap.start();
    if (g_drv->start() != ASE_OK) return printf("start failed\n"), 1;
    Sleep(DWORD(secs) * 1000);
    SampleTapStats s{};
    g_drv->future(kSampleTapStats, &s);
    g_drv->stop();
    Sleep(100);
    cap.stop();
    g_drv->disposeBuffers();
    g_drv->Release();

    const double secsRun = g_times.size() > 1 ? (g_times.back() - g_times.front()) / 1000 : 0;
    double gap = 0;
    for (size_t i = 1; i < g_times.size(); ++i) gap = (std::max)(gap, g_times[i] - g_times[i - 1]);
    printf("%s %.0f Hz, %d frames, ready=%d | device mix %u Hz %u ch, period %u, buffer %u, target %u, low-latency path=%d\n",
           mode.c_str(), g_rate, g_frames, g_ready, s.mixRate, s.mixChannels, s.periodFrames, s.deviceBufferFrames, s.targetFrames, s.lowLatencyPath);
    printf("  callbacks %llu, effective rate %.1f Hz, longest gap %.1f ms, underruns %llu, late %llu, resets %d, last error %08lX, non-zero input %lld\n",
           s.callbacks, secsRun > 0 ? double(g_times.size() - 1) * g_frames / secsRun : 0, gap, s.underruns, s.lateHost, g_resets.load(), s.lastError, g_inputNonZero);
    printf("  reported output latency %d frames = %.1f ms\n", lo, lo * 1000.0 / g_rate);

    const auto& x = cap.left;
    if (g_clicks) {
        // Find each chirp by normalised correlation, so other apps' sound doesn't matter.
        const size_t len = size_t(cap.rate * kChirpSecs);
        std::vector<double> ref(len), d;
        double refE = 0;
        for (size_t i = 0; i < len; ++i) refE += (ref[i] = chirp(double(i) / cap.rate)) * ref[i];
        double weakest = 1;
        size_t k = 0;
        for (const double sent : g_sent) {
            while (k + 1 < cap.stamps.size() && cap.stamps[k + 1].second <= sent) ++k;
            if (k >= cap.stamps.size()) break;
            const double at0 = cap.stamps[k].second;
            const size_t b = cap.stamps[k].first, e = b + size_t(cap.rate * 0.2);
            if (e + len > x.size()) break;
            double best = 0, bestAt = 0;
            for (size_t i = b; i < e; ++i) {
                double dot = 0, en = 1e-12;
                for (size_t m = 0; m < len; ++m) { dot += ref[m] * x[i + m]; en += double(x[i + m]) * x[i + m]; }
                const double c = dot / std::sqrt(refE * en);
                if (c > best) { best = c; bestAt = at0 + double(i - b) * 1000 / cap.rate - sent; }
            }
            if (g_verbose) {
                double pk = 0;
                for (size_t i = b; i < e; ++i) pk = (std::max)(pk, double(std::fabs(x[i])));
                printf("  chirp: match %.2f at %.1f ms, level in window %.4f\n", best, bestAt, pk);
            }
            if (best > 0.35) { d.push_back(bestAt); weakest = (std::min)(weakest, best); }
        }
        if (g_verbose) {
            printf("  first sends: %.1f %.1f\n", g_sent.empty() ? 0 : g_sent[0], g_sent.size() > 1 ? g_sent[1] : 0);
            for (size_t i = 0; i < cap.stamps.size(); ++i) {
                const bool jump = i && std::fabs(cap.stamps[i].second - cap.stamps[i - 1].second -
                                                 double(cap.stamps[i].first - cap.stamps[i - 1].first) * 1000 / cap.rate) > 1;
                if (i < 4 || jump || i + 2 > cap.stamps.size())
                    printf("  packet %zu: index %zu, time %.1f, flags %lu%s\n", i, cap.stamps[i].first, cap.stamps[i].second, cap.flags[i], jump ? "  JUMP" : "");
            }
            printf("  samples %zu\n", x.size());
        }
        std::sort(d.begin(), d.end());
        if (d.size() < 3) return printf("  FAIL only %zu chirps recognised\n", d.size()), 1;
        printf("  MEASURED callback to Windows mix: median %.1f ms, min %.1f, max %.1f (%zu chirps of %zu, weakest match %.2f)\n",
               d[d.size() / 2], d.front(), d.back(), d.size(), g_sent.size(), weakest);
        return 0;
    }
    // A pure tone obeys x[n+1] + x[n-1] = 2cos(w)x[n]. A click breaks that.
    const double k = 2 * cos(2 * 3.14159265358979 * 440 / cap.rate);
    size_t first = 0, last = x.size();
    while (first < x.size() && std::fabs(x[first]) < 1e-4f) ++first;
    while (last > first && std::fabs(x[last - 1]) < 1e-4f) --last;
    const size_t trim = cap.rate / 10;
    float peak = 0;
    int clicks = 0;
    double worst = 0;
    size_t prev = 0;
    for (size_t i = first + trim; i + trim < last; ++i) {
        peak = (std::max)(peak, std::fabs(x[i]));
        const double r = std::fabs(double(x[i + 1]) + x[i - 1] - k * x[i]);
        worst = (std::max)(worst, r);
        if (r > 2e-4 && i - prev > 100) { ++clicks; prev = i; }
    }
    const bool ok = last > first + 2 * trim && peak > 0.001f && !clicks && !s.underruns && !g_inputNonZero;
    printf("  captured %.2f s of tone, peak %.4f, clicks %d, worst residual %.2g\n", double(last - first) / cap.rate, peak, clicks, worst);
    printf("%s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
