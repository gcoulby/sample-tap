#pragma once
// Finding an app's processes, and keeping voice chat out.
#include <windows.h>
#include <audiopolicy.h>
#include <tlhelp32.h>
#include <map>
#include <string>
#include <vector>
#include "devices.h"

inline std::wstring lowerCase(std::wstring s) {
    CharLowerBuffW(s.data(), DWORD(s.size()));
    return s;
}
// Never captured: voice chat, the sampler itself, and mixers that carry everyone's sound.
inline bool blockedApp(const std::wstring& exe) {
    for (const wchar_t* p : {L"discord", L"maschine", L"steelseries", L"sampletap", L"audiodg", L"voicemeeter", L"testhost"})
        if (exe.rfind(p, 0) == 0) return true;
    return false;
}

struct Process {
    DWORD parent;
    std::wstring exe;  // lower case
};
using Processes = std::map<DWORD, Process>;

inline Processes listProcesses() {
    Processes all;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return all;
    PROCESSENTRY32W p{};
    p.dwSize = sizeof p;
    for (BOOL ok = Process32FirstW(snap, &p); ok; ok = Process32NextW(snap, &p))
        all[p.th32ProcessID] = {p.th32ParentProcessID, lowerCase(p.szExeFile)};
    CloseHandle(snap);
    return all;
}
// The topmost process of the same app above `pid`.
inline DWORD appRoot(const Processes& all, DWORD pid) {
    for (int guard = 0; guard < 64; ++guard) {
        const auto me = all.find(pid);
        if (me == all.end()) break;
        const auto up = all.find(me->second.parent);
        if (up == all.end() || up->first == pid || up->second.exe != me->second.exe) break;
        pid = up->first;
    }
    return pid;
}
inline bool isUnder(const Processes& all, DWORD pid, DWORD root) {
    for (int guard = 0; guard < 64 && pid; ++guard) {
        if (pid == root) return true;
        const auto me = all.find(pid);
        if (me == all.end() || me->second.parent == pid) return false;
        pid = me->second.parent;
    }
    return false;
}
// Calls f(pid, control, active) for each live app session on any playback device.
template <class F> void forEachSession(IMMDevice* d, F f) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IAudioSessionManager2> mgr;
    ComPtr<IAudioSessionEnumerator> sessions;
    int n = 0;
    if (FAILED(d->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(mgr.GetAddressOf()))) ||
        FAILED(mgr->GetSessionEnumerator(&sessions)) || FAILED(sessions->GetCount(&n)))
        return;
    for (int i = 0; i < n; ++i) {
        ComPtr<IAudioSessionControl> c;
        ComPtr<IAudioSessionControl2> c2;
        DWORD pid = 0;
        AudioSessionState state = AudioSessionStateExpired;
        if (FAILED(sessions->GetSession(i, &c)) || FAILED(c.As(&c2)) || c2->IsSystemSoundsSession() == S_OK ||
            FAILED(c2->GetProcessId(&pid)) || !pid || FAILED(c->GetState(&state)) || state == AudioSessionStateExpired)
            continue;
        f(pid, c.Get(), state == AudioSessionStateActive);
    }
}
// Which process to capture for `exe`; 0 if it isn't running. Normally the app's root, so its
// whole tree is included. If something blocked (Discord) was launched by the app and sits in
// that tree, only the app's own sound process is used, or 0 until it has one.
inline DWORD captureTarget(IMMDeviceEnumerator* en, const std::wstring& exe) {
    const Processes all = listProcesses();
    DWORD sounding = 0, any = 0;
    forEachDevice(en, eRender, [&](IMMDevice* d) {
        forEachSession(d, [&](DWORD pid, IAudioSessionControl*, bool active) {
            const auto p = all.find(pid);
            if (p == all.end() || p->second.exe != exe) return;
            any = pid;
            if (active) sounding = pid;
        });
        return true;
    });
    const DWORD session = sounding ? sounding : any;
    DWORD root = session ? appRoot(all, session) : 0;
    if (!root)
        for (const auto& [pid, p] : all)
            if (p.exe == exe) {
                root = appRoot(all, pid);
                break;
            }
    if (!root) return 0;
    for (const auto& [pid, p] : all)
        if (blockedApp(p.exe) && isUnder(all, pid, root)) {
            // The sound process must not itself be above the blocked one.
            return session && !isUnder(all, pid, session) ? session : 0;
        }
    return root;
}
