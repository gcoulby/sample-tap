#pragma once
// Settings, stored per user. Only the settings window writes them.
#include <windows.h>
#include <string>

constexpr wchar_t kConfigKey[] = L"Software\\SampleTap";

struct Config {
    std::wstring outputId, outputName;  // empty: not chosen yet
    DWORD frames = 256;
    DWORD inputIsDevice = 0;
    std::wstring inputId = L"msedge.exe", inputName = L"Microsoft Edge";
};

inline bool validFrames(DWORD n) { return n >= 64 && n <= 2048 && !(n & (n - 1)); }

inline void readConfigText(const wchar_t* name, std::wstring& out) {
    wchar_t buf[512];
    DWORD size = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, kConfigKey, name, RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS) out = buf;
}
inline void readConfigNumber(const wchar_t* name, DWORD& out) {
    DWORD v = 0, size = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, kConfigKey, name, RRF_RT_REG_DWORD, nullptr, &v, &size) == ERROR_SUCCESS) out = v;
}
inline Config loadConfig() {
    Config c;
    readConfigText(L"OutputId", c.outputId);
    readConfigText(L"OutputName", c.outputName);
    readConfigNumber(L"BufferFrames", c.frames);
    readConfigNumber(L"InputIsDevice", c.inputIsDevice);
    readConfigText(L"InputId", c.inputId);
    readConfigText(L"InputName", c.inputName);
    if (!validFrames(c.frames)) c.frames = 256;
    return c;
}
inline bool saveConfig(const Config& c) {
    const auto text = [](const wchar_t* name, const std::wstring& v) {
        return RegSetKeyValueW(HKEY_CURRENT_USER, kConfigKey, name, REG_SZ, v.c_str(), DWORD((v.size() + 1) * 2)) == ERROR_SUCCESS;
    };
    const auto number = [](const wchar_t* name, DWORD v) {
        return RegSetKeyValueW(HKEY_CURRENT_USER, kConfigKey, name, REG_DWORD, &v, sizeof v) == ERROR_SUCCESS;
    };
    return text(L"OutputId", c.outputId) & text(L"OutputName", c.outputName) & number(L"BufferFrames", c.frames) &
           number(L"InputIsDevice", c.inputIsDevice) & text(L"InputId", c.inputId) & text(L"InputName", c.inputName);
}
