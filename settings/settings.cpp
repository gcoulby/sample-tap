// SampleTap settings window. Changes are saved as soon as they are made.
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <endpointvolume.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <string>
#include <vector>
#include "apps.h"
#include "config.h"
#include "devices.h"
#include "status.h"
using Microsoft::WRL::ComPtr;

namespace {
constexpr wchar_t kClass[] = L"SampleTapSettings", kMeterClass[] = L"SampleTapMeter";
constexpr COLORREF kText = RGB(32, 32, 32), kMuted = RGB(96, 96, 96), kGreen = RGB(16, 124, 65),
                   kAmber = RGB(176, 90, 0), kGrey = RGB(140, 140, 140);
enum { kInput = 100, kOutput, kBuffer, kInMeter, kOutMeterL, kOutMeterR, kInDot, kInText, kOutDot, kOutText, kGain, kGainText, kLabel };
enum { kFastTimer = 1, kSlowTimer };

struct Choice {
    bool isDevice;
    std::wstring id, name, label;
    bool operator==(const Choice& o) const { return isDevice == o.isDevice && id == o.id && label == o.label; }
};

HWND g_wnd;
HFONT g_font, g_bold;
int g_dpi = 96;
Config g_cfg;
ComPtr<IMMDeviceEnumerator> g_enum;
std::vector<Choice> g_inputs, g_outputs;
std::vector<ComPtr<IAudioMeterInformation>> g_inMeters;
std::map<std::wstring, std::wstring> g_descriptions;  // by exe path
bool g_appRunning, g_appHasAudio, g_saveFailed;
ULONGLONG g_lastSound, g_changedAt, g_dropAt, g_clipAt;
unsigned g_drops;
COLORREF g_inColour = kGrey, g_outColour = kGrey;
HANDLE g_map;
const Status* g_status;
const DWORD kSizes[] = {128, 256, 512, 1024};
const wchar_t* const kSizeText[] = {L"128 samples (lightest)", L"256 samples (recommended)", L"512 samples (safer)", L"1024 samples (safest, slower)"};

int px(int v) { return MulDiv(v, g_dpi, 96); }
HWND item(int id) { return GetDlgItem(g_wnd, id); }
// "SteelSeries Sonar - Media (SteelSeries Sonar Virtual Audio Device)" is too long to read.
std::wstring shortName(const std::wstring& s) {
    return s.rfind(L"SteelSeries Sonar - ", 0) == 0 ? s.substr(0, s.find(L" (")) : s;
}

std::wstring processPath(DWORD pid) {
    std::wstring s;
    if (const HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t buf[1024];
        DWORD n = ARRAYSIZE(buf);
        if (QueryFullProcessImageNameW(h, 0, buf, &n)) s.assign(buf, n);
        CloseHandle(h);
    }
    return s;
}

std::wstring appName(const std::wstring& path) {
    const auto known = g_descriptions.find(path);
    if (known != g_descriptions.end()) return known->second;
    std::wstring name;
    DWORD unused = 0;
    if (const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &unused)) {
        std::vector<BYTE> data(size);
        struct { WORD lang, code; }* tr = nullptr;
        UINT len = 0;
        if (GetFileVersionInfoW(path.c_str(), 0, size, data.data()) &&
            VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&tr), &len) && len >= 4) {
            wchar_t key[64];
            swprintf_s(key, L"\\StringFileInfo\\%04x%04x\\FileDescription", tr->lang, tr->code);
            wchar_t* text = nullptr;
            if (VerQueryValueW(data.data(), key, reinterpret_cast<void**>(&text), &len) && len > 1) name = text;
        }
    }
    if (name.empty()) name = path.substr(path.find_last_of(L'\\') + 1);
    return g_descriptions[path] = name;
}

bool processExists(const std::wstring& exe) {
    for (const auto& [pid, p] : listProcesses())
        if (p.exe == exe) return true;
    return false;
}

void fill(int id, std::vector<Choice>& current, std::vector<Choice> next, const std::wstring& selected, bool selectedIsDevice) {
    const HWND box = item(id);
    if (ComboBox_GetDroppedState(box)) return;  // don't move the list under the user's cursor
    if (next != current) {
        current = std::move(next);
        SendMessageW(box, WM_SETREDRAW, FALSE, 0);
        ComboBox_ResetContent(box);
        for (const Choice& c : current) ComboBox_AddString(box, c.label.c_str());
        SendMessageW(box, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(box, nullptr, TRUE);
    }
    int want = -1;
    for (size_t i = 0; i < current.size(); ++i)
        if (current[i].id == selected && current[i].isDevice == selectedIsDevice) want = int(i);
    if (ComboBox_GetCurSel(box) != want) ComboBox_SetCurSel(box, want);
}

void refreshLists() {
    // Windows' audio service may have restarted since last time.
    g_enum.Reset();
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&g_enum)))) return;
    std::map<std::wstring, std::wstring> apps;  // exe -> name
    std::vector<Choice> outputs, inputs;
    g_inMeters.clear();
    g_appHasAudio = false;
    forEachDevice(g_enum.Get(), eRender, [&](IMMDevice* d) {
        const std::wstring name = shortName(deviceName(d));
        // Playing into Sonar's microphone channel would send Maschine to Discord.
        if (name != L"SteelSeries Sonar - Microphone") outputs.push_back({true, deviceId(d), name, name});
        forEachSession(d, [&](DWORD pid, IAudioSessionControl* c, bool) {
            const std::wstring path = processPath(pid);
            if (path.empty()) return;
            const std::wstring exe = lowerCase(path.substr(path.find_last_of(L'\\') + 1));
            if (blockedApp(exe)) return;
            apps[exe] = appName(path);
            if (g_cfg.inputIsDevice || exe != g_cfg.inputId) return;
            g_appHasAudio = true;
            ComPtr<IAudioMeterInformation> m;
            if (SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&m)))) g_inMeters.push_back(m);
        });
        return true;
    });
    // Edge and the current choice are always offered, even when closed.
    apps.emplace(L"msedge.exe", L"Microsoft Edge");
    if (!g_cfg.inputIsDevice) apps.emplace(g_cfg.inputId, g_cfg.inputName);
    for (const auto& [exe, name] : apps) inputs.push_back({false, exe, name, name});
    std::stable_sort(inputs.begin(), inputs.end(), [](const Choice& a, const Choice& b) { return (a.id == L"msedge.exe") > (b.id == L"msedge.exe"); });
    bool inputThere = false;
    forEachDevice(g_enum.Get(), eCapture, [&](IMMDevice* d) {
        const std::wstring name = shortName(deviceName(d)), id = deviceId(d);
        inputThere |= id == g_cfg.inputId;
        inputs.push_back({true, id, name, L"Recording device: " + name});
        return true;
    });
    if (g_cfg.inputIsDevice && !inputThere)
        inputs.push_back({true, g_cfg.inputId, g_cfg.inputName, L"Recording device: " + g_cfg.inputName + L" (not connected)"});
    g_appRunning = g_cfg.inputIsDevice ? inputThere : g_appHasAudio || processExists(g_cfg.inputId);

    std::wstring chosen = g_cfg.outputId;
    if (chosen.empty()) {
        ComPtr<IMMDevice> d;
        bool fell = false;
        if (SUCCEEDED(findOutput(g_enum.Get(), L"", d, fell))) chosen = deviceId(d.Get());
    } else if (std::none_of(outputs.begin(), outputs.end(), [&](const Choice& c) { return c.id == chosen; })) {
        outputs.push_back({true, chosen, g_cfg.outputName, g_cfg.outputName + L" (not connected)"});
    }
    fill(kInput, g_inputs, std::move(inputs), g_cfg.inputId, g_cfg.inputIsDevice != 0);
    fill(kOutput, g_outputs, std::move(outputs), chosen, true);
}

void setText(int id, const std::wstring& s) {
    wchar_t old[512] = L"";
    GetWindowTextW(item(id), old, ARRAYSIZE(old));
    if (s != old) SetWindowTextW(item(id), s.c_str());
}
void setColour(int id, COLORREF& slot, COLORREF c) {
    if (slot == c) return;
    slot = c;
    InvalidateRect(item(id), nullptr, TRUE);
}

bool driverRunning() {
    if (!g_status) {
        g_map = OpenFileMappingW(FILE_MAP_READ, FALSE, statusName());
        if (g_map) g_status = static_cast<const Status*>(MapViewOfFile(g_map, FILE_MAP_READ, 0, 0, sizeof(Status)));
        if (!g_status && g_map) CloseHandle(g_map), g_map = nullptr;
    }
    return g_status && GetTickCount64() - g_status->heartbeat < 1000;
}

void refreshStatus() {
    const ULONGLONG now = GetTickCount64();
    // Input
    std::wstring text;
    COLORREF colour = kGreen;
    if (!g_appRunning) {
        text = g_cfg.inputName + (g_cfg.inputIsDevice ? L" isn't connected." : L" isn't running.");
        colour = kAmber;
    } else if (driverRunning() && g_status->inputState != 1) {
        // 1 is Input::Attached
        text = g_status->inputState == 2 ? g_cfg.inputName + L" can't be captured right now. Retrying..." : L"Waiting for " + g_cfg.inputName + L" to play something...";
        colour = g_status->inputState == 2 ? kAmber : kGrey;
    } else if (g_clipAt && now - g_clipAt < 3000) {
        text = L"Too loud, so recordings will distort. Turn the gain down.";
        colour = kAmber;
    } else if (g_cfg.inputIsDevice) {
        text = g_cfg.inputName + L" is connected.";
    } else if (g_lastSound && now - g_lastSound < 1500) {
        text = g_cfg.inputName + L" is playing." + (driverRunning() ? L" Press record in Maschine to sample it." : L"");
    } else {
        text = g_cfg.inputName + L" is open but silent.";
        colour = kGrey;
    }
    setText(kInText, text);
    setColour(kInDot, g_inColour, colour);

    // Output
    colour = kGreen;
    if (g_saveFailed) {
        text = L"Your change couldn't be saved. Close this window, open it again and retry.";
        colour = kAmber;
    } else if (!driverRunning()) {
        text = L"Maschine isn't using SampleTap right now. In Maschine, open Preferences > Audio and choose ASIO, then SampleTap.";
        colour = kGrey;
        g_drops = 0;
    } else {
        const unsigned drops = g_status->dropouts;
        if (drops > g_drops) g_dropAt = now;
        g_drops = drops;
        const std::wstring playing = shortName(g_status->outputName);
        const bool pending = g_status->frames != g_cfg.frames || (!g_cfg.outputId.empty() && !g_status->fellBack && g_cfg.outputId != g_status->outputId);
        if (pending) {
            if (now - g_changedAt < 3000) {
                text = L"Applying your change...";
                colour = kGrey;
            } else {
                text = L"Maschine hasn't picked up your change. Restart Maschine to apply it.";
                colour = kAmber;
            }
        } else if (g_status->fellBack == kOutputLost) {
            text = (g_cfg.outputName.empty() ? std::wstring(L"The output") : g_cfg.outputName) + L" isn't available, so Maschine is silent. Sound returns by itself when it's back.";
            colour = kAmber;
        } else if (g_status->fellBack) {
            text = g_cfg.outputName + L" isn't connected. Playing through " + playing + L" instead.";
            colour = kAmber;
        } else if (g_dropAt && now - g_dropAt < 10000) {
            text = L"Some sound dropped out. Try a larger buffer.";
            colour = kAmber;
        } else {
            const unsigned rate = (std::max)(1u, g_status->rate.load());
            text = L"Playing through " + playing + L". Delay is about " + std::to_wstring((g_status->latencyFrames * 1000 + rate / 2) / rate) +
                   L" ms, plus any delay in the device itself.";
        }
    }
    setText(kOutText, text);
    setColour(kOutDot, g_outColour, colour);
}

void setMeter(int id, float peak) {
    const float db = peak > 0.001f ? 20 * std::log10(peak) : -60.f;
    const int v = std::clamp(int((db + 60) / 60 * 1000), 0, 1000);
    const HWND m = item(id);
    if (GetWindowLongPtrW(m, GWLP_USERDATA) == v) return;
    SetWindowLongPtrW(m, GWLP_USERDATA, v);
    InvalidateRect(m, nullptr, FALSE);
}
void refreshMeters() {
    static float held = 0;
    float peak = 0;
    for (const auto& m : g_inMeters) {
        float p = 0;
        if (SUCCEEDED(m->GetPeakValue(&p))) peak = (std::max)(peak, p);
    }
    const float gain = std::pow(10.f, float(g_cfg.gain) / 20.f);
    peak *= gain;
    // While Maschine is running, show exactly what it receives.
    if (driverRunning()) peak = (std::max)(g_status->inPeak[0].load(), g_status->inPeak[1].load());
    if (peak > 0.0005f * gain) g_lastSound = GetTickCount64();
    if (peak > 1.f) g_clipAt = GetTickCount64();
    held = (std::max)(peak, held * 0.88f);
    setMeter(kInMeter, held);
    const bool on = driverRunning();
    setMeter(kOutMeterL, on ? g_status->outPeak[0].load() : 0.f);
    setMeter(kOutMeterR, on ? g_status->outPeak[1].load() : 0.f);
}

LRESULT CALLBACK meterProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) return 1;
    if (msg != WM_PAINT) return DefWindowProcW(w, msg, wp, lp);
    PAINTSTRUCT ps;
    const HDC dc = BeginPaint(w, &ps);
    RECT r;
    GetClientRect(w, &r);
    const auto level = int(GetWindowLongPtrW(w, GWLP_USERDATA));
    const auto part = [&](int from, int to, COLORREF c) {
        RECT q = r;
        q.left = MulDiv(r.right, from, 1000);
        q.right = MulDiv(r.right, to, 1000);
        SetDCBrushColor(dc, c);
        if (q.right > q.left) FillRect(dc, &q, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    };
    // Green to -12 dB, amber to -3 dB, then red.
    part(0, (std::min)(level, 800), RGB(34, 150, 84));
    if (level > 800) part(800, (std::min)(level, 950), RGB(214, 146, 0));
    if (level > 950) part(950, level, RGB(200, 40, 40));
    part(level, 1000, RGB(229, 229, 229));
    EndPaint(w, &ps);
    return 0;
}

void layout() {
    if (g_font) DeleteObject(g_font);
    if (g_bold) DeleteObject(g_bold);
    LOGFONTW f{};
    f.lfHeight = -px(14);
    f.lfQuality = CLEARTYPE_QUALITY;
    wcscpy_s(f.lfFaceName, L"Segoe UI");
    g_font = CreateFontIndirectW(&f);
    f.lfWeight = FW_SEMIBOLD;
    g_bold = CreateFontIndirectW(&f);
    struct Place { int id, x, y, w, h; };
    static constexpr Place places[] = {
        {kLabel, 20, 16, 400, 20},      {kInput, 20, 40, 420, 300},     {kLabel + 4, 20, 80, 40, 20},
        {kGain, 60, 76, 316, 30},       {kGainText, 380, 80, 60, 20},   {kInMeter, 20, 114, 420, 8},
        {kInDot, 20, 130, 14, 20},      {kInText, 38, 130, 402, 40},
        {kLabel + 1, 20, 186, 400, 20}, {kOutput, 20, 210, 420, 300},   {kOutMeterL, 20, 248, 420, 8},
        {kOutMeterR, 20, 259, 420, 8},  {kOutDot, 20, 275, 14, 20},     {kOutText, 38, 275, 402, 60},
        {kLabel + 2, 20, 347, 400, 20}, {kBuffer, 20, 371, 260, 200},   {kLabel + 3, 20, 407, 420, 40},
    };
    for (const Place& p : places) {
        SetWindowPos(item(p.id), nullptr, px(p.x), px(p.y), px(p.w), px(p.h), SWP_NOZORDER | SWP_NOACTIVATE);
        const bool heading = p.id >= kLabel && p.id < kLabel + 3;
        SendMessageW(item(p.id), WM_SETFONT, reinterpret_cast<WPARAM>(heading ? g_bold : g_font), TRUE);
    }
}

void showGain() {
    setText(kGainText, (g_cfg.gain > 0 ? L"+" : L"") + std::to_wstring(g_cfg.gain) + L" dB");
}

void create(HWND w) {
    g_wnd = w;
    const auto add = [&](const wchar_t* cls, const wchar_t* text, int id, DWORD style) {
        CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, w, reinterpret_cast<HMENU>(INT_PTR(id)), GetModuleHandleW(nullptr), nullptr);
    };
    constexpr DWORD combo = CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL;
    add(L"STATIC", L"Sample from", kLabel, SS_NOPREFIX);
    add(L"COMBOBOX", L"", kInput, combo);
    add(L"STATIC", L"Gain", kLabel + 4, SS_NOPREFIX);
    add(TRACKBAR_CLASSW, L"Gain", kGain, TBS_HORZ | TBS_BOTTOM | WS_TABSTOP);
    add(L"STATIC", L"", kGainText, SS_NOPREFIX | SS_RIGHT);
    add(kMeterClass, L"Input level", kInMeter, 0);
    add(L"STATIC", L"\x25CF", kInDot, SS_NOPREFIX);
    add(L"STATIC", L"", kInText, SS_NOPREFIX);
    add(L"STATIC", L"Play Maschine through", kLabel + 1, SS_NOPREFIX);
    add(L"COMBOBOX", L"", kOutput, combo);
    add(kMeterClass, L"Output level, left", kOutMeterL, 0);
    add(kMeterClass, L"Output level, right", kOutMeterR, 0);
    add(L"STATIC", L"\x25CF", kOutDot, SS_NOPREFIX);
    add(L"STATIC", L"", kOutText, SS_NOPREFIX);
    add(L"STATIC", L"Buffer size", kLabel + 2, SS_NOPREFIX);
    add(L"COMBOBOX", L"", kBuffer, combo);
    add(L"STATIC", L"If you hear crackling, choose a larger buffer. Larger buffers make the pads respond a little later.", kLabel + 3, SS_NOPREFIX);
    const HWND gain = item(kGain);
    SendMessageW(gain, TBM_SETRANGEMIN, FALSE, kMinGain);
    SendMessageW(gain, TBM_SETRANGEMAX, FALSE, kMaxGain);
    SendMessageW(gain, TBM_SETPAGESIZE, 0, 6);
    SendMessageW(gain, TBM_SETTIC, 0, 0);
    SendMessageW(gain, TBM_SETPOS, TRUE, g_cfg.gain);
    showGain();
    int pick = -1;
    for (int i = 0; i < int(ARRAYSIZE(kSizes)); ++i) {
        ComboBox_AddString(item(kBuffer), kSizeText[i]);
        if (kSizes[i] == g_cfg.frames) pick = i;
    }
    ComboBox_SetCurSel(item(kBuffer), pick);
    layout();
    refreshLists();
    refreshStatus();
    SetTimer(w, kFastTimer, 33, nullptr);
    SetTimer(w, kSlowTimer, 1500, nullptr);
}

void choose(int id) {
    const int i = ComboBox_GetCurSel(item(id));
    if (i < 0) return;
    if (id == kBuffer && size_t(i) < ARRAYSIZE(kSizes)) {
        g_cfg.frames = kSizes[i];
    } else if (id == kOutput && size_t(i) < g_outputs.size()) {
        g_cfg.outputId = g_outputs[i].id;
        g_cfg.outputName = g_outputs[i].name;
    } else if (id == kInput && size_t(i) < g_inputs.size()) {
        g_cfg.inputIsDevice = g_inputs[i].isDevice;
        g_cfg.inputId = g_inputs[i].id;
        g_cfg.inputName = g_inputs[i].name;
        g_lastSound = 0;
    }
    g_saveFailed = !saveConfig(g_cfg);
    g_changedAt = GetTickCount64();
    refreshLists();
    refreshStatus();
}

LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE:
            create(w);
            return 0;
        case WM_TIMER:
            if (wp == kFastTimer) {
                refreshMeters();
                refreshStatus();
            } else {
                refreshLists();
            }
            return 0;
        case WM_HSCROLL:
            if (reinterpret_cast<HWND>(lp) == item(kGain)) {
                const int gain = int(SendMessageW(item(kGain), TBM_GETPOS, 0, 0));
                if (gain == g_cfg.gain) return 0;
                g_cfg.gain = gain;
                g_clipAt = 0;
                g_saveFailed = !saveConfig(g_cfg);
                showGain();
            }
            return 0;
        case WM_COMMAND:
            if (HIWORD(wp) == CBN_SELCHANGE) choose(LOWORD(wp));
            return 0;
        case WM_CTLCOLORSTATIC: {
            const int id = GetDlgCtrlID(reinterpret_cast<HWND>(lp));
            const HDC dc = reinterpret_cast<HDC>(wp);
            SetTextColor(dc, id == kInDot ? g_inColour : id == kOutDot ? g_outColour : id == kLabel + 3 ? kMuted : kText);
            SetBkColor(dc, RGB(255, 255, 255));
            return reinterpret_cast<LRESULT>(GetStockObject(WHITE_BRUSH));
        }
        case WM_DPICHANGED: {
            g_dpi = HIWORD(wp);
            const RECT& r = *reinterpret_cast<RECT*>(lp);
            SetWindowPos(w, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
            layout();
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}
}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    // The installer looks for this name to know the window is open.
    CreateMutexW(nullptr, FALSE, testing() ? L"SampleTapSettingsTest" : L"SampleTapSettingsOpen");
    if (!testing() && GetLastError() == ERROR_ALREADY_EXISTS) {
        if (const HWND other = FindWindowW(kClass, nullptr)) {
            ShowWindow(other, SW_RESTORE);
            SetForegroundWindow(other);
        }
        return 0;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    const INITCOMMONCONTROLSEX bars{sizeof bars, ICC_BAR_CLASSES};
    InitCommonControlsEx(&bars);
    g_cfg = loadConfig();

    WNDCLASSEXW c{};
    c.cbSize = sizeof c;
    c.hInstance = inst;
    c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    c.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    c.hbrBackground = static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH));
    c.lpfnWndProc = meterProc;
    c.lpszClassName = kMeterClass;
    RegisterClassExW(&c);
    c.lpfnWndProc = proc;
    c.lpszClassName = kClass;
    RegisterClassExW(&c);

    g_dpi = int(GetDpiForSystem());
    constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT r{0, 0, px(460), px(460)};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, UINT(g_dpi));
    const HWND w = CreateWindowExW(0, kClass, L"SampleTap", style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    if (!w) return 1;
    // The window may have opened on a monitor with a different scale.
    if (const int dpi = int(GetDpiForWindow(w)); dpi != g_dpi) {
        g_dpi = dpi;
        r = {0, 0, px(460), px(460)};
        AdjustWindowRectExForDpi(&r, style, FALSE, 0, UINT(dpi));
        SetWindowPos(w, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
        layout();
    }
    ShowWindow(w, show);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(w, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    g_inMeters.clear();
    g_enum.Reset();
    CoUninitialize();
    return 0;
}
