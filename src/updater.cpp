#include "updater.h"

#include "app_constants.h"
#include "common.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

namespace {

constexpr wchar_t kApiHost[] = L"api.github.com";
constexpr wchar_t kDownloadHost[] = L"github.com";
constexpr wchar_t kReleasesPath[] = L"/repos/dddd592/PrtEasyServer/releases/latest";

std::wstring Utf8ToWideLocal(const std::string& text) {
    if (text.empty()) return std::wstring();
    const int len = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
                                          static_cast<int>(text.size()), nullptr, 0);
    std::wstring result(static_cast<std::size_t>(len), L'\0');
    if (len > 0) {
        ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                              &result[0], len);
    }
    return result;
}

// ---------------------------------------------------------------------------
// Version helpers
// ---------------------------------------------------------------------------

// Strips a leading "v"/"V" and anything after the numeric core (e.g. "2.4.1-rc1").
std::wstring NormalizeVersionTag(const std::wstring& tag) {
    std::wstring version = tag;
    if (!version.empty() && (version.front() == L'v' || version.front() == L'V')) {
        version.erase(0, 1);
    }
    return version;
}

int CompareVersions(const std::wstring& a, const std::wstring& b) {
    std::size_t ia = 0, ib = 0;
    while (true) {
        unsigned long na = 0, nb = 0;
        bool aDigit = false, bDigit = false;
        while (ia < a.size() && iswdigit(a[ia])) { na = na * 10 + (a[ia] - L'0'); ++ia; aDigit = true; }
        while (ib < b.size() && iswdigit(b[ib])) { nb = nb * 10 + (b[ib] - L'0'); ++ib; bDigit = true; }
        if (na != nb) return na < nb ? -1 : 1;
        // Skip a single separator on each side ("2.4.1" vs "2.4.1").
        const bool aMore = (ia < a.size());
        const bool bMore = (ib < b.size());
        if (!aMore && !bMore) return 0;
        if (aMore) ++ia;
        if (bMore) ++ib;
        if (!aDigit && !bDigit) return 0;
    }
}

// ---------------------------------------------------------------------------
// Minimal JSON value extraction (GitHub release payloads are flat enough)
// ---------------------------------------------------------------------------

std::string ExtractJsonStringValue(const std::string& json, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string::npos) return std::string();
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return std::string();
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
    if (pos >= json.size() || json[pos] != '"') return std::string();
    ++pos;
    std::string value;
    while (pos < json.size()) {
        const char c = json[pos];
        if (c == '\\' && pos + 1 < json.size()) {
            const char next = json[pos + 1];
            switch (next) {
                case '"': value += '"'; break;
                case '\\': value += '\\'; break;
                case '/': value += '/'; break;
                case 'n': value += '\n'; break;
                case 't': value += '\t'; break;
                case 'r': value += '\r'; break;
                default: value += next; break;
            }
            pos += 2;
            continue;
        }
        if (c == '"') break;
        value += c;
        ++pos;
    }
    return value;
}

std::vector<std::string> ExtractJsonStringArray(const std::string& json, const std::string& key) {
    std::vector<std::string> values;
    const std::string needle = "\"" + key + "\"";
    std::size_t pos = 0;
    while (true) {
        pos = json.find(needle, pos);
        if (pos == std::string::npos) break;
        pos = json.find(':', pos + needle.size());
        if (pos == std::string::npos) break;
        ++pos;
        while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
        if (pos >= json.size() || json[pos] != '"') break;
        ++pos;
        std::string value;
        bool closed = false;
        while (pos < json.size()) {
            const char c = json[pos];
            if (c == '\\' && pos + 1 < json.size()) {
                const char next = json[pos + 1];
                switch (next) {
                    case '"': value += '"'; break;
                    case '\\': value += '\\'; break;
                    case '/': value += '/'; break;
                    case 'n': value += '\n'; break;
                    case 't': value += '\t'; break;
                    case 'r': value += '\r'; break;
                    default: value += next; break;
                }
                pos += 2;
                continue;
            }
            if (c == '"') { closed = true; ++pos; break; }
            value += c;
            ++pos;
        }
        if (!closed) break;
        values.push_back(value);
        pos += 1;
    }
    return values;
}

// ---------------------------------------------------------------------------
// WinHTTP plumbing (HTTPS GET with the current user's IE proxy settings)
// ---------------------------------------------------------------------------

HINTERNET OpenSession(std::wstring* errorText) {
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG ie{};
    DWORD access = WINHTTP_ACCESS_TYPE_DEFAULT_PROXY;
    std::wstring proxy;
    if (::WinHttpGetIEProxyConfigForCurrentUser(&ie) && ie.lpszProxy != nullptr) {
        proxy = ie.lpszProxy;
        access = WINHTTP_ACCESS_TYPE_NAMED_PROXY;
    }
    if (ie.lpszProxy != nullptr) ::GlobalFree(ie.lpszProxy);
    if (ie.lpszProxyBypass != nullptr) ::GlobalFree(ie.lpszProxyBypass);
    if (ie.lpszAutoConfigUrl != nullptr) ::GlobalFree(ie.lpszAutoConfigUrl);

    const std::wstring userAgent = std::wstring(L"PrtEasyServer-Updater/") + kAppVersion;
    HINTERNET session = ::WinHttpOpen(userAgent.c_str(),
                                      access,
                                      proxy.empty() ? WINHTTP_NO_PROXY_NAME : proxy.c_str(),
                                      WINHTTP_NO_PROXY_BYPASS, 0);
    if (session == nullptr) {
        if (errorText) {
            *errorText = FormatString(L"WinHttpOpen failed (0x%08X).", ::GetLastError());
        }
    }
    return session;
}

// HTTPS GET. Follows redirects automatically (asset URLs 302 to the CDN).
bool HttpsGet(const wchar_t* host, const std::wstring& path, const wchar_t* accept,
              std::vector<unsigned char>* out, long* statusCode, std::wstring* errorText) {
    out->clear();
    HINTERNET session = OpenSession(errorText);
    if (session == nullptr) return false;

    HINTERNET connection = ::WinHttpConnect(session, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (connection == nullptr) {
        if (errorText) *errorText = FormatString(L"WinHttpConnect failed (0x%08X).", ::GetLastError());
        ::WinHttpCloseHandle(session);
        return false;
    }

    HINTERNET request = ::WinHttpOpenRequest(connection, L"GET", path.c_str(), nullptr,
                                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             WINHTTP_FLAG_SECURE);
    if (request == nullptr) {
        if (errorText) *errorText = FormatString(L"WinHttpOpenRequest failed (0x%08X).", ::GetLastError());
        ::WinHttpCloseHandle(connection);
        ::WinHttpCloseHandle(session);
        return false;
    }

    std::wstring headers = std::wstring(L"User-Agent: PrtEasyServer/") + kAppVersion;
    if (accept != nullptr && accept[0] != L'\0') {
        headers += std::wstring(L"\r\nAccept: ") + accept;
    }
    ::WinHttpAddRequestHeaders(request, headers.c_str(), static_cast<DWORD>(-1), 0);

    bool ok = false;
    if (::WinHttpSendRequest(request, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                             WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        ::WinHttpReceiveResponse(request, nullptr)) {
        DWORD status = 0;
        DWORD statusSize = sizeof(status);
        if (::WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                  WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                                  WINHTTP_NO_HEADER_INDEX)) {
            if (statusCode) *statusCode = static_cast<long>(status);
        }
        if (status == 200) {
            ok = true;
            for (;;) {
                DWORD available = 0;
                if (!::WinHttpQueryDataAvailable(request, &available) || available == 0) break;
                const std::size_t before = out->size();
                out->resize(before + available);
                DWORD read = 0;
                if (!::WinHttpReadData(request, out->data() + before, available, &read) || read == 0) {
                    out->resize(before);
                    break;
                }
                out->resize(before + read);
            }
        } else if (errorText) {
            *errorText = FormatString(L"HTTP status %lu.", status);
        }
    } else if (errorText) {
        *errorText = FormatString(L"WinHTTP request failed (0x%08X).", ::GetLastError());
    }

    ::WinHttpCloseHandle(request);
    ::WinHttpCloseHandle(connection);
    ::WinHttpCloseHandle(session);
    return ok;
}

// Splits "https://github.com/a/b" into host + path.
bool SplitHttpsUrl(const std::wstring& url, std::wstring* host, std::wstring* path) {
    const std::wstring scheme = L"https://";
    if (url.compare(0, scheme.size(), scheme) != 0) return false;
    std::wstring rest = url.substr(scheme.size());
    const std::size_t slash = rest.find(L'/');
    if (slash == std::wstring::npos) return false;
    *host = rest.substr(0, slash);
    *path = rest.substr(slash);
    return true;
}

}  // namespace

bool CheckForUpdate(UpdateInfo* info, std::wstring* errorText) {
    if (info == nullptr) return false;
    info->updateAvailable = false;
    info->currentVersion = kAppVersion;
    info->latestVersion.clear();
    info->downloadUrl.clear();

    std::vector<unsigned char> bytes;
    if (!HttpsGet(kApiHost, kReleasesPath, L"application/vnd.github+json",
                  &bytes, nullptr, errorText)) {
        return false;
    }
    const std::string json(bytes.begin(), bytes.end());

    const std::string tag = ExtractJsonStringValue(json, "tag_name");
    if (tag.empty()) {
        if (errorText) *errorText = L"Unexpected GitHub API response (no tag_name).";
        return false;
    }
    info->latestVersion = NormalizeVersionTag(Utf8ToWideLocal(tag));

    // Pick the main-program asset: any release asset ending in Custom*.exe.
    for (const std::string& rawUrl : ExtractJsonStringArray(json, "browser_download_url")) {
        const std::wstring url = Utf8ToWideLocal(rawUrl);
        if (url.find(L"Custom") != std::wstring::npos &&
            url.size() > 4 && url.compare(url.size() - 4, 4, L".exe") == 0) {
            info->downloadUrl = url;
            break;
        }
    }
    if (info->downloadUrl.empty()) {
        if (errorText) *errorText = L"The latest release has no PrtEasyServer-Custom*.exe asset yet.";
        return false;
    }

    info->updateAvailable = CompareVersions(info->latestVersion, kAppVersion) > 0;
    return true;
}

bool DownloadUpdate(const std::wstring& url, const std::wstring& destPath, std::wstring* errorText) {
    std::wstring host, path;
    if (!SplitHttpsUrl(url, &host, &path)) {
        if (errorText) *errorText = L"Unsupported download URL.";
        return false;
    }
    std::vector<unsigned char> bytes;
    if (!HttpsGet(host.c_str(), path, L"application/octet-stream", &bytes, nullptr, errorText)) {
        return false;
    }
    HANDLE file = ::CreateFileW(destPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (errorText) *errorText = FormatString(L"Cannot write %s (0x%08X).", destPath.c_str(), ::GetLastError());
        return false;
    }
    DWORD written = 0;
    const BOOL wrote = ::WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    ::CloseHandle(file);
    if (!wrote || written != bytes.size()) {
        if (errorText) *errorText = FormatString(L"Write failed for %s.", destPath.c_str());
        return false;
    }
    return true;
}

bool ScheduleUpdateReplacement(const std::wstring& newExePath, std::wstring* errorText) {
    wchar_t modulePath[32768] = {};
    const DWORD len = ::GetModuleFileNameW(nullptr, modulePath, 32768);
    if (len == 0 || len >= 32768) {
        if (errorText) *errorText = L"Cannot determine the current EXE path.";
        return false;
    }
    const std::wstring currentExe = modulePath;

    // Keep a rollback copy of the running EXE while it is still readable.
    const std::wstring backupPath = currentExe + L".old.exe";
    ::CopyFileW(currentExe.c_str(), backupPath.c_str(), FALSE);

    std::wstring workDir = currentExe;
    const std::size_t slash = workDir.find_last_of(L"\\/");
    if (slash != std::wstring::npos) workDir.resize(slash);

    // PowerShell (ships with Win7 SP1+): wait for this process to die, swap
    // the EXE, start the new one. Single quotes keep paths with spaces safe.
    std::wstring ps;
    ps += L"Wait-Process -Id " + std::to_wstring(::GetCurrentProcessId()) + L" -ErrorAction SilentlyContinue; ";
    ps += L"Start-Sleep -Milliseconds 300; ";
    ps += L"Move-Item -Force -LiteralPath '" + newExePath + L"' '" + currentExe + L"'; ";
    ps += L"Start-Process -FilePath '" + currentExe + L"' -WorkingDirectory '" + workDir + L"'";
    const std::wstring commandLine =
        L"powershell.exe -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -Command \"" + ps + L"\"";

    std::vector<wchar_t> buffer(commandLine.begin(), commandLine.end());
    buffer.push_back(L'\0');
    STARTUPINFOW startupInfo{};
    startupInfo.cb = sizeof(startupInfo);
    PROCESS_INFORMATION processInfo{};
    if (!::CreateProcessW(nullptr, buffer.data(), nullptr, nullptr, FALSE,
                          CREATE_NO_WINDOW, nullptr, nullptr, &startupInfo, &processInfo)) {
        if (errorText) *errorText = FormatString(L"Cannot start the updater helper (0x%08X).", ::GetLastError());
        return false;
    }
    ::CloseHandle(processInfo.hThread);
    ::CloseHandle(processInfo.hProcess);
    return true;
}

bool PerformWebUpdate(std::wstring* errorText) {
    UpdateInfo info;
    if (!CheckForUpdate(&info, errorText)) return false;
    if (!info.updateAvailable) {
        if (errorText) *errorText = L"Already running the latest version.";
        return false;
    }
    const std::wstring destPath = GetModuleDirectory() + L"\\PrtEasyServer-Custom.new.exe";
    if (!DownloadUpdate(info.downloadUrl, destPath, errorText)) return false;
    if (!ScheduleUpdateReplacement(destPath, errorText)) return false;
    return true;
}
