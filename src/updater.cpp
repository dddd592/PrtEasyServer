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

constexpr wchar_t kDownloadHost[] = L"github.com";
constexpr wchar_t kRepoPath[] = L"dddd592/PrtEasyServer";
// github.com/<repo>/releases/latest always 302-redirects to /tag/<tag_name>;
// probing it costs nothing, unlike the api.github.com anonymous quota (60/h
// per shared NAT IP -> 403 "HTTP status 403" on check).
constexpr wchar_t kReleasesLatestPagePath[] = L"/dddd592/PrtEasyServer/releases/latest";
constexpr wchar_t kAssetName[] = L"PrtEasyServer-Custom.exe";

// ---------------------------------------------------------------------------
// Version helpers
// ---------------------------------------------------------------------------

std::wstring Utf8ToWideText(const std::string& text) {
    if (text.empty()) return std::wstring();
    const int len = ::MultiByteToWideChar(CP_UTF8, 0, text.data(),
                                          static_cast<int>(text.size()), nullptr, 0);
    if (len <= 0) return std::wstring();
    std::wstring result(static_cast<std::size_t>(len), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                          &result[0], len);
    return result;
}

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
// With noRedirect=true the first response is returned instead, and the
// Location header (if any) is reported through locationOut - used to probe
// github.com's /releases/latest 302 without burning api.github.com's
// 60-requests-per-hour anonymous quota (shared NAT IPs hit it fast -> 403).
bool HttpsGet(const wchar_t* host, const std::wstring& path, const wchar_t* accept,
              std::vector<unsigned char>* out, long* statusCode, std::wstring* errorText,
              bool noRedirect = false, std::wstring* locationOut = nullptr) {
    out->clear();
    if (locationOut) locationOut->clear();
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

    if (noRedirect) {
        DWORD flag = WINHTTP_DISABLE_REDIRECTS;
        ::WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &flag, sizeof(flag));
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
        if (locationOut != nullptr) {
            wchar_t location[2048] = {};
            DWORD locationSize = sizeof(location);
            if (::WinHttpQueryHeaders(request, WINHTTP_QUERY_LOCATION,
                                      WINHTTP_HEADER_NAME_BY_INDEX, location, &locationSize,
                                      WINHTTP_NO_HEADER_INDEX)) {
                *locationOut = location;
            }
        }
        const bool statusOk = noRedirect
            ? (status >= 301 && status <= 307)
            : (status == 200);
        if (statusOk) {
            if (!noRedirect) {
                // Declared body size (when the server sends one) is used to
                // detect truncated downloads: a network drop mid-transfer
                // otherwise yields a half-written EXE that still "succeeds".
                unsigned long long contentLength = 0;
                wchar_t lengthBuf[64] = {};
                DWORD lengthSize = sizeof(lengthBuf);
                if (::WinHttpQueryHeaders(request, WINHTTP_QUERY_CONTENT_LENGTH,
                                          WINHTTP_HEADER_NAME_BY_INDEX, lengthBuf,
                                          &lengthSize, WINHTTP_NO_HEADER_INDEX)) {
                    contentLength = ::wcstoull(lengthBuf, nullptr, 10);
                }
                bool truncated = false;
                for (;;) {
                    DWORD available = 0;
                    if (!::WinHttpQueryDataAvailable(request, &available) || available == 0) break;
                    // Guard against endless streams: cap transfers at 256 MB.
                    if (out->size() > (256ULL << 20)) { truncated = true; break; }
                    const std::size_t before = out->size();
                    out->resize(before + available);
                    DWORD read = 0;
                    if (!::WinHttpReadData(request, out->data() + before, available, &read) || read == 0) {
                        out->resize(before);
                        truncated = true;
                        break;
                    }
                    out->resize(before + read);
                }
                if (contentLength != 0 && out->size() != contentLength) {
                    truncated = true;
                }
                if (truncated) {
                    ok = false;
                    if (errorText) {
                        if (contentLength != 0) {
                            *errorText = FormatString(
                                L"Download incomplete: got %u of %llu bytes.",
                                static_cast<unsigned>(out->size()), contentLength);
                        } else {
                            *errorText = FormatString(
                                L"Download incomplete: got %u bytes, connection ended early.",
                                static_cast<unsigned>(out->size()));
                        }
                    }
                } else {
                    ok = true;
                }
            } else {
                ok = true;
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

    // Do NOT call api.github.com: its anonymous quota (60/h per IP) is shared
    // by every device behind a NAT/proxy and answers 403 quickly. Instead
    // probe https://github.com/<repo>/releases/latest, which always answers a
    // plain 302 whose Location ends with /tag/<tag_name>.
    std::vector<unsigned char> body;
    std::wstring location;
    long status = 0;
    if (!HttpsGet(kDownloadHost, kReleasesLatestPagePath, nullptr, &body, &status,
                  errorText, /*noRedirect=*/true, &location)) {
        if (errorText && !errorText->empty()) {
            *errorText += L" (rate limit / network issue possible)";
        }
        return false;
    }
    const std::size_t tagPos = location.rfind(L"/tag/");
    if (tagPos == std::wstring::npos || tagPos + 5 >= location.size()) {
        if (errorText) {
            *errorText = FormatString(L"Unexpected redirect target (%s).",
                                      location.empty() ? L"missing Location" : location.c_str());
        }
        return false;
    }
    const std::wstring tag = location.substr(tagPos + 5);
    info->latestVersion = NormalizeVersionTag(tag);

    // The asset name is part of the release we publish; build its stable
    // download URL directly instead of listing assets through the API.
    info->downloadUrl = std::wstring(L"https://github.com/") + kRepoPath +
                        L"/releases/download/" + tag + L"/" + kAssetName;
    info->updateAvailable = CompareVersions(info->latestVersion, kAppVersion) > 0;

    // Best-effort changelog: releases may attach a plain release-notes.txt
    // asset. Failure is never fatal - the update does not depend on it and a
    // release without the asset simply logs without notes.
    if (info->updateAvailable) {
        const std::wstring notesPath = std::wstring(L"/") + kRepoPath +
                                       L"/releases/download/" + tag + L"/release-notes.txt";
        std::vector<unsigned char> notesBytes;
        if (HttpsGet(kDownloadHost, notesPath, L"text/plain", &notesBytes, nullptr, nullptr)) {
            if (notesBytes.size() > 4096) notesBytes.resize(4096);  // keep the log readable
            info->releaseNotes = Utf8ToWideText(
                std::string(notesBytes.begin(), notesBytes.end()));
        }
    }
    return true;
}

bool DownloadUpdate(const std::wstring& url, const std::wstring& destPath, std::wstring* errorText) {
    std::wstring host, path;
    if (!SplitHttpsUrl(url, &host, &path)) {
        if (errorText) *errorText = L"Unsupported download URL.";
        return false;
    }

    // The payload is a Windows PE executable. Validate the shape before it is
    // allowed anywhere near the replacement helper: at least 1 MB, starting
    // with the "MZ" signature. A truncated or HTML error-page response fails
    // these checks instead of bricking the installation.
    const unsigned long long kMinExeBytes = 1ULL << 20;

    std::wstring lastError;
    for (int attempt = 1; attempt <= 3; ++attempt) {
        std::vector<unsigned char> bytes;
        lastError.clear();
        if (!HttpsGet(host.c_str(), path, L"application/octet-stream", &bytes, nullptr, &lastError)) {
            // 404/403 and other definite failures: no point retrying.
            if (lastError.find(L"HTTP status") == 0) break;
        } else if (bytes.size() < kMinExeBytes || bytes[0] != 'M' || bytes[1] != 'Z') {
            lastError = FormatString(L"Downloaded payload is not a valid EXE (%u bytes).",
                                     static_cast<unsigned>(bytes.size()));
        } else {
            HANDLE file = ::CreateFileW(destPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (file == INVALID_HANDLE_VALUE) {
                lastError = FormatString(L"Cannot write %s (0x%08X).", destPath.c_str(), ::GetLastError());
                break;
            }
            DWORD written = 0;
            const BOOL wrote = ::WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
            ::CloseHandle(file);
            if (!wrote || written != bytes.size()) {
                lastError = FormatString(L"Write failed for %s.", destPath.c_str());
                break;
            }
            return true;
        }
        // Never leave a partial file where the helper could pick it up.
        ::DeleteFileW(destPath.c_str());
        if (attempt < 3) ::Sleep(2000 * attempt);
    }
    if (errorText) *errorText = lastError.empty() ? L"Download failed." : lastError;
    return false;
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

