#pragma once
// Finds and downloads new versions from this project's GitHub releases. Sends nothing about the user.
#include <windows.h>
#include <winhttp.h>
#include <string>
#include "config.h"
#include "version.h"

constexpr wchar_t kProject[] = L"/gcoulby/sample-tap";

struct Version {
    unsigned major = 0, minor = 0, patch = 0;
    auto operator<=>(const Version&) const = default;
    std::wstring text() const { return std::to_wstring(major) + L"." + std::to_wstring(minor) + L"." + std::to_wstring(patch); }
};
inline bool parseVersion(const std::wstring& s, Version& v) { return swscanf_s(s.c_str(), L"%u.%u.%u", &v.major, &v.minor, &v.patch) == 3; }
inline Version thisVersion() {
    Version v{VER_MAJOR, VER_MINOR, VER_PATCH};
    if (testing()) {
        std::wstring pretend;
        readConfigText(L"TestVersion", pretend);
        parseVersion(pretend, v);
    }
    return v;
}

// One HTTPS request to github.com.
class Request {
public:
    Request(const std::wstring& path, bool followRedirects) {
        session_ = WinHttpOpen(L"SampleTap", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
        if (session_) WinHttpSetTimeouts(session_, 10000, 10000, 15000, 15000);
        if (session_) connection_ = WinHttpConnect(session_, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
        if (connection_) h_ = WinHttpOpenRequest(connection_, L"GET", path.c_str(), nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE);
        DWORD off = WINHTTP_DISABLE_REDIRECTS;
        if (h_ && !followRedirects) WinHttpSetOption(h_, WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off);
        ok_ = h_ && WinHttpSendRequest(h_, nullptr, 0, nullptr, 0, 0, 0) && WinHttpReceiveResponse(h_, nullptr);
    }
    ~Request() {
        for (const HINTERNET h : {h_, connection_, session_})
            if (h) WinHttpCloseHandle(h);
    }
    Request(const Request&) = delete;
    Request& operator=(const Request&) = delete;
    DWORD number(DWORD what) const {
        DWORD v = 0, size = sizeof v;
        if (!ok_ || !WinHttpQueryHeaders(h_, what | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &v, &size, nullptr)) return 0;
        return v;
    }
    DWORD status() const { return number(WINHTTP_QUERY_STATUS_CODE); }
    std::wstring location() const {
        wchar_t buf[1024];
        DWORD size = sizeof buf;
        return ok_ && WinHttpQueryHeaders(h_, WINHTTP_QUERY_LOCATION, nullptr, buf, &size, nullptr) ? buf : L"";
    }
    bool save(const std::wstring& file) const {
        const DWORD expected = number(WINHTTP_QUERY_CONTENT_LENGTH);
        if (status() != 200 || !expected) return false;
        const HANDLE f = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) return false;
        static thread_local BYTE buf[32768];
        DWORD total = 0, n = 0, wrote = 0;
        bool good = true;
        while ((good = WinHttpReadData(h_, buf, sizeof buf, &n) != 0) && n) {
            if (!(good = WriteFile(f, buf, n, &wrote, nullptr) && wrote == n)) break;
            total += n;
        }
        CloseHandle(f);
        return good && total == expected;
    }

private:
    HINTERNET session_ = nullptr, connection_ = nullptr, h_ = nullptr;
    bool ok_ = false;
};

// The newest release. False if GitHub couldn't be reached.
inline bool latestVersion(Version& v) {
    // GitHub answers with a redirect whose address ends in the version's tag.
    const Request r(std::wstring(kProject) + L"/releases/latest", false);
    if (r.status() != 302) return false;
    const std::wstring to = r.location();
    const size_t at = to.rfind(L"/tag/v");
    return at != std::wstring::npos && parseVersion(to.substr(at + 6), v);
}
// Returns the installer's path, or nothing if the download failed.
inline std::wstring downloadInstaller(const Version& v) {
    wchar_t temp[MAX_PATH + 1];
    if (!GetTempPathW(ARRAYSIZE(temp), temp)) return {};
    const std::wstring dir = std::wstring(temp) + L"SampleTap-" + v.text() + L"-" + std::to_wstring(GetTickCount64());
    if (!CreateDirectoryW(dir.c_str(), nullptr)) return {};
    const std::wstring file = dir + L"\\SampleTap-Setup.exe";
    const Request r(std::wstring(kProject) + L"/releases/download/v" + v.text() + L"/SampleTap-Setup.exe", true);
    if (r.save(file)) return file;
    DeleteFileW(file.c_str());
    RemoveDirectoryW(dir.c_str());
    return {};
}
