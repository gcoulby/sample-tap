// SampleTap settings window. Changes are saved as soon as they are made.
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <endpointvolume.h>
#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>
namespace Gdiplus {
using std::max;
using std::min;
}
#include <gdiplus.h>
#include "apps.h"
#include "config.h"
#include "devices.h"
#include "status.h"
#include "update.h"
using Microsoft::WRL::ComPtr;
using Gdiplus::Color, Gdiplus::Graphics, Gdiplus::GraphicsPath, Gdiplus::Pen, Gdiplus::PointF, Gdiplus::RectF, Gdiplus::SolidBrush,
    Gdiplus::SmoothingModeAntiAlias, Gdiplus::PixelOffsetModeHalf, Gdiplus::FlushIntentionSync;

namespace {
constexpr wchar_t kClass[] = L"SampleTapSettings", kMeterClass[] = L"SampleTapMeter";
enum Tone { kGrey, kGreen, kAmber };
enum { kInput = 100, kOutput, kBuffer, kInMeter, kOutMeterL, kOutMeterR, kInDot, kInText, kOutDot, kOutText, kGain, kGainText, kFoot, kUpdate, kLabel };
enum { kFastTimer = 1, kSlowTimer, kUpdateTimer };
enum { kChecked = WM_APP, kDownloaded };

struct Choice {
    bool isDevice;
    std::wstring id, name, label;
    bool operator==(const Choice& o) const { return isDevice == o.isDevice && id == o.id && label == o.label; }
};

HWND g_wnd;
HFONT g_font, g_bold, g_small;
int g_dpi = 96;
Config g_cfg;
ComPtr<IMMDeviceEnumerator> g_enum;
std::vector<Choice> g_inputs, g_outputs;
std::vector<ComPtr<IAudioMeterInformation>> g_inMeters;
std::map<std::wstring, std::wstring> g_descriptions;  // by exe path
bool g_appRunning, g_appHasAudio, g_saveFailed;
ULONGLONG g_lastSound, g_changedAt, g_dropAt, g_clipAt;
unsigned g_drops;
Tone g_inColour = kGrey, g_outColour = kGrey;
HANDLE g_map;
const Status* g_status;
const DWORD kSizes[] = {128, 256, 512, 1024};
const wchar_t* const kSizeText[] = {L"128 samples (lightest)", L"256 samples (recommended)", L"512 samples (safer)", L"1024 samples (safest, slower)"};

// Colours for the current Windows mode.
struct Palette {
    COLORREF back, card, cardEdge, text, muted, field, fieldHot, fieldEdge, hot, track, knob, good, warn, meterWarn, meterHot, onGood;
};
constexpr Palette kLight = {RGB(243, 243, 243), RGB(255, 255, 255), RGB(229, 229, 229), RGB(27, 27, 27),   RGB(96, 96, 96),
                            RGB(251, 251, 251), RGB(245, 245, 245), RGB(209, 209, 209), RGB(238, 238, 238), RGB(225, 225, 225),
                            RGB(255, 255, 255), RGB(15, 123, 69),   RGB(157, 93, 0),    RGB(214, 146, 0),   RGB(196, 43, 28),
                            RGB(255, 255, 255)};
constexpr Palette kDark = {RGB(32, 32, 32),    RGB(43, 43, 43),    RGB(56, 56, 56),    RGB(255, 255, 255), RGB(197, 197, 197),
                           RGB(55, 55, 55),    RGB(62, 62, 62),    RGB(78, 78, 78),    RGB(69, 69, 69),    RGB(74, 74, 74),
                           RGB(69, 69, 69),    RGB(76, 195, 138),  RGB(252, 185, 70),  RGB(240, 178, 50),  RGB(255, 110, 100),
                           RGB(16, 32, 24)};
Palette g_pal = kLight;
HBRUSH g_cardBrush, g_fieldBrush, g_backBrush;
HWND g_hover;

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

Color colour(COLORREF c) { return Color(GetRValue(c), GetGValue(c), GetBValue(c)); }

// Paints through an off-screen bitmap, so nothing flickers.
template <class F> LRESULT paint(HWND w, COLORREF back, F draw) {
    PAINTSTRUCT ps;
    const HDC dc = BeginPaint(w, &ps);
    RECT r;
    GetClientRect(w, &r);
    const HDC mem = CreateCompatibleDC(dc);
    const HBITMAP bmp = CreateCompatibleBitmap(dc, r.right, r.bottom);
    const HGDIOBJ old = SelectObject(mem, bmp);
    SetDCBrushColor(mem, back);
    FillRect(mem, &r, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
    {
        Graphics g(mem);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetPixelOffsetMode(PixelOffsetModeHalf);
        draw(mem, g, r);
    }
    BitBlt(dc, 0, 0, r.right, r.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(w, &ps);
    return 0;
}
void roundRect(GraphicsPath& p, float x, float y, float w, float h, float r) {
    const float d = (std::min)(2 * r, (std::min)(w, h));
    p.AddArc(x, y, d, d, 180, 90);
    p.AddArc(x + w - d, y, d, d, 270, 90);
    p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    p.AddArc(x, y + h - d, d, d, 90, 90);
    p.CloseFigure();
}
void fillRound(Graphics& g, float x, float y, float w, float h, float r, COLORREF fill) {
    GraphicsPath p;
    roundRect(p, x, y, w, h, r);
    SolidBrush b(colour(fill));
    g.FillPath(&b, &p);
}
void fillRound(Graphics& g, float x, float y, float w, float h, float r, COLORREF fill, COLORREF edge, float line = 1) {
    fillRound(g, x, y, w, h, r, edge);
    fillRound(g, x + line, y + line, w - 2 * line, h - 2 * line, r - line, fill);
}
void drawText(HDC dc, const wchar_t* text, RECT r, COLORREF c, UINT align = DT_LEFT) {
    const HGDIOBJ old = SelectObject(dc, g_font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, c);
    DrawTextW(dc, text, -1, &r, align | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, old);
}
LRESULT paintCombo(HWND w, bool focus) {
    return paint(w, g_pal.card, [&](HDC dc, Graphics& g, const RECT& r) {
        const bool hot = g_hover == w || ComboBox_GetDroppedState(w);
        fillRound(g, 0, 0, float(r.right), float(r.bottom), float(px(5)), hot ? g_pal.fieldHot : g_pal.field,
                  focus ? g_pal.good : g_pal.fieldEdge, focus ? float(px(2)) : 1.f);
        const float x = float(r.right - px(20)), y = r.bottom / 2.f, s = float(px(4));
        Pen pen(colour(g_pal.muted), px(3) / 2.f);
        const PointF chevron[] = {{x - s, y - s / 2}, {x, y + s / 2}, {x + s, y - s / 2}};
        g.DrawLines(&pen, chevron, 3);
        g.Flush(FlushIntentionSync);
        wchar_t text[512] = L"";
        GetWindowTextW(w, text, ARRAYSIZE(text));
        drawText(dc, text, {px(12), 0, r.right - px(34), r.bottom}, g_pal.text);
    });
}
LRESULT paintButton(HWND w, bool focus) {
    return paint(w, g_pal.back, [&](HDC dc, Graphics& g, const RECT& r) {
        const bool on = IsWindowEnabled(w) != 0;
        fillRound(g, 0, 0, float(r.right), float(r.bottom), float(px(5)), on ? g_pal.good : g_pal.track, focus ? g_pal.text : on ? g_pal.good : g_pal.track,
                  focus ? float(px(2)) : 1.f);
        g.Flush(FlushIntentionSync);
        wchar_t text[64] = L"";
        GetWindowTextW(w, text, ARRAYSIZE(text));
        drawText(dc, text, r, on ? g_pal.onGood : g_pal.muted, DT_CENTER);
    });
}
LRESULT paintSlider(HWND w, bool focus) {
    return paint(w, g_pal.card, [&](HDC, Graphics& g, const RECT& r) {
        RECT thumb{}, groove{};
        SendMessageW(w, TBM_GETTHUMBRECT, 0, reinterpret_cast<LPARAM>(&thumb));
        SendMessageW(w, TBM_GETCHANNELRECT, 0, reinterpret_cast<LPARAM>(&groove));
        const float x = (thumb.left + thumb.right) / 2.f, y = r.bottom / 2.f, t = float(px(4)), big = float(px(20));
        const float half = (thumb.right - thumb.left) / 2.f, from = groove.left + half, to = groove.right - half;
        fillRound(g, float(groove.left), y - t / 2, float(groove.right - groove.left), t, t / 2, g_pal.track);
        fillRound(g, float(groove.left), y - t / 2, x - groove.left, t, t / 2, g_pal.good);
        // Marks 0 dB: the sound unchanged.
        SolidBrush mark(colour(g_pal.muted));
        const float zero = from + (to - from) * -kMinGain / (kMaxGain - kMinGain);
        g.FillRectangle(&mark, zero - px(1) / 2.f, y + px(8), float(px(1)), float(px(4)));
        fillRound(g, x - big / 2, y - big / 2, big, big, big / 2, g_pal.knob, focus ? g_pal.text : g_pal.fieldEdge, focus ? float(px(2)) : 1.f);
        const float dot = float(px(g_hover == w || GetCapture() == w ? 13 : 11));
        fillRound(g, x - dot / 2, y - dot / 2, dot, dot, dot / 2, g_pal.good);
    });
}

bool darkMode() {
    DWORD light = 1, size = sizeof light;
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                 RRF_RT_REG_DWORD, nullptr, &light, &size);
    if (testing()) readConfigNumber(L"TestLightTheme", light);
    return !light;
}
void applyTheme() {
    HIGHCONTRASTW hc{};
    hc.cbSize = sizeof hc;
    const bool contrast = SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON);
    const BOOL dark = !contrast && darkMode();
    g_pal = dark ? kDark : kLight;
    if (contrast) {
        const COLORREF back = GetSysColor(COLOR_WINDOW), text = GetSysColor(COLOR_WINDOWTEXT), pick = GetSysColor(COLOR_HOTLIGHT);
        g_pal = {back, back, text, text, text, back, back, text, back, back, back, pick, text, pick, pick, back};
    }
    if (g_cardBrush) DeleteObject(g_cardBrush);
    if (g_fieldBrush) DeleteObject(g_fieldBrush);
    if (g_backBrush) DeleteObject(g_backBrush);
    g_backBrush = CreateSolidBrush(g_pal.back);
    g_cardBrush = CreateSolidBrush(g_pal.card);
    g_fieldBrush = CreateSolidBrush(g_pal.field);
    // Windows versions without these simply keep the standard title bar.
    DwmSetWindowAttribute(g_wnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof dark);
    const COLORREF caption = contrast ? DWMWA_COLOR_DEFAULT : g_pal.back, title = contrast ? DWMWA_COLOR_DEFAULT : g_pal.text;
    DwmSetWindowAttribute(g_wnd, DWMWA_CAPTION_COLOR, &caption, sizeof caption);
    DwmSetWindowAttribute(g_wnd, DWMWA_TEXT_COLOR, &title, sizeof title);
    for (const int id : {kInput, kOutput, kBuffer}) {
        COMBOBOXINFO info{};
        info.cbSize = sizeof info;
        if (!GetComboBoxInfo(item(id), &info)) continue;
        SetWindowTheme(info.hwndList, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr);  // scroll bar
        const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
        DwmSetWindowAttribute(info.hwndList, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof corner);
        DwmSetWindowAttribute(info.hwndList, DWMWA_BORDER_COLOR, &g_pal.fieldEdge, sizeof g_pal.fieldEdge);
    }
    RedrawWindow(g_wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_FRAME);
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
void setColour(int id, Tone& slot, Tone c) {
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
    Tone tone = kGreen;
    if (!g_appRunning) {
        text = g_cfg.inputName + (g_cfg.inputIsDevice ? L" isn't connected." : L" isn't running.");
        tone = kAmber;
    } else if (driverRunning() && g_status->inputState != 1) {
        // 1 is Input::Attached
        text = g_status->inputState == 2 ? g_cfg.inputName + L" can't be captured right now. Retrying..." : L"Waiting for " + g_cfg.inputName + L" to play something...";
        tone = g_status->inputState == 2 ? kAmber : kGrey;
    } else if (g_clipAt && now - g_clipAt < 3000) {
        text = L"Too loud, so recordings will distort. Turn the gain down.";
        tone = kAmber;
    } else if (g_cfg.inputIsDevice) {
        text = g_cfg.inputName + L" is connected.";
    } else if (g_lastSound && now - g_lastSound < 1500) {
        text = g_cfg.inputName + L" is playing." + (driverRunning() ? L" Press record in Maschine to sample it." : L"");
    } else {
        text = g_cfg.inputName + L" is open but silent.";
        tone = kGrey;
    }
    setText(kInText, text);
    setColour(kInDot, g_inColour, tone);

    // Output
    tone = kGreen;
    if (g_saveFailed) {
        text = L"Your change couldn't be saved. Close this window, open it again and retry.";
        tone = kAmber;
    } else if (!driverRunning()) {
        text = L"Maschine isn't using SampleTap right now. In Maschine, open Preferences > Audio and choose ASIO, then SampleTap.";
        tone = kGrey;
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
                tone = kGrey;
            } else {
                text = L"Maschine hasn't picked up your change. Restart Maschine to apply it.";
                tone = kAmber;
            }
        } else if (g_status->fellBack == kOutputLost) {
            text = (g_cfg.outputName.empty() ? std::wstring(L"The output") : g_cfg.outputName) + L" isn't available, so Maschine is silent. Sound returns by itself when it's back.";
            tone = kAmber;
        } else if (g_status->fellBack) {
            text = g_cfg.outputName + L" isn't connected. Playing through " + playing + L" instead.";
            tone = kAmber;
        } else if (g_dropAt && now - g_dropAt < 10000) {
            text = L"Some sound dropped out. Try a larger buffer.";
            tone = kAmber;
        } else {
            const unsigned rate = (std::max)(1u, g_status->rate.load());
            text = L"Playing through " + playing + L". Delay is about " + std::to_wstring((g_status->latencyFrames * 1000 + rate / 2) / rate) +
                   L" ms, plus any delay in the device itself.";
        }
    }
    setText(kOutText, text);
    setColour(kOutDot, g_outColour, tone);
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
    return paint(w, g_pal.card, [&](HDC, Graphics& g, const RECT& r) {
        const auto level = int(GetWindowLongPtrW(w, GWLP_USERDATA));
        GraphicsPath bar;
        roundRect(bar, 0, 0, float(r.right), float(r.bottom), r.bottom / 2.f);
        SolidBrush track(colour(g_pal.track));
        g.FillPath(&track, &bar);
        // Green to -12 dB, amber to -3 dB, then red.
        const auto part = [&](int from, int to, COLORREF c) {
            if (level <= from) return;
            SolidBrush b(colour(c));
            GraphicsPath cut;
            const float right = r.right * (std::min)(level, to) / 1000.f;
            roundRect(cut, 0, 0, (std::max)(right, float(r.bottom)), float(r.bottom), r.bottom / 2.f);
            g.SetClip(RectF(r.right * from / 1000.f, 0, float(r.right), float(r.bottom)));
            g.FillPath(&b, &cut);
            g.ResetClip();
        };
        part(0, 800, g_pal.good);
        part(800, 950, g_pal.meterWarn);
        part(950, 1000, g_pal.meterHot);
    });
}

bool showFocus(HWND w) { return GetFocus() == w && !(SendMessageW(w, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS); }

// The controls stay standard ones, so keyboard and screen readers work; only the look is ours.
LRESULT CALLBACK controlProc(HWND w, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR kind, DWORD_PTR) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            return kind == kUpdate ? paintButton(w, showFocus(w)) : kind == kGain ? paintSlider(w, showFocus(w)) : paintCombo(w, showFocus(w));
        case WM_MOUSEMOVE:
            if (g_hover != w) {
                g_hover = w;
                TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, w, 0};
                TrackMouseEvent(&t);
                InvalidateRect(w, nullptr, FALSE);
            }
            break;
        case WM_MOUSELEAVE:
            if (g_hover == w) g_hover = nullptr;
            break;
        case WM_NCDESTROY:
            RemoveWindowSubclass(w, controlProc, kind);
            break;
    }
    const LRESULT r = DefSubclassProc(w, msg, wp, lp);
    switch (msg) {
        case WM_MOUSELEAVE: case WM_SETFOCUS: case WM_KILLFOCUS: case WM_LBUTTONDOWN: case WM_LBUTTONUP:
        case WM_KEYDOWN: case WM_KEYUP: case WM_UPDATEUISTATE: case WM_MOUSEWHEEL: case WM_CAPTURECHANGED:
        case CB_SETCURSEL: case CB_SHOWDROPDOWN: case TBM_SETPOS: case WM_ENABLE: case WM_SETTEXT:
            InvalidateRect(w, nullptr, FALSE);
    }
    return r;
}

// One entry in an open list. The closed box is painted by paintCombo.
void drawListItem(const DRAWITEMSTRUCT& d) {
    if (d.CtlType == ODT_BUTTON || (d.itemState & ODS_COMBOBOXEDIT)) {
        InvalidateRect(d.hwndItem, nullptr, FALSE);
        return;
    }
    const int w = d.rcItem.right - d.rcItem.left, h = d.rcItem.bottom - d.rcItem.top;
    const HDC mem = CreateCompatibleDC(d.hDC);
    const HBITMAP bmp = CreateCompatibleBitmap(d.hDC, w, h);
    const HGDIOBJ old = SelectObject(mem, bmp);
    RECT r{0, 0, w, h};
    FillRect(mem, &r, g_fieldBrush);
    if (int(d.itemID) >= 0) {
        const bool chosen = ComboBox_GetCurSel(d.hwndItem) == int(d.itemID), hot = (d.itemState & ODS_SELECTED) != 0;
        {
            Graphics g(mem);
            g.SetSmoothingMode(SmoothingModeAntiAlias);
            if (hot) fillRound(g, float(px(4)), float(px(2)), float(w - px(8)), float(h - px(4)), float(px(4)), g_pal.hot);
            if (chosen) fillRound(g, float(px(4)), h / 2.f - px(8), float(px(3)), float(px(16)), px(3) / 2.f, g_pal.good);
        }
        wchar_t text[512] = L"";
        if (SendMessageW(d.hwndItem, CB_GETLBTEXTLEN, d.itemID, 0) < LRESULT(ARRAYSIZE(text)))
            SendMessageW(d.hwndItem, CB_GETLBTEXT, d.itemID, reinterpret_cast<LPARAM>(text));
        r.left = px(14);
        r.right -= px(10);
        drawText(mem, text, r, g_pal.text);
    }
    BitBlt(d.hDC, d.rcItem.left, d.rcItem.top, w, h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
}

constexpr int kWidth = 480, kHeight = 592;
struct Card { int y, h; };
constexpr Card kCards[] = {{4, 200}, {216, 176}, {404, 132}};

void layout() {
    if (g_font) DeleteObject(g_font);
    if (g_bold) DeleteObject(g_bold);
    if (g_small) DeleteObject(g_small);
    const auto font = [](int size, int weight, const wchar_t* face) {
        LOGFONTW f{};
        f.lfHeight = -px(size);
        f.lfWeight = weight;
        f.lfQuality = CLEARTYPE_QUALITY;
        wcscpy_s(f.lfFaceName, face);
        return CreateFontIndirectW(&f);
    };
    g_font = font(14, FW_NORMAL, L"Segoe UI Variable Text");
    g_bold = font(15, FW_SEMIBOLD, L"Segoe UI Variable Text Semibold");
    g_small = font(13, FW_NORMAL, L"Segoe UI Variable Text");
    struct Place { int id, x, y, w, h; };
    static constexpr int a = kCards[0].y, b = kCards[1].y, c = kCards[2].y;
    static constexpr Place places[] = {
        {kLabel, 32, a + 14, 400, 22},      {kInput, 32, a + 44, 416, 320},      {kLabel + 4, 32, a + 93, 40, 20},
        {kGain, 72, a + 88, 312, 30},       {kGainText, 388, a + 93, 60, 20},    {kInMeter, 32, a + 128, 416, 6},
        {kInDot, 32, a + 146, 14, 20},      {kInText, 50, a + 146, 398, 40},
        {kLabel + 1, 32, b + 14, 400, 22},  {kOutput, 32, b + 44, 416, 320},     {kOutMeterL, 32, b + 92, 416, 6},
        {kOutMeterR, 32, b + 102, 416, 6},  {kOutDot, 32, b + 120, 14, 20},      {kOutText, 50, b + 120, 398, 42},
        {kLabel + 2, 32, c + 14, 400, 22},  {kBuffer, 32, c + 44, 416, 220},     {kLabel + 3, 32, c + 84, 416, 38},
        {kFoot, 20, c + 148, 310, 20},      {kUpdate, 344, c + 142, 120, 32},
    };
    for (const Place& p : places) {
        const HWND h = item(p.id);
        const bool heading = p.id >= kLabel && p.id < kLabel + 3, hint = p.id == kLabel + 3 || p.id == kFoot;
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(heading ? g_bold : hint ? g_small : g_font), TRUE);
        if (p.id == kInput || p.id == kOutput || p.id == kBuffer) {
            SendMessageW(h, CB_SETITEMHEIGHT, WPARAM(-1), px(26));
            SendMessageW(h, CB_SETITEMHEIGHT, 0, px(34));
        }
        if (p.id == kGain) SendMessageW(h, TBM_SETTHUMBLENGTH, px(20), 0);
        SetWindowPos(h, nullptr, px(p.x), px(p.y), px(p.w), px(p.h), SWP_NOZORDER | SWP_NOACTIVATE);
    }
    InvalidateRect(g_wnd, nullptr, TRUE);
}

void paintWindow(HWND w) {
    paint(w, g_pal.back, [](HDC, Graphics& g, const RECT&) {
        for (const Card& c : kCards) {
            fillRound(g, float(px(16)), float(px(c.y)), float(px(kWidth - 32)), float(px(c.h)), float(px(8)), g_pal.card, g_pal.cardEdge);
        }
    });
}

// Updates. The slow parts run on their own thread and report back with a message.
Version g_latest;

void showFoot(const std::wstring& text, bool offer) {
    setText(kFoot, text);
    ShowWindow(item(kUpdate), offer ? SW_SHOWNA : SW_HIDE);
    EnableWindow(item(kUpdate), offer);
}
void checkForUpdate() {
    std::thread([w = g_wnd] {
        Version v;
        const bool reached = latestVersion(v);
        // Version parts fit in 10 bits each, so the result travels in the message itself.
        PostMessageW(w, kChecked, reached, LPARAM(v.major << 20 | (v.minor & 1023) << 10 | (v.patch & 1023)));
    }).detach();
}
void checked(bool reached, LPARAM packed) {
    const Version v{unsigned(packed) >> 20, unsigned(packed) >> 10 & 1023, unsigned(packed) & 1023}, mine = thisVersion();
    if (IsWindowVisible(item(kUpdate))) return;  // already offered
    if (reached && v > mine) {
        g_latest = v;
        showFoot(L"Version " + v.text() + L" is available.", true);
    } else {
        showFoot(L"Version " + mine.text() + (reached ? L". Up to date." : L". Couldn't check for updates."), false);
    }
}
void startUpdate() {
    EnableWindow(item(kUpdate), FALSE);
    setText(kFoot, L"Downloading version " + g_latest.text() + L"...");
    std::thread([w = g_wnd, v = g_latest] {
        std::wstring file;
        try {
            file = downloadInstaller(v);
        } catch (...) {
        }
        PostMessageW(w, kDownloaded, 0, reinterpret_cast<LPARAM>(new std::wstring(std::move(file))));
    }).detach();
}
void downloaded(const std::wstring& file) {
    if (file.empty()) return showFoot(L"The download failed. Try again later.", true);
    if (testing()) return showFoot(file, true);
    SHELLEXECUTEINFOW run{};
    run.cbSize = sizeof run;
    run.fMask = SEE_MASK_NOASYNC;
    run.hwnd = g_wnd;
    run.lpFile = file.c_str();
    run.lpParameters = L"/SILENT";  // progress only; it reopens this window when done
    run.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&run)) DestroyWindow(g_wnd);  // its files can't be replaced while it runs
    else showFoot(L"Version " + g_latest.text() + L" wasn't installed.", true);
}

void showGain() {
    setText(kGainText, (g_cfg.gain > 0 ? L"+" : L"") + std::to_wstring(g_cfg.gain) + L" dB");
}

void create(HWND w) {
    g_wnd = w;
    const auto add = [&](const wchar_t* cls, const wchar_t* text, int id, DWORD style) {
        CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, w, reinterpret_cast<HMENU>(INT_PTR(id)), GetModuleHandleW(nullptr), nullptr);
    };
    constexpr DWORD combo = CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS | WS_TABSTOP | WS_VSCROLL;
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
    add(L"STATIC", (L"Version " + thisVersion().text()).c_str(), kFoot, SS_NOPREFIX);
    add(L"BUTTON", L"Update", kUpdate, BS_OWNERDRAW | WS_TABSTOP);
    ShowWindow(item(kUpdate), SW_HIDE);
    SetWindowSubclass(item(kUpdate), controlProc, kUpdate, 0);
    int pick = -1;
    for (int i = 0; i < int(ARRAYSIZE(kSizes)); ++i) {
        ComboBox_AddString(item(kBuffer), kSizeText[i]);
        if (kSizes[i] == g_cfg.frames) pick = i;
    }
    ComboBox_SetCurSel(item(kBuffer), pick);
    for (const int id : {kInput, kOutput, kBuffer, kGain}) SetWindowSubclass(item(id), controlProc, UINT_PTR(id), 0);
    applyTheme();
    layout();
    refreshLists();
    refreshStatus();
    SetTimer(w, kFastTimer, 33, nullptr);
    SetTimer(w, kSlowTimer, 1500, nullptr);
    SetTimer(w, kUpdateTimer, 6 * 60 * 60 * 1000, nullptr);
    checkForUpdate();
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
            } else if (wp == kUpdateTimer) {
                checkForUpdate();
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
            if (LOWORD(wp) == kUpdate && HIWORD(wp) == BN_CLICKED) startUpdate();
            else if (HIWORD(wp) == CBN_SELCHANGE) choose(LOWORD(wp));
            return 0;
        case kChecked:
            checked(wp != 0, lp);
            return 0;
        case kDownloaded: {
            const std::unique_ptr<std::wstring> file(reinterpret_cast<std::wstring*>(lp));
            downloaded(*file);
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            const int id = GetDlgCtrlID(reinterpret_cast<HWND>(lp));
            const HDC dc = reinterpret_cast<HDC>(wp);
            const auto shade = [](Tone t) { return t == kGreen ? g_pal.good : t == kAmber ? g_pal.warn : g_pal.muted; };
            SetTextColor(dc, id == kInDot ? shade(g_inColour) : id == kOutDot ? shade(g_outColour) : id == kLabel + 3 || id == kFoot ? g_pal.muted : g_pal.text);
            SetBkColor(dc, id == kFoot ? g_pal.back : g_pal.card);
            return reinterpret_cast<LRESULT>(id == kFoot ? g_backBrush : g_cardBrush);
        }
        case WM_CTLCOLORLISTBOX:
            return reinterpret_cast<LRESULT>(g_fieldBrush);
        case WM_DRAWITEM:
            drawListItem(*reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
            return TRUE;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            paintWindow(w);
            return 0;
        case WM_SETTINGCHANGE:
        case WM_SYSCOLORCHANGE:
        case WM_THEMECHANGED:
            applyTheme();  // light, dark or high contrast was switched
            return 0;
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
    ULONG_PTR drawing = 0;
    const Gdiplus::GdiplusStartupInput startup;
    if (Gdiplus::GdiplusStartup(&drawing, &startup, nullptr) != Gdiplus::Ok) return 1;
    const INITCOMMONCONTROLSEX bars{sizeof bars, ICC_BAR_CLASSES};
    InitCommonControlsEx(&bars);
    g_cfg = loadConfig();

    WNDCLASSEXW c{};
    c.cbSize = sizeof c;
    c.hInstance = inst;
    c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    c.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    c.lpfnWndProc = meterProc;
    c.lpszClassName = kMeterClass;
    RegisterClassExW(&c);
    c.lpfnWndProc = proc;
    c.lpszClassName = kClass;
    RegisterClassExW(&c);

    g_dpi = int(GetDpiForSystem());
    constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT r{0, 0, px(kWidth), px(kHeight)};
    AdjustWindowRectExForDpi(&r, style, FALSE, 0, UINT(g_dpi));
    const HWND w = CreateWindowExW(0, kClass, L"SampleTap", style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    if (!w) return 1;
    // The window may have opened on a monitor with a different scale.
    if (const int dpi = int(GetDpiForWindow(w)); dpi != g_dpi) {
        g_dpi = dpi;
        r = {0, 0, px(kWidth), px(kHeight)};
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
    Gdiplus::GdiplusShutdown(drawing);
    CoUninitialize();
    return 0;
}
