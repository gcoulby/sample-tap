// SampleTap driver.
#include <windows.h>
#include <avrt.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>
#include "asiosys.h"
#include "asio.h"
#include "iasiodrv.h"
#include "config.h"
#include "devices.h"
#include "ids.h"
#include "input.h"
#include "output.h"
#include "status.h"

namespace {
std::atomic<long> g_refs{0};
// The host's sample rate. Kept outside the driver object because hosts may reload us when the
// output changes without setting the rate again; following the device would change their tempo.
std::atomic<double> g_rate{48000};

bool rateOk(double r) { return r == 44100 || r == 48000 || r == 88200 || r == 96000; }

template <class T> void put64(T& t, unsigned long long v) {
    t.hi = ASIOUInt32(v >> 32);
    t.lo = ASIOUInt32(v);
}
unsigned long long nowNs() { return static_cast<unsigned long long>(timeGetTime()) * 1000000ull; }

class Driver final : public IASIO {
public:
    Driver() {
        ++g_refs;
        map_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Status), statusName());
        if (map_) mapped_ = static_cast<Status*>(MapViewOfFile(map_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Status)));
        status_ = mapped_ ? mapped_ : &unshared_;  // no meters, but audio still works
    }
    ~Driver() {
        disposeBuffers();
        if (watchQuit_) SetEvent(watchQuit_);
        if (watcher_.joinable()) watcher_.join();
        if (watchQuit_) CloseHandle(watchQuit_);
        if (mapped_) UnmapViewOfFile(mapped_);
        if (map_) CloseHandle(map_);
        --g_refs;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override {
        if (!out) return E_POINTER;
        // ASIO hosts ask for the CLSID as if it were the interface id.
        if (iid == IID_IUnknown || iid == CLSID_SampleTap) {
            *out = static_cast<IASIO*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() noexcept override {
        const ULONG n = --refs_;
        if (!n) delete this;
        return n;
    }

    ASIOBool init(void*) noexcept override {
        return guard([&]() -> ASIOError {
                   if (ready_) return ASE_OK;
                   const Config cfg = loadConfig();
                   gain_ = gainFactor(cfg);
                   // With no device at all we still load, and wait for one to appear.
                   out_.find(cfg.outputId);
                   rate_ = g_rate;
                   watchQuit_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                   if (watchQuit_) watcher_ = std::thread([this] { watchSettings(); });
                   ready_ = true;
                   return ASE_OK;
               }) == ASE_OK
                   ? ASIOTrue
                   : ASIOFalse;
    }
    void getDriverName(char* n) noexcept override { strcpy_s(n, 32, "SampleTap"); }
    ASIOInt32 getDriverVersion() noexcept override { return 4; }
    void getErrorMessage(char* s) noexcept override { strcpy_s(s, 124, error_); }

    ASIOError start() noexcept override {
        return guard([&]() -> ASIOError {
            if (!created_ || onAudioThread()) return ASE_InvalidMode;
            if (thread_.joinable()) {
                if (running_) return ASE_OK;
                stop();
            }
            block_ = 0;
            position_ = 0;
            stamp_ = nowNs();
            resetWanted_ = false;
            gainNow_ = gain_;
            in_.start();
            running_ = true;
            thread_ = std::thread([this] { run(); });
            return ASE_OK;
        });
    }
    ASIOError stop() noexcept override {
        return guard([&]() -> ASIOError {
            running_ = false;
            // A host may call stop() from inside its own callback; don't join ourselves.
            if (thread_.joinable() && !onAudioThread()) {
                SetEvent(out_.event());
                thread_.join();
                in_.stop();
            }
            return ASE_OK;
        });
    }

    ASIOError getChannels(ASIOInt32* in, ASIOInt32* out) noexcept override {
        if (!in || !out) return ASE_InvalidParameter;
        *in = *out = 2;
        return ASE_OK;
    }
    ASIOError getLatencies(ASIOInt32* in, ASIOInt32* out) noexcept override {
        if (!in || !out) return ASE_InvalidParameter;
        const int n = created_ ? frames_ : int(loadConfig().frames);
        *in = int(created_ ? in_.latency() : unsigned(n) + unsigned(rate_ / 40));
        // Queue plus one engine pass; matches what `testhost latency` measures.
        *out = n + int(created_ ? out_.target + out_.period : unsigned(rate_ / 40));
        return ASE_OK;
    }
    ASIOError getBufferSize(ASIOInt32* lo, ASIOInt32* hi, ASIOInt32* pref, ASIOInt32* step) noexcept override {
        if (!lo || !hi || !pref || !step) return ASE_InvalidParameter;
        // One size only: the settings window is the single place to change it.
        *lo = *hi = *pref = ASIOInt32(loadConfig().frames);
        *step = 0;
        return ASE_OK;
    }
    ASIOError canSampleRate(ASIOSampleRate r) noexcept override { return rateOk(r) ? ASE_OK : ASE_NoClock; }
    ASIOError getSampleRate(ASIOSampleRate* r) noexcept override {
        if (!r) return ASE_InvalidParameter;
        *r = rate_;
        return ASE_OK;
    }
    ASIOError setSampleRate(ASIOSampleRate r) noexcept override {
        if (!rateOk(r)) return ASE_NoClock;
        if (r == rate_) return ASE_OK;
        if (created_ && running_) return ASE_InvalidMode;
        const double old = rate_;
        rate_ = r;
        if (created_) {
            const HRESULT hr = out_.silent ? out_.openSilent(unsigned(rate_), unsigned(frames_)) : out_.open(unsigned(rate_), unsigned(frames_));
            if (FAILED(hr)) {
                rate_ = old;
                if (FAILED(out_.open(unsigned(rate_), unsigned(frames_)))) out_.openSilent(unsigned(rate_), unsigned(frames_));
                publish();
                return fail("The output could not be opened at that sample rate.", hr);
            }
            in_.prepare(unsigned(rate_), unsigned(frames_), out_.period);
            publish();
        }
        g_rate = r;
        return ASE_OK;
    }
    ASIOError getClockSources(ASIOClockSource* c, ASIOInt32* n) noexcept override {
        if (!c || !n || *n < 1) return ASE_InvalidParameter;
        *c = {};
        c->associatedChannel = c->associatedGroup = -1;
        c->isCurrentSource = ASIOTrue;
        strcpy_s(c->name, "Output device");
        *n = 1;
        return ASE_OK;
    }
    ASIOError setClockSource(ASIOInt32 i) noexcept override { return i == 0 ? ASE_OK : ASE_InvalidParameter; }
    ASIOError getSamplePosition(ASIOSamples* pos, ASIOTimeStamp* t) noexcept override {
        if (!pos || !t) return ASE_InvalidParameter;
        if (!running_) return ASE_SPNotAdvancing;
        put64(*pos, position_);
        put64(*t, stamp_);
        return ASE_OK;
    }
    ASIOError getChannelInfo(ASIOChannelInfo* c) noexcept override {
        if (!c || c->channel < 0 || c->channel > 1) return ASE_InvalidParameter;
        c->isActive = active_[c->isInput ? 0 : 1][c->channel] ? ASIOTrue : ASIOFalse;
        c->channelGroup = 0;
        c->type = ASIOSTInt32LSB;
        sprintf_s(c->name, "%s %s", c->isInput ? "Sample In" : "Out", c->channel ? "R" : "L");
        return ASE_OK;
    }

    ASIOError createBuffers(ASIOBufferInfo* info, ASIOInt32 n, ASIOInt32 frames, ASIOCallbacks* cb) noexcept override {
        return guard([&]() -> ASIOError {
            if (!ready_) return ASE_NotPresent;
            if (onAudioThread()) return ASE_InvalidMode;
            if (!info || !cb || n < 1 || n > 4) return ASE_InvalidParameter;
            if (frames < 0 || !validFrames(DWORD(frames))) return ASE_InvalidMode;
            bool seen[2][2] = {};
            for (int i = 0; i < n; ++i) {
                const int ch = info[i].channelNum, dir = info[i].isInput ? 0 : 1;
                if (ch < 0 || ch > 1 || seen[dir][ch]) return ASE_InvalidParameter;
                seen[dir][ch] = true;
            }
            disposeBuffers();
            mem_.assign(size_t(frames) * 8, 0);
            mixed_.assign(size_t(frames) * 2, 0.f);
            frames_ = frames;
            cb_ = *cb;
            HRESULT hr = out_.find(loadConfig().outputId);
            if (SUCCEEDED(hr)) hr = out_.open(unsigned(rate_), unsigned(frames));
            if (FAILED(hr)) {
                // Refusing would make the host drop us. Run silently; watch() finds the device again.
                lastError_ = hr;
                if (FAILED(hr = out_.openSilent(unsigned(rate_), unsigned(frames)))) return fail("The output could not be opened.", hr);
            }
            in_.prepare(unsigned(rate_), unsigned(frames), out_.period);
            captured_.assign(size_t(frames) * 2, 0.f);
            memcpy(active_, seen, sizeof seen);
            for (int i = 0; i < n; ++i)
                for (int b = 0; b < 2; ++b)
                    info[i].buffers[b] = buffer(info[i].isInput ? 0 : 1, info[i].channelNum, b);
            timeInfo_ = cb_.asioMessage && cb_.bufferSwitchTimeInfo &&
                        cb_.asioMessage(kAsioSupportsTimeInfo, 0, nullptr, nullptr) == 1;
            readyEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            hostSignals_ = false;
            callbacks_ = underruns_ = late_ = 0;
            created_ = true;
            publish();
            return ASE_OK;
        });
    }
    ASIOError disposeBuffers() noexcept override {
        return guard([&]() -> ASIOError {
            stop();
            if (onAudioThread()) return ASE_InvalidMode;  // still using these buffers
            created_ = false;
            out_.close();
            if (readyEvent_) CloseHandle(readyEvent_);
            readyEvent_ = nullptr;
            memset(active_, 0, sizeof active_);
            return ASE_OK;
        });
    }
    ASIOError controlPanel() noexcept override {
        HMODULE self = nullptr;
        wchar_t path[MAX_PATH] = L"";
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&g_refs), &self);
        const DWORD n = GetModuleFileNameW(self, path, MAX_PATH);
        wchar_t* slash = wcsrchr(path, L'\\');
        constexpr wchar_t exe[] = L"SampleTapSettings.exe";
        if (!n || n >= MAX_PATH || !slash || slash + 1 + ARRAYSIZE(exe) > path + MAX_PATH) return ASE_NotPresent;
        wcscpy_s(slash + 1, size_t(path + MAX_PATH - slash - 1), exe);
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(path, nullptr, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
            return fail("The settings window could not be opened.", HRESULT_FROM_WIN32(GetLastError())), ASE_NotPresent;
        AllowSetForegroundWindow(pi.dwProcessId);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return ASE_OK;
    }
    ASIOError future(ASIOInt32 sel, void* p) noexcept override {
        if (sel == kAsioCanTimeInfo) return ASE_SUCCESS;
        if (sel == kSampleTapStats && p) {
            *static_cast<SampleTapStats*>(p) = {callbacks_, underruns_, late_, out_.mixRate, out_.mixChannels,
                                                out_.period, out_.bufferFrames, out_.target, out_.lowLatency,
                                                hostSignals_, lastError_, int(in_.state()), in_.gaps(), in_.ppm(), in_.fill(),
                                                in_.lastError()};
            return ASE_SUCCESS;
        }
        if (sel == kSampleTapTestApp && p && !running_) return guard([&]() -> ASIOError {
            in_.testApp = static_cast<const wchar_t*>(p);
            return ASE_SUCCESS;
        });
        if (sel == kSampleTapHeadroom && p && !created_) {
            out_.headroom = UINT32(*static_cast<int*>(p));
            return ASE_SUCCESS;
        }
        return ASE_InvalidParameter;
    }
    ASIOError outputReady() noexcept override {
        hostSignals_ = true;
        if (readyEvent_) SetEvent(readyEvent_);
        return ASE_OK;
    }

private:
    bool onAudioThread() const noexcept { return thread_.get_id() == std::this_thread::get_id(); }
    // Nothing may throw into the host.
    template <class F> ASIOError guard(F f) noexcept {
        try {
            return f();
        } catch (const std::bad_alloc&) {
            return fail("Out of memory.", E_OUTOFMEMORY), ASE_NoMemory;
        } catch (...) {
            return fail("Unexpected error in the driver.", E_FAIL);
        }
    }
    ASIOError fail(const char* what, HRESULT hr) noexcept {
        lastError_ = hr;
        sprintf_s(error_, "%s (0x%08lX)", what, static_cast<unsigned long>(hr));
        return ASE_HWMalfunction;
    }
    void publish() noexcept {
        ASIOInt32 in = 0, out = 0;
        getLatencies(&in, &out);
        status_->rate = unsigned(rate_);
        status_->frames = unsigned(frames_);
        status_->latencyFrames = unsigned(out);
        status_->dropouts = 0;
        status_->fellBack = out_.silent ? kOutputLost : out_.fellBack ? kOutputFellBack : kOutputChosen;
        wcsncpy_s(status_->outputId, out_.id.c_str(), _TRUNCATE);
        wcsncpy_s(status_->outputName, out_.name.c_str(), _TRUNCATE);
        const std::lock_guard lock(openLock_);
        open_ = {out_.id, unsigned(rate_), unsigned(frames_)};
        lost_ = out_.silent;
    }
    // Own thread. Applies changed settings and keeps us on the right output device.
    void watchSettings() noexcept {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        HKEY key = nullptr;
        RegCreateKeyExW(HKEY_CURRENT_USER, configKey(), 0, nullptr, 0, KEY_NOTIFY | KEY_READ, nullptr, &key, nullptr);
        const HANDLE changed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        try {
            Config seen = loadConfig();
            std::wstring asked;
            ULONGLONG askedAt = 0;
            DWORD wasMissing = 0;
            if (testing()) readConfigNumber(L"TestMissing", wasMissing);
            bool armed = false;
            while (changed) {
                // Armed before loading, so no change is missed.
                if (!armed && key) armed = RegNotifyChangeKeyValue(key, FALSE, REG_NOTIFY_CHANGE_LAST_SET, changed, TRUE) == ERROR_SUCCESS;
                Config now = loadConfig();
                gain_ = gainFactor(now);
                if (now.outputId != seen.outputId || now.frames != seen.frames) resetWanted_ = true;
                if (now.inputId != seen.inputId || now.inputIsDevice != seen.inputIsDevice) in_.settingsChanged();
                if (testing()) {
                    DWORD missing = 0;
                    readConfigNumber(L"TestMissing", missing);
                    if (missing > wasMissing) testLose_ = true;
                    wasMissing = missing;
                }
                checkOutput(now, asked, askedAt);
                seen = std::move(now);
                const HANDLE both[] = {watchQuit_, changed};
                const DWORD w = WaitForMultipleObjects(2, both, FALSE, 1000);
                if (w == WAIT_OBJECT_0 || w == WAIT_FAILED) break;
                if (w == WAIT_OBJECT_0 + 1) {
                    armed = false;
                    if (WaitForSingleObject(watchQuit_, 100) == WAIT_OBJECT_0) break;  // let all values land
                }
            }
        } catch (...) {
        }
        if (key) RegCloseKey(key);
        if (changed) CloseHandle(changed);
        if (SUCCEEDED(co)) CoUninitialize();
    }
    static float gainFactor(const Config& c) { return std::pow(10.f, float(c.gain) / 20.f); }
    // Asks the host to reopen us when the device we should be using isn't the one we are
    // using: it was unplugged, came back, or Windows' default moved while we follow it.
    void checkOutput(const Config& cfg, std::wstring& asked, ULONGLONG& askedAt) {
        Opened now;
        {
            const std::lock_guard lock(openLock_);
            now = open_;
        }
        if (!created_ || !running_ || !now.frames) return;
        Microsoft::WRL::ComPtr<IMMDeviceEnumerator> en;
        Microsoft::WRL::ComPtr<IMMDevice> d;
        bool fellBack = false;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en))) ||
            FAILED(findOutput(en.Get(), cfg.outputId, d, fellBack)))
            return;  // nothing to move to yet
        const std::wstring wanted = deviceId(d.Get());
        const bool lost = lost_;
        if (!lost && wanted == now.id) {
            asked.clear();
            return;
        }
        if (wanted == asked && (!lost || GetTickCount64() - askedAt < 5000)) return;
        // Only disturb the host if the device really opens.
        Output probe;
        if (FAILED(probe.find(cfg.outputId)) || FAILED(probe.open(now.rate, now.frames))) return;
        asked = wanted;
        askedAt = GetTickCount64();
        resetWanted_ = true;
    }
    ASIOInt32* buffer(int dir, int ch, int half) { return mem_.data() + size_t(frames_) * (dir * 4 + ch * 2 + half); }

    // Gets one block from the host. Audio thread.
    void pull() noexcept {
        const int half = block_;
        const float decay = 1.f - float((std::min)(1.0, frames_ / (rate_ * 0.25)));
        in_.read(captured_.data(), unsigned(frames_));
        // Glide to a new gain over one block, so moving the slider doesn't click.
        const float from = gainNow_, to = gain_, slope = (to - from) / float(frames_);
        gainNow_ = to;
        for (int ch = 0; ch < 2; ++ch) {
            ASIOInt32* d = active_[0][ch] ? buffer(0, ch, half) : nullptr;
            float peak = status_->inPeak[ch] * decay;
            for (int i = 0; i < frames_; ++i) {
                const float v = captured_[size_t(i) * 2 + ch] * (from + slope * float(i));
                peak = (std::max)(peak, std::fabs(v));
                if (d) d[i] = ASIOInt32(std::clamp(v, -1.f, 1.f) * 2147483647.0);
            }
            status_->inPeak[ch] = peak;
        }
        status_->inputState = in_.state();
        ResetEvent(readyEvent_);
        stamp_ = nowNs();
        if (timeInfo_) {
            ASIOTime t{};
            t.timeInfo.speed = 1;
            t.timeInfo.sampleRate = rate_;
            put64(t.timeInfo.systemTime, stamp_);
            put64(t.timeInfo.samplePosition, position_);
            t.timeInfo.flags = kSystemTimeValid | kSamplePositionValid | kSampleRateValid;
            cb_.bufferSwitchTimeInfo(&t, half, ASIOTrue);
        } else {
            cb_.bufferSwitch(half, ASIOTrue);
        }
        ++callbacks_;
        // Hosts that signal outputReady let us play this block now. For the rest the
        // block is only guaranteed complete at the next switch, so play the previous one.
        int play = half ^ 1;
        if (hostSignals_) {
            play = half;
            const DWORD ms = 1 + DWORD(frames_ * 1000 / rate_);
            if (WaitForSingleObject(readyEvent_, ms) != WAIT_OBJECT_0) ++late_;
        }
        for (int ch = 0; ch < 2; ++ch) {
            const ASIOInt32* s = buffer(1, ch, play);
            float* d = mixed_.data() + ch;
            if (active_[1][ch])
                for (int i = 0; i < frames_; ++i) d[i * 2] = float(s[i] * (1.0 / 2147483648.0));
            else
                for (int i = 0; i < frames_; ++i) d[i * 2] = 0.f;
            float peak = status_->outPeak[ch] * decay;
            for (int i = 0; i < frames_; ++i) peak = (std::max)(peak, std::fabs(d[i * 2]));
            status_->outPeak[ch] = peak;
        }
        block_ ^= 1;
        position_ += unsigned(frames_);
    }

    void askForReset() noexcept {
        if (resetWanted_.exchange(false) && cb_.asioMessage) cb_.asioMessage(kAsioResetRequest, 0, nullptr, nullptr);
    }
    // The device has gone. Keep the host running on a timer until it reopens us, so it
    // neither hangs nor gives up on the driver. Audio thread.
    void runSilent() noexcept {
        lost_ = true;
        status_->fellBack = kOutputLost;
        const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        LARGE_INTEGER f, c;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&c);
        const double block = double(f.QuadPart) * frames_ / rate_;
        double next = double(c.QuadPart);
        while (running_) {
            status_->heartbeat = GetTickCount64();
            askForReset();
            QueryPerformanceCounter(&c);
            if (double(c.QuadPart) - next > double(f.QuadPart) / 5) next = double(c.QuadPart);  // don't race to catch up
            if (double(c.QuadPart) >= next) {
                pull();
                next += block;
                continue;
            }
            LARGE_INTEGER due;
            due.QuadPart = -(std::max)(1ll, static_cast<long long>((next - double(c.QuadPart)) * 1e7 / double(f.QuadPart)));
            const HANDLE waits[] = {out_.event(), timer};
            if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForMultipleObjects(2, waits, FALSE, 1000);
            else Sleep(1);
        }
        if (timer) CloseHandle(timer);
    }

    void run() noexcept {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        DWORD task = 0;
        const HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        HRESULT hr = out_.silent ? S_OK : out_.prefillAndStart();
        int stalls = 0;
        UINT32 left = 0;  // frames of mixed_ not yet written
        while (running_ && !out_.silent && SUCCEEDED(hr)) {
            if (WaitForSingleObject(out_.event(), 1000) != WAIT_OBJECT_0) {
                UINT32 pad = 0;
                hr = out_.padding(pad);  // tells us if the device has gone
                if (SUCCEEDED(hr) && ++stalls >= 2) hr = AUDCLNT_E_DEVICE_INVALIDATED;  // it just went quiet
                continue;
            }
            stalls = 0;
            if (!running_) break;
            UINT32 pad = 0;
            hr = testLose_.exchange(false) ? AUDCLNT_E_DEVICE_INVALIDATED : out_.padding(pad);
            if (FAILED(hr)) break;
            if (pad == 0 && callbacks_ > 4) status_->dropouts = unsigned(++underruns_);
            status_->heartbeat = GetTickCount64();
            askForReset();
            UINT32 want = pad < out_.target ? out_.target - pad : 0;
            while (want && running_) {
                if (!left) {
                    pull();
                    left = UINT32(frames_);
                }
                const UINT32 n = want < left ? want : left;
                hr = out_.write(mixed_.data() + size_t(UINT32(frames_) - left) * 2, n);
                if (FAILED(hr)) break;
                left -= n;
                want -= n;
            }
        }
        out_.stop();
        if (FAILED(hr)) {
            lastError_ = hr;
            resetWanted_ = true;
        }
        if (running_) runSilent();
        status_->heartbeat = 0;
        status_->outPeak[0] = status_->outPeak[1] = status_->inPeak[0] = status_->inPeak[1] = 0.f;
        if (mm) AvRevertMmThreadCharacteristics(mm);
        if (SUCCEEDED(co)) CoUninitialize();
    }

    std::atomic<ULONG> refs_{1};
    Output out_;
    Input in_;
    std::thread thread_, watcher_;
    HANDLE watchQuit_ = nullptr, map_ = nullptr;
    Status unshared_{};
    Status *mapped_ = nullptr, *status_ = &unshared_;
    std::atomic<bool> resetWanted_{false}, lost_{false}, testLose_{false};
    struct Opened {
        std::wstring id;
        unsigned rate = 0, frames = 0;
    } open_;
    std::mutex openLock_;  // guards open_; never taken on the audio thread
    std::atomic<float> gain_{1.f};
    float gainNow_ = 1.f;  // audio thread
    std::vector<ASIOInt32> mem_;
    std::vector<float> mixed_, captured_;
    ASIOCallbacks cb_{};
    HANDLE readyEvent_ = nullptr;
    double rate_ = 48000;
    int frames_ = 0, block_ = 0;
    std::atomic<bool> created_{false};
    bool ready_ = false, timeInfo_ = false;
    bool active_[2][2] = {};
    std::atomic<bool> running_{false}, hostSignals_{false};
    std::atomic<unsigned long long> position_{0}, stamp_{0}, callbacks_{0}, underruns_{0}, late_{0};
    std::atomic<long> lastError_{0};
    char error_[124] = "";
};

class Factory final : public IClassFactory {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = (iid == IID_IUnknown || iid == IID_IClassFactory) ? this : nullptr;
        return *out ? S_OK : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() noexcept override { return 2; }
    ULONG STDMETHODCALLTYPE Release() noexcept override { return 1; }
    HRESULT STDMETHODCALLTYPE CreateInstance(IUnknown* outer, REFIID iid, void** out) noexcept override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        Driver* d = new (std::nothrow) Driver;
        if (!d) return E_OUTOFMEMORY;
        const HRESULT hr = d->QueryInterface(iid, out);
        d->Release();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE LockServer(BOOL lock) noexcept override {
        lock ? ++g_refs : --g_refs;
        return S_OK;
    }
} g_factory;
}  // namespace

STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    return clsid == CLSID_SampleTap ? g_factory.QueryInterface(iid, out) : CLASS_E_CLASSNOTAVAILABLE;
}
// Never unloads early, so g_rate lasts as long as the host does.
STDAPI DllCanUnloadNow() { return S_FALSE; }
