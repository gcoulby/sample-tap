#pragma once
#include <windows.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <wrl/client.h>
#include <string>
#include "config.h"

// Used until an output has been chosen in the settings window.
constexpr wchar_t kFirstChoice[] = L"Atlas Air";

inline std::wstring deviceName(IMMDevice* d) {
    std::wstring name;
    Microsoft::WRL::ComPtr<IPropertyStore> ps;
    PROPVARIANT v;
    PropVariantInit(&v);
    if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps)) && SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR)
        name = v.pwszVal;
    PropVariantClear(&v);
    return name;
}
inline std::wstring deviceId(IMMDevice* d) {
    LPWSTR id = nullptr;
    std::wstring s;
    if (SUCCEEDED(d->GetId(&id)) && id) s = id;
    CoTaskMemFree(id);
    return s;
}
template <class F> HRESULT forEachDevice(IMMDeviceEnumerator* en, EDataFlow flow, F f) {
    Microsoft::WRL::ComPtr<IMMDeviceCollection> all;
    const HRESULT hr = en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &all);
    if (FAILED(hr)) return hr;
    UINT n = 0;
    all->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        Microsoft::WRL::ComPtr<IMMDevice> d;
        if (SUCCEEDED(all->Item(i, &d)) && !f(d.Get())) break;
    }
    return S_OK;
}
// The chosen output; if it isn't there, Windows' default output and fellBack = true.
inline HRESULT findOutput(IMMDeviceEnumerator* en, const std::wstring& id, Microsoft::WRL::ComPtr<IMMDevice>& out, bool& fellBack) {
    fellBack = false;
    out.Reset();
    DWORD missing = 0;  // tests: 1 = the chosen device is unplugged, 2 = every device is
    if (testing()) readConfigNumber(L"TestMissing", missing);
    if (missing > 1) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    if (!id.empty()) {
        DWORD state = 0;
        if (!missing && SUCCEEDED(en->GetDevice(id.c_str(), &out)) && SUCCEEDED(out->GetState(&state)) && state == DEVICE_STATE_ACTIVE) return S_OK;
        out.Reset();
        fellBack = true;
    } else {
        forEachDevice(en, eRender, [&](IMMDevice* d) {
            if (deviceName(d).find(kFirstChoice) == std::wstring::npos) return true;
            out = d;
            return false;
        });
        if (out) return S_OK;
    }
    return en->GetDefaultAudioEndpoint(eRender, eConsole, &out);
}
