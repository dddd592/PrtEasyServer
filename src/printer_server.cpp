#include "printer_server.h"

#include "localization.h"
#include "print_api.h"
#include "pdf_renderer.h"
#include "pdl_renderer.h"
#include "label_encoder.h"
#include "mdns_broadcaster.h"
#include "lpd_server.h"
#include "driver_probe.h"
#include "updater.h"

#include <winreg.h>
#include <objbase.h>
#include <objidl.h>
// The XPS print API is marked deprecated by xpsprint.h without offering an
// opt out switch, but it is the only way to submit an XPS document to a
// queue on Windows 7, which this build still supports. The warning is
// therefore suppressed around the function that uses the API.
#include <xpsprint.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <map>
#include <new>
#include <stdexcept>
#include <thread>

namespace {

std::mutex gPersistentLogMutex;

void AppendPersistentLogLine(const std::wstring& line) {
    std::lock_guard<std::mutex> lock(gPersistentLogMutex);
    const std::wstring logDir = JoinPath(GetModuleDirectory(), L"logs");
    if (!EnsureDirectory(logDir)) return;
    const std::wstring logPath = JoinPath(logDir, L"printer-server.log");
    WIN32_FILE_ATTRIBUTE_DATA attributes{};
    if (::GetFileAttributesExW(logPath.c_str(), GetFileExInfoStandard, &attributes)) {
        const ULONGLONG size = (static_cast<ULONGLONG>(attributes.nFileSizeHigh) << 32) | attributes.nFileSizeLow;
        if (size > 5ULL * 1024ULL * 1024ULL) {
            const std::wstring oldPath = JoinPath(logDir, L"printer-server.log.1");
            ::DeleteFileW(oldPath.c_str());
            ::MoveFileExW(logPath.c_str(), oldPath.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }
    std::ofstream out(logPath, std::ios::binary | std::ios::app);
    if (!out.is_open()) {
        const std::wstring localAppData = GetEnvVar(L"LOCALAPPDATA");
        if (localAppData.empty()) return;
        const std::wstring fallbackDir = JoinPath(JoinPath(localAppData, L"PrtEasyServer"), L"logs");
        if (!EnsureDirectory(fallbackDir)) return;
        out.clear();
        out.open(JoinPath(fallbackDir, L"printer-server.log"), std::ios::binary | std::ios::app);
        if (!out.is_open()) return;
    }
    const std::string utf8 = WideToUtf8(line + L"\r\n");
    out.write(utf8.data(), static_cast<std::streamsize>(utf8.size()));
}

bool ContainsByteMarker(const std::vector<unsigned char>& data, const char* marker) {
    const std::size_t length = std::strlen(marker);
    if (length == 0 || data.size() < length) return false;
    return std::search(data.begin(), data.end(), marker, marker + length) != data.end();
}

bool LooksLikeXpsPackage(const std::vector<unsigned char>& data) {
    if (data.size() < 4 || data[0] != 'P' || data[1] != 'K') return false;
    // OPC/XPS package entry names are visible in ZIP central-directory metadata.
    return ContainsByteMarker(data, "[Content_Types].xml") &&
           ContainsByteMarker(data, "FixedDocumentSequence.fdseq");
}

// Detects a native page-description language that the server cannot
// rasterise itself, such as PCL/PJL or PostScript. These arrive as opaque
// binary and must be forwarded to the printer verbatim (RAW). Feeding them to
// the text/image renderer paints nonsense and can crash GDI+, so they are
// diverted to the RAW path before any rendering happens.
bool LooksLikeNativePrintLanguage(const std::vector<unsigned char>& data) {
    if (data.size() < 2) return false;

    // ZPL label streams (^XA start format) are native to Zebra-family
    // firmware and must be forwarded verbatim.
    if (data[0] == '^') return true;

    // PCL / PJL: a job that opens with the Universal Exit Language marker
    // (ESC %-) or any of the common PCL command introducers after ESC.
    if (data[0] == 0x1B) {
        const unsigned char op = data[1];
        if (op == '%' || op == '&' || op == '*' || op == '(' || op == ')' ||
            op == 'E' || op == 's' || op == 'r' || op == 'c' || op == 't' || op == '!') {
            return true;
        }
        return false;
    }

    // PostScript: header is "%!PS" / "%!PS-Adobe" / "%!Adobe".
    if (data[0] == '%' && data[1] == '!' &&
        (data[2] == 'P' || data[2] == 'A')) {
        return true;
    }

    return false;
}

#pragma warning(push)
// The XPS print API is marked deprecated by xpsprint.h without providing a
// way to opt out. Windows 7 support requires it, so the warning is turned
// off for this function only.
#pragma warning(disable : 4995)
bool PrintXpsDocument(const std::vector<unsigned char>& data, const std::wstring& printerName, std::wstring* errorText) {
    HRESULT comResult = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool shouldUninitialize = SUCCEEDED(comResult);
    if (FAILED(comResult) && comResult != RPC_E_CHANGED_MODE) {
        if (errorText) *errorText = L"CoInitializeEx failed: " + std::to_wstring(static_cast<unsigned long>(comResult));
        return false;
    }

    HANDLE completionEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!completionEvent) {
        if (errorText) *errorText = L"CreateEvent failed: " + FormatLastErrorMessage();
        if (shouldUninitialize) ::CoUninitialize();
        return false;
    }

    IXpsPrintJob* job = nullptr;
    IXpsPrintJobStream* documentStream = nullptr;
    HRESULT hr = ::StartXpsPrintJob(printerName.c_str(), L"PrtEasyServer XPS Job", nullptr,
                                    nullptr, completionEvent, nullptr, 0,
                                    &job, &documentStream, nullptr);
    bool ok = SUCCEEDED(hr) && documentStream != nullptr;
    if (!ok && errorText) *errorText = L"StartXpsPrintJob failed: HRESULT=" + std::to_wstring(static_cast<unsigned long>(hr));

    std::size_t offset = 0;
    while (ok && offset < data.size()) {
        const ULONG chunk = static_cast<ULONG>(std::min<std::size_t>(data.size() - offset, 1024 * 1024));
        ULONG written = 0;
        hr = documentStream->Write(const_cast<unsigned char*>(data.data() + offset), chunk, &written);
        if (FAILED(hr) || written != chunk) {
            ok = false;
            if (errorText) *errorText = L"XPS stream write failed: HRESULT=" + std::to_wstring(static_cast<unsigned long>(hr));
            break;
        }
        offset += written;
    }

    if (documentStream) {
        hr = documentStream->Close();
        if (FAILED(hr)) {
            ok = false;
            if (errorText) *errorText = L"XPS stream close failed: HRESULT=" + std::to_wstring(static_cast<unsigned long>(hr));
        }
        documentStream->Release();
    }
    if (!ok && job) {
        job->Cancel();
        ::WaitForSingleObject(completionEvent, 30000);
    }

    if (ok) {
        const DWORD waitResult = ::WaitForSingleObject(completionEvent, INFINITE);
        if (waitResult != WAIT_OBJECT_0) {
            ok = false;
            if (errorText) *errorText = L"Waiting for XPS print completion failed.";
        } else if (job) {
            XPS_JOB_STATUS status{};
            hr = job->GetJobStatus(&status);
            if (FAILED(hr) || status.completion != XPS_JOB_COMPLETED) {
                ok = false;
                if (errorText) *errorText = L"XPS job did not complete successfully (completion=" + std::to_wstring(static_cast<int>(status.completion)) + L").";
            }
        }
    }
    if (job) job->Release();
    ::CloseHandle(completionEvent);
    if (shouldUninitialize) ::CoUninitialize();
    return ok;
}
#pragma warning(pop)

std::wstring SanitizeToken(const std::wstring& value) {
    std::wstring output;
    output.reserve(value.size());
    for (wchar_t ch : value) {
        if ((ch >= L'0' && ch <= L'9') || (ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z')) {
            output.push_back(ch);
        } else {
            output.push_back(L'_');
        }
    }
    output = Trim(output);
    return output.empty() ? L"HOST" : output;
}

std::wstring MakeTcpPortName(const std::wstring& hostName, int port) {
    return L"IP_" + SanitizeToken(hostName) + L"_" + std::to_wstring(port);
}

std::wstring GetWindowsDirectoryPath() {
    const std::wstring windowsDir = GetEnvVar(L"WINDIR");
    return windowsDir.empty() ? L"C:\\Windows" : windowsDir;
}

std::wstring NormalizePathForCompare(const std::wstring& path) {
    std::wstring normalized = path;
    std::replace(normalized.begin(), normalized.end(), L'/', L'\\');
    normalized = Trim(normalized);
    if (!normalized.empty() && normalized.back() == L'\\') {
        normalized.pop_back();
    }
    return ToLowerCopy(normalized);
}

bool PathStartsWith(const std::wstring& value, const std::wstring& prefix) {
    const std::wstring left = NormalizePathForCompare(value);
    const std::wstring right = NormalizePathForCompare(prefix);
    if (right.empty() || left.size() < right.size()) {
        return false;
    }
    if (left.compare(0, right.size(), right) != 0) {
        return false;
    }
    return left.size() == right.size() || left[right.size()] == L'\\';
}

std::wstring GetExecutablePath() {
    wchar_t buffer[MAX_PATH] = {};
    ::GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    return buffer;
}

bool SendAll(SOCKET socketHandle, const char* data, std::size_t size) {
    std::size_t sent = 0;
    while (sent < size) {
        const int result = ::send(socketHandle, data + sent, static_cast<int>(size - sent), 0);
        if (result <= 0) {
            return false;
        }
        sent += static_cast<std::size_t>(result);
    }
    return true;
}

// Inactivity timeout applied to every accepted connection in both directions.
// With SO_SNDTIMEO each send() only has to make progress within this window,
// so large downloads to a slow-but-alive client still complete, while a
// vanished peer releases its thread instead of pinning it forever.
const DWORD kSocketTimeoutMs = 30000;

// Lowercases a narrow ASCII string for case-insensitive header comparisons.
std::string ToLowerAsciiCopy(std::string value) {
    for (char& ch : value) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return value;
}

// Concurrency cap across RAW + HTTP workers. 16 simultaneous jobs is far
// above any realistic print load but stops a LAN flood from spawning
// hundreds of threads or buffering gigabytes of payloads.
constexpr std::size_t kMaxConcurrentJobs = 16;

// Global budget for resident payload bytes across all in-flight jobs. The
// per-connection cap is 256 MiB; without a global cap, N clients could
// together pin N x 256 MiB of memory.
constexpr long long kMaxInFlightJobBytes = 512LL * 1024LL * 1024LL;

// Diagnostic archive quota in %TEMP%\PrtEasyServer_jobs.
constexpr unsigned long long kJobArchiveQuotaBytes = 1ULL * 1024ULL * 1024ULL * 1024ULL;  // 1 GiB

// Disambiguates archive files written within the same second.
std::atomic<unsigned> gJobArchiveSequence{0};

// RAII socket ownership. Each accepted connection is owned by exactly one
// handler; this removes the leak-on-early-return and double-close paths that
// accumulated around the manual ::closesocket calls.
class ScopedSocketClose {
public:
    explicit ScopedSocketClose(SOCKET socketHandle) : socket_(socketHandle) {}
    ~ScopedSocketClose() {
        if (socket_ != INVALID_SOCKET) {
            ::closesocket(socket_);
        }
    }
    ScopedSocketClose(const ScopedSocketClose&) = delete;
    ScopedSocketClose& operator=(const ScopedSocketClose&) = delete;
    void release() { socket_ = INVALID_SOCKET; }
private:
    SOCKET socket_;
};

std::wstring GetRegistryStringValue(HKEY rootKey, const std::wstring& subKey, const std::wstring& valueName) {
    HKEY keyHandle = nullptr;
    if (::RegOpenKeyExW(rootKey, subKey.c_str(), 0, KEY_READ, &keyHandle) != ERROR_SUCCESS) {
        return std::wstring();
    }

    DWORD type = 0;
    DWORD size = 0;
    std::wstring result;
    if (::RegQueryValueExW(keyHandle, valueName.c_str(), nullptr, &type, nullptr, &size) == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ)) {
        std::vector<wchar_t> buffer(size / sizeof(wchar_t) + 1, L'\0');
        if (::RegQueryValueExW(keyHandle, valueName.c_str(), nullptr, &type, reinterpret_cast<LPBYTE>(buffer.data()), &size) == ERROR_SUCCESS) {
            result.assign(buffer.data());
        }
    }

    ::RegCloseKey(keyHandle);
    return result;
}

std::vector<std::wstring> GetStartupValueNames() {
    return {kStartupValueName, L"PrtEasyServerCpp", L"PrinterOneManager"};
}

std::wstring GetDriverInfPathFromRegistry(const std::wstring& driverName, const std::wstring& environmentName) {
    const std::vector<std::wstring> environments = {
        environmentName,
        L"Windows x64",
        L"Windows NT x86"
    };
    const std::vector<std::wstring> versions = {
        L"Version-4",
        L"Version-3",
        L"Version-2"
    };

    for (const std::wstring& env : environments) {
        if (Trim(env).empty()) {
            continue;
        }
        for (const std::wstring& version : versions) {
            const std::wstring keyPath = L"SYSTEM\\CurrentControlSet\\Control\\Print\\Environments\\" + env +
                                         L"\\Drivers\\" + version + L"\\" + driverName;
            std::wstring infPath = GetRegistryStringValue(HKEY_LOCAL_MACHINE, keyPath, L"InfPath");
            infPath = Trim(infPath);
            if (infPath.empty()) {
                continue;
            }
            if (infPath.find(L":\\") == std::wstring::npos) {
                infPath = JoinPath(JoinPath(GetEnvVar(L"WINDIR").empty() ? L"C:\\Windows" : GetEnvVar(L"WINDIR"), L"INF"), infPath);
            }
            if (FileExists(infPath)) {
                return infPath;
            }
        }
    }
    return std::wstring();
}

std::vector<std::wstring> SplitMultiSz(const wchar_t* multiString) {
    std::vector<std::wstring> values;
    if (multiString == nullptr) {
        return values;
    }

    const wchar_t* current = multiString;
    while (*current != L'\0') {
        std::wstring item = current;
        if (!Trim(item).empty()) {
            values.push_back(item);
        }
        current += item.size() + 1;
    }
    return values;
}

std::string MakeAsciiDownloadName(const std::wstring& name) {
    const std::string utf8 = WideToUtf8(name);
    std::string output;
    output.reserve(utf8.size());
    for (unsigned char ch : utf8) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-') {
            output.push_back(static_cast<char>(ch));
        } else {
            output.push_back('_');
        }
    }
    if (output.empty()) {
        output = "download.bin";
    }
    return output;
}

std::string BuildHttpHeaderLine(const std::string& key, const std::string& value) {
    return key + ": " + value + "\r\n";
}

// Extracts a URL query parameter (after '?') from a raw request path, e.g.
// "/api/scan?device=x&dpi=300". Returns an empty string when absent.
std::string GetQueryParam(const std::string& path, const std::string& key) {
    const std::size_t q = path.find('?');
    if (q == std::string::npos) return std::string();
    const std::string query = path.substr(q + 1);
    const std::string needle = key + "=";
    std::size_t pos = 0;
    while (pos < query.size()) {
        const std::size_t amp = query.find('&', pos);
        const std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        if (pair.compare(0, needle.size(), needle) == 0) {
            std::string value = pair.substr(needle.size());
            // Percent-decode a couple of common cases.
            std::string decoded;
            for (std::size_t i = 0; i < value.size(); ++i) {
                if (value[i] == '%' && i + 2 < value.size()) {
                    const auto hex = [](char c) -> int {
                        if (c >= '0' && c <= '9') return c - '0';
                        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                        return -1;
                    };
                    const int hi = hex(value[i + 1]);
                    const int lo = hex(value[i + 2]);
                    if (hi >= 0 && lo >= 0) {
                        decoded.push_back(static_cast<char>((hi << 4) | lo));
                        i += 2;
                        continue;
                    }
                }
                decoded.push_back(value[i]);
            }
            return decoded;
        }
        pos = amp == std::string::npos ? query.size() : amp + 1;
    }
    return std::string();
}

// True for a tiny PJL control payload that carries no printable data:
// client printer-management tools send "@PJL ..." status queries through
// the RAW port. Queueing one leaves a phantom spooler job stuck in
// "printing" and trips the 8-second no-output warning. Real PJL-wrapped
// print jobs switch languages with "ENTER LANGUAGE", which is excluded.
bool IsPjlStatusProbe(const std::vector<unsigned char>& data) {
    constexpr std::size_t kMaxProbeBytes = 256;
    if (data.empty() || data.size() > kMaxProbeBytes) {
        return false;
    }
    std::string text;
    text.reserve(data.size());
    for (unsigned char ch : data) {
        text.push_back(static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch - 'A' + 'a' : ch));
    }
    if (text.find("@pjl") == std::string::npos) {
        return false;
    }
    if (text.find("enter language") != std::string::npos) {
        return false;
    }
    return true;
}

std::string DetectRawDataDescription(const std::vector<unsigned char>& data) {
    if (data.empty()) {
        return "empty";
    }

    // XPS/OpenXPS is an OPC ZIP package. This is a heuristic based on package
    // markers, not a full ZIP/XML validation.
    if (data.size() >= 4 && data[0] == 'P' && data[1] == 'K' &&
        ContainsByteMarker(data, "[Content_Types].xml") &&
        ContainsByteMarker(data, "FixedDocumentSequence.fdseq")) {
        return "XPS/OpenXPS (ZIP/OPC heuristic)";
    }

    // Apple Raster / URF uses the 8-byte UNIRAST signature.
    if (data.size() >= 8 && std::memcmp(data.data(), "UNIRAST\0", 8) == 0) {
        return "URF/Apple Raster (signature match)";
    }

    // PWG Raster uses the RaS2 sync word at the start of a raster stream.
    if (data.size() >= 4 && std::memcmp(data.data(), "RaS2", 4) == 0) {
        return "PWG Raster (RaS2 signature match)";
    }

    // PCLm has PDF-like content; do not classify every PDF as PCLm. Only
    // label it PCLm when a PCLm-specific marker is present in the header.
    if (data.size() >= 4 && data[0] == '%' && data[1] == 'P' && data[2] == 'D' && data[3] == 'F') {
        const std::size_t headerLength = (std::min)(data.size(), static_cast<std::size_t>(4096));
        const std::string header(data.begin(), data.begin() + headerLength);
        if (header.find("PCLm") != std::string::npos || header.find("PCLmS") != std::string::npos) {
            return "PCLm (PDF header marker heuristic)";
        }
        return "PDF (PCLm not confirmed)";
    }

    if (data.size() >= 4 && data[0] == '%' && data[1] == '!' && data[2] == 'P' && data[3] == 'S') {
        return "PostScript";
    }
    if (data.size() >= 3 && data[0] == '^' && data[1] == 'X' && data[2] == 'A') {
        return "ZPL (Zebra label)";
    }
    if (LooksLikeEscPosPayload(data)) {
        return "ESC/POS (receipt/label)";
    }
    if (data.size() >= 2 && data[0] == 0x1B && data[1] == 0x25) {
        // ZjStream jobs open with the same PJL Universal Exit Language marker
        // as PCL jobs (the client's ZJS driver wraps the stream in @PJL), but
        // announce themselves via LANGUAGEHINT=ZJS or the JZJZ chunk magic.
        // They are host-based raster streams, not PCL, and must never be
        // routed to a PCL interpreter.
        const std::size_t headerLength = (std::min)(data.size(), static_cast<std::size_t>(4096));
        const std::string header(data.begin(), data.begin() + headerLength);
        if (header.find("LANGUAGEHINT=ZJS") != std::string::npos ||
            header.find("JZJZ") != std::string::npos) {
            return "ZjStream (ZJS) host-based raster";
        }
        return "PCL/PJL (ESC%-prefix heuristic)";
    }
    if (data[0] == 0x1B) {
        return "ESC-prefixed data (format unknown)";
    }
    return "Unknown/other RAW data";
}

bool IsWindowsInfDirectory(const std::wstring& folderPath) {
    return NormalizePathForCompare(folderPath) == NormalizePathForCompare(JoinPath(GetWindowsDirectoryPath(), L"INF"));
}

bool IsDriverStoreDirectory(const std::wstring& folderPath) {
    const std::wstring driverStoreRoot = JoinPath(JoinPath(JoinPath(GetWindowsDirectoryPath(), L"System32"), L"DriverStore"), L"FileRepository");
    return PathStartsWith(folderPath, driverStoreRoot);
}

std::wstring GetDriverStoreRoot() {
    return JoinPath(JoinPath(JoinPath(GetWindowsDirectoryPath(), L"System32"), L"DriverStore"), L"FileRepository");
}

std::wstring ReadTextFileForSearch(const std::wstring& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) {
        return std::wstring();
    }

    std::string data((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (data.empty()) {
        return std::wstring();
    }

    if (data.size() >= 2) {
        const unsigned char b0 = static_cast<unsigned char>(data[0]);
        const unsigned char b1 = static_cast<unsigned char>(data[1]);
        if (b0 == 0xFF && b1 == 0xFE) {
            return std::wstring(reinterpret_cast<const wchar_t*>(data.data() + 2),
                                reinterpret_cast<const wchar_t*>(data.data() + data.size()));
        }
    }

    if (data.size() >= 3 &&
        static_cast<unsigned char>(data[0]) == 0xEF &&
        static_cast<unsigned char>(data[1]) == 0xBB &&
        static_cast<unsigned char>(data[2]) == 0xBF) {
        return Utf8ToWide(data.substr(3));
    }

    const int utf8Len = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data.c_str(), static_cast<int>(data.size()), nullptr, 0);
    if (utf8Len > 0) {
        std::wstring wide(static_cast<std::size_t>(utf8Len), L'\0');
        ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data.c_str(), static_cast<int>(data.size()), &wide[0], utf8Len);
        return wide;
    }

    const int acpLen = ::MultiByteToWideChar(CP_ACP, 0, data.c_str(), static_cast<int>(data.size()), nullptr, 0);
    if (acpLen > 0) {
        std::wstring wide(static_cast<std::size_t>(acpLen), L'\0');
        ::MultiByteToWideChar(CP_ACP, 0, data.c_str(), static_cast<int>(data.size()), &wide[0], acpLen);
        return wide;
    }

    return std::wstring();
}

std::vector<std::wstring> BuildSearchTokens(const std::wstring& value) {
    std::vector<std::wstring> tokens;
    std::wstring current;

    for (wchar_t ch : ToLowerCopy(value)) {
        if ((ch >= L'a' && ch <= L'z') || (ch >= L'0' && ch <= L'9')) {
            current.push_back(ch);
        } else if (!current.empty()) {
            if (current.size() >= 3) {
                tokens.push_back(current);
            }
            current.clear();
        }
    }

    if (!current.empty() && current.size() >= 3) {
        tokens.push_back(current);
    }

    return tokens;
}

std::vector<std::wstring> BuildFileHintsFromPaths(const std::vector<std::wstring>& files) {
    std::vector<std::wstring> hints;
    for (const std::wstring& path : files) {
        const std::size_t sep = path.find_last_of(L"\\/");
        std::wstring base = sep == std::wstring::npos ? path : path.substr(sep + 1);
        base = ToLowerCopy(Trim(base));
        if (!base.empty() && std::find(hints.begin(), hints.end(), base) == hints.end()) {
            hints.push_back(base);
        }
    }
    return hints;
}

int ScoreDriverInfText(const std::wstring& infTextLower, const std::wstring& driverName, const std::vector<std::wstring>& fileHints) {
    int score = 0;
    const std::wstring driverLower = ToLowerCopy(Trim(driverName));
    if (!driverLower.empty() && infTextLower.find(driverLower) != std::wstring::npos) {
        score += 100;
    } else {
        const std::vector<std::wstring> tokens = BuildSearchTokens(driverLower);
        int matchedTokens = 0;
        for (const std::wstring& token : tokens) {
            if (infTextLower.find(token) != std::wstring::npos) {
                ++matchedTokens;
            }
        }
        if (!tokens.empty()) {
            if (matchedTokens == static_cast<int>(tokens.size())) {
                score += matchedTokens * 10;
            } else if (matchedTokens >= std::max(2, static_cast<int>(tokens.size() / 2))) {
                score += matchedTokens * 4;
            }
        }
    }

    for (const std::wstring& hint : fileHints) {
        if (!hint.empty() && infTextLower.find(hint) != std::wstring::npos) {
            score += 35;
        }
    }

    return score;
}

bool FindBestDriverStorePackage(const std::wstring& driverName,
                                const std::vector<std::wstring>& fileHints,
                                std::wstring* bestFolder,
                                std::wstring* bestInfPath) {
    const std::wstring driverStoreRoot = GetDriverStoreRoot();
    if (!DirectoryExists(driverStoreRoot)) {
        return false;
    }

    int bestScore = 0;
    std::wstring chosenFolder;
    std::wstring chosenInfPath;

    const std::vector<std::wstring> files = EnumerateFilesRecursive(driverStoreRoot);
    for (const std::wstring& path : files) {
        const std::wstring lower = ToLowerCopy(path);
        if (lower.size() < 4 || lower.substr(lower.size() - 4) != L".inf") {
            continue;
        }

        const std::wstring text = ReadTextFileForSearch(path);
        if (text.empty()) {
            continue;
        }

        const int score = ScoreDriverInfText(ToLowerCopy(text), driverName, fileHints);
        if (score <= 0) {
            continue;
        }

        const std::wstring folder = path.substr(0, path.find_last_of(L"\\/"));
        if (score > bestScore ||
            (score == bestScore && folder.size() < chosenFolder.size()) ||
            (score == bestScore && chosenFolder.empty())) {
            bestScore = score;
            chosenFolder = folder;
            chosenInfPath = path;
        }
    }

    if (bestScore <= 0 || chosenFolder.empty()) {
        return false;
    }

    if (bestFolder) {
        *bestFolder = chosenFolder;
    }
    if (bestInfPath) {
        *bestInfPath = chosenInfPath;
    }
    return true;
}

}  // namespace

PrinterServer::PrinterServer(std::function<void(const std::wstring&)> logCallback)
    : logCallback_(std::move(logCallback)),
      config_(configStore_.Load()) {
    // Sync the UI log level snapshot for the config loaded in the initializer
    // (UpdateConfig only runs when the settings change later).
    const std::wstring loadedLevel = NormalizeLogLevel(config_.logLevel);
    uiLogOrder_.store(loadedLevel == L"verbose" ? 2 : (loadedLevel == L"normal" ? 1 : 0),
                      std::memory_order_relaxed);
    // Route render-path step markers into the main log (verbose UI level
    // only) so a crash shows the exact stage it happened at.
    SetRenderTraceSink([this](const std::wstring& message) { LogVerbose(message); });
    WSADATA wsaData{};
    ::WSAStartup(MAKEWORD(2, 2), &wsaData);
}

PrinterServer::~PrinterServer() {
    Stop();
    SetRenderTraceSink(nullptr);
    ::WSACleanup();
}

// RAII bookkeeping so Stop() knows a detached worker is using *this. The
// concurrency slot is acquired by the accept loop before the worker starts;
// this guard only releases it when the worker finishes.
class ScopedServerJob {
public:
    explicit ScopedServerJob(PrinterServer* server) : server_(server) {}
    ~ScopedServerJob() { server_->JobLeave(); }
    ScopedServerJob(const ScopedServerJob&) = delete;
    ScopedServerJob& operator=(const ScopedServerJob&) = delete;
private:
    PrinterServer* server_;
};

// RAII accounting of resident payload bytes for one in-flight job.
class ScopedJobBytes {
public:
    ScopedJobBytes(PrinterServer* server, std::size_t bytes)
        : server_(server), bytes_(static_cast<long long>(bytes)) {
        server_->inFlightJobBytes_.fetch_add(bytes_, std::memory_order_relaxed);
    }
    ~ScopedJobBytes() { server_->inFlightJobBytes_.fetch_sub(bytes_, std::memory_order_relaxed); }
    ScopedJobBytes(const ScopedJobBytes&) = delete;
    ScopedJobBytes& operator=(const ScopedJobBytes&) = delete;
private:
    PrinterServer* server_;
    long long bytes_;
};

bool PrinterServer::AcquireJobSlot() {
    std::unique_lock<std::mutex> lock(jobCountMutex_);
    while (!stopRequested_ && activeJobs_ >= kMaxConcurrentJobs) {
        jobCountCv_.wait_for(lock, std::chrono::milliseconds(200));
    }
    if (stopRequested_) {
        return false;
    }
    ++activeJobs_;
    return true;
}

void PrinterServer::JobLeave() {
    {
        std::lock_guard<std::mutex> lock(jobCountMutex_);
        --activeJobs_;
    }
    jobCountCv_.notify_all();
}

void PrinterServer::CleanupJobArchiveQuota() const {
    wchar_t tempRoot[MAX_PATH] = {};
    if (::GetEnvironmentVariableW(L"TEMP", tempRoot, MAX_PATH) <= 0) {
        return;
    }
    const std::wstring archiveDir = std::wstring(tempRoot) + L"\\PrtEasyServer_jobs";
    const std::wstring pattern = archiveDir + L"\\job_*.prn";

    // Age out the render diagnostic dump (%TEMP%\PrtEasyServer_render_dump.bmp).
    // The dump overwrites a fixed name so it can never accumulate, but it is
    // still up to ~25 MB of one-off diagnostic data: keep it for 7 days so a
    // blank-page investigation stays possible, then let the next startup
    // remove it. Runs before the archive quota early-return below.
    constexpr unsigned long long kRenderDumpMaxAgeDays = 7;
    const unsigned long long nowFileTime = []() {
        FILETIME now{};
        ::GetSystemTimeAsFileTime(&now);
        return (static_cast<unsigned long long>(now.dwHighDateTime) << 32) | now.dwLowDateTime;
    }();
    const unsigned long long dumpMaxAge = kRenderDumpMaxAgeDays * 24ULL * 3600ULL * 10000000ULL;  // 100ns ticks
    {
        const std::wstring dumpPath = std::wstring(tempRoot) + L"\\PrtEasyServer_render_dump.bmp";
        WIN32_FIND_DATAW dumpData{};
        HANDLE dumpFind = ::FindFirstFileW(dumpPath.c_str(), &dumpData);
        if (dumpFind != INVALID_HANDLE_VALUE) {
            ::FindClose(dumpFind);
            if ((dumpData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                const unsigned long long lastWrite =
                    (static_cast<unsigned long long>(dumpData.ftLastWriteTime.dwHighDateTime) << 32) |
                    dumpData.ftLastWriteTime.dwLowDateTime;
                if (nowFileTime > dumpMaxAge && lastWrite < nowFileTime - dumpMaxAge) {
                    if (::DeleteFileW(dumpPath.c_str())) {
                        Log(UiText(L"Expired render diagnostic dump (older than 7 days) removed.",
                                   L"已刪除超過 7 天的渲染診斷轉儲檔案。"));
                    }
                }
            }
        }
    }

    struct ArchiveFile {
        std::wstring path;
        unsigned long long size = 0;
        unsigned long long lastWrite = 0;  // FILETIME as scalar for sorting
    };
    std::vector<ArchiveFile> files;
    WIN32_FIND_DATAW findData{};
    HANDLE find = ::FindFirstFileW(pattern.c_str(), &findData);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            continue;
        }
        ArchiveFile file;
        file.path = archiveDir + L"\\" + findData.cFileName;
        file.size = (static_cast<unsigned long long>(findData.nFileSizeHigh) << 32) | findData.nFileSizeLow;
        file.lastWrite = (static_cast<unsigned long long>(findData.ftLastWriteTime.dwHighDateTime) << 32) |
                         findData.ftLastWriteTime.dwLowDateTime;
        files.push_back(file);
    } while (::FindNextFileW(find, &findData));
    ::FindClose(find);

    unsigned long long total = 0;
    for (const ArchiveFile& file : files) {
        total += file.size;
    }
    if (total <= kJobArchiveQuotaBytes) {
        return;
    }

    // Oldest first, then delete until the directory is back inside the quota.
    std::sort(files.begin(), files.end(),
              [](const ArchiveFile& a, const ArchiveFile& b) { return a.lastWrite < b.lastWrite; });
    unsigned long long deletedBytes = 0;
    unsigned int deletedCount = 0;
    for (const ArchiveFile& file : files) {
        if (total <= kJobArchiveQuotaBytes) {
            break;
        }
        if (::DeleteFileW(file.path.c_str())) {
            total -= file.size;
            deletedBytes += file.size;
            ++deletedCount;
        }
    }
    if (deletedCount > 0) {
        Log(FormatString(UiText(L"Job archive cleanup removed %u file(s) (%u MiB) to keep the %u MiB quota.",
                                L"\u4efb\u52d9\u7559\u6a94\u6e05\u7406\u522a\u9664 %u \u500b\u6a94\u6848\uff08%u MiB\uff09\uff0c\u4ee5\u7dad\u6301 %u MiB \u9650\u984d\u3002").c_str(),
                         deletedCount,
                         static_cast<unsigned int>(deletedBytes / (1024ULL * 1024ULL)),
                         static_cast<unsigned int>(kJobArchiveQuotaBytes / (1024ULL * 1024ULL))));
    }
}

void PrinterServer::WaitForActiveJobs() {
    std::unique_lock<std::mutex> lock(jobCountMutex_);
    if (activeJobs_ != 0) {
        Log(FormatString(UiText(L"Waiting for %d active job(s) to finish before stopping.",
                                L"正在等待 %d 個進行中的工作完成後停止。").c_str(),
                         activeJobs_));
        jobCountCv_.wait(lock, [this]() { return activeJobs_ == 0; });
    }
}

AppConfig PrinterServer::GetConfigCopy() const {
    std::lock_guard<std::mutex> lock(configMutex_);
    return config_;
}

void PrinterServer::UpdateConfig(const AppConfig& config) {
    std::lock_guard<std::mutex> lock(configMutex_);
    config_ = config;
    const std::wstring level = NormalizeLogLevel(config.logLevel);
    if (level == L"verbose") {
        uiLogOrder_.store(2, std::memory_order_relaxed);
    } else if (level == L"normal") {
        uiLogOrder_.store(1, std::memory_order_relaxed);
    } else {
        uiLogOrder_.store(0, std::memory_order_relaxed);
    }
}

bool PrinterServer::SaveConfig() {
    std::lock_guard<std::mutex> lock(configMutex_);
    return configStore_.Save(config_);
}

std::wstring PrinterServer::GetConfigPath() const {
    return configStore_.GetConfigPath();
}

int PrinterServer::UiLogOrder() const {
    return uiLogOrder_.load(std::memory_order_relaxed);
}

void PrinterServer::LogEssential(const std::wstring& message) const {
    const std::wstring full = L"[" + CurrentTimestamp() + L"] " + message;
    AppendPersistentLogLine(full);
    if (logCallback_) {
        logCallback_(full);
    }
}

void PrinterServer::LogVerbose(const std::wstring& message) const {
    AppendPersistentLogLine(L"[" + CurrentTimestamp() + L"] " + message);
    if (logCallback_ && UiLogOrder() >= 2) {
        logCallback_(L"[" + CurrentTimestamp() + L"] " + message);
    }
}

void PrinterServer::Log(const std::wstring& message) const {
    const std::wstring full = L"[" + CurrentTimestamp() + L"] " + message;
    AppendPersistentLogLine(full);
    if (logCallback_ && UiLogOrder() >= 1) {
        logCallback_(full);
    }
}

std::wstring PrinterServer::UiText(const std::wstring& english, const std::wstring& traditionalChinese) const {
    // Taiwan -> mainland terminology (applied after glyph conversion; the
    // LCMAP_SIMPLIFIED_CHINESE mapping only swaps character shapes, not
    // vocabulary: 佇列 stays 伫列, not 队列).
    static const std::vector<std::pair<std::wstring, std::wstring>> kTermMap = {
        {L"\u4f47\u5217", L"\u961f\u5217"},                       // 佇列/伫列 -> 队列
        {L"\u4f4d\u5143\u7d44", L"\u5b57\u8282"},                 // 位元組 -> 字节
        {L"\u5370\u8868\u6a5f", L"\u6253\u5370\u673a"},           // 印表機 -> 打印机
        {L"\u5217\u5370", L"\u6253\u5370"},                       // 列印 -> 打印
        {L"\u4f3a\u670d\u5668", L"\u670d\u52a1\u5668"},           // 伺服器 -> 服务器
        {L"\u8cc7\u6599\u593e", L"\u6587\u4ef6\u5939"},           // 資料夾 -> 文件夹
        {L"\u6a94\u6848", L"\u6587\u4ef6"},                       // 檔案 -> 文件
        {L"\u9810\u8a2d", L"\u9ed8\u8ba4"},                       // 預設 -> 默认
        {L"\u9023\u63a5\u57e0", L"\u7aef\u53e3"},                 // 連接埠 -> 端口
        {L"\u7db2\u8def", L"\u7f51\u7edc"},                       // 網路 -> 网络
        {L"\u652f\u63f4", L"\u652f\u6301"},                       // 支援 -> 支持
        {L"\u9a45\u52d5\u7a0b\u5f0f", L"\u9a71\u52a8\u7a0b\u5e8f"}, // 驅動程式 -> 驱动程序
    };
    auto convertTerms = [](const std::wstring& text) {
        std::wstring result = text;
        for (const auto& term : kTermMap) {
            std::size_t pos = 0;
            while ((pos = result.find(term.first, pos)) != std::wstring::npos) {
                result.replace(pos, term.first.size(), term.second);
                pos += term.second.size();
            }
        }
        return result;
    };
    std::lock_guard<std::mutex> lock(configMutex_);
    const std::wstring language = ToLowerCopy(Trim(config_.language));
    if (language == L"tw" || language == L"zh-tw") return traditionalChinese;
    if (language == L"zh-cn" || language == L"zh-hans") {
        const int required = ::LCMapStringEx(L"zh-CN", LCMAP_SIMPLIFIED_CHINESE,
                                             traditionalChinese.c_str(), -1, nullptr, 0, nullptr, nullptr, 0);
        if (required > 0) {
            std::wstring converted(static_cast<std::size_t>(required), L'\0');
            if (::LCMapStringEx(L"zh-CN", LCMAP_SIMPLIFIED_CHINESE,
                                traditionalChinese.c_str(), -1, converted.data(), required, nullptr, nullptr, 0) > 0) {
                if (!converted.empty() && converted.back() == L'\0') converted.pop_back();
                return convertTerms(converted);
            }
        }
    }
    return english;
}

std::vector<PrinterConfigEntry> PrinterServer::GetActivePrinters() const {
    std::lock_guard<std::mutex> lock(configMutex_);
    std::vector<PrinterConfigEntry> active;
    for (const PrinterConfigEntry& entry : config_.printers) {
        PrinterConfigEntry cleaned = entry;
        cleaned.printerName = Trim(cleaned.printerName);
        if (!cleaned.printerName.empty() && cleaned.port > 0 && cleaned.port <= 65535) {
            active.push_back(cleaned);
        }
    }
    return active;
}

int PrinterServer::GetWebPort() const {
    std::lock_guard<std::mutex> lock(configMutex_);
    if (config_.webPort <= 0 || config_.webPort > 65535) {
        return 80;
    }
    return config_.webPort;
}

std::vector<std::wstring> PrinterServer::EnumerateInstalledPrinters() const {
    DWORD needed = 0;
    DWORD returned = 0;
    ::EnumPrintersW(PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS, nullptr, 4, nullptr, 0, &needed, &returned);
    if (needed == 0) {
        return {};
    }

    std::vector<unsigned char> buffer(needed);
    if (!::EnumPrintersW(PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS, nullptr, 4, buffer.data(), needed, &needed, &returned)) {
        return {};
    }

    PRINTER_INFO_4W* printers = reinterpret_cast<PRINTER_INFO_4W*>(buffer.data());
    std::vector<std::wstring> names;
    for (DWORD i = 0; i < returned; ++i) {
        if (printers[i].pPrinterName != nullptr) {
            names.push_back(printers[i].pPrinterName);
        }
    }
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

PrinterDetails PrinterServer::QueryPrinterDetails(const std::wstring& printerName) const {
    PrinterDetails details;
    details.printerName = printerName;
    details.driverName = printerName;

    HANDLE printerHandle = nullptr;
    if (!::OpenPrinterW(const_cast<LPWSTR>(printerName.c_str()), &printerHandle, nullptr)) {
        return details;
    }

    DWORD needed = 0;
    ::GetPrinterW(printerHandle, 2, nullptr, 0, &needed);
    if (needed > 0) {
        std::vector<unsigned char> buffer(needed);
        if (::GetPrinterW(printerHandle, 2, buffer.data(), needed, &needed)) {
            PRINTER_INFO_2W* info = reinterpret_cast<PRINTER_INFO_2W*>(buffer.data());
            if (info->pPrinterName) {
                details.printerName = info->pPrinterName;
            }
            if (info->pDriverName) {
                details.driverName = info->pDriverName;
            }
            if (info->pPortName) {
                details.printerPortName = info->pPortName;
            }
        }
    }

    ::ClosePrinter(printerHandle);
    return details;
}

std::vector<WebPrinterEntry> PrinterServer::BuildWebEntries() const {
    std::vector<PrinterConfigEntry> printers = GetActivePrinters();
    const std::wstring hostName = GetComputerNameShort();
    const std::wstring hostIp = GetLocalIPv4Address();
    std::vector<WebPrinterEntry> entries;

    for (std::size_t i = 0; i < printers.size(); ++i) {
        const PrinterConfigEntry& printer = printers[i];
        const PrinterDetails details = QueryPrinterDetails(printer.printerName);

        WebPrinterEntry entry;
        entry.index = static_cast<int>(i + 1);
        entry.printerName = details.printerName.empty() ? printer.printerName : details.printerName;
        entry.driverName = details.driverName.empty() ? printer.printerName : details.driverName;
        entry.hostName = hostName;
        entry.hostIp = hostIp;
        entry.port = printer.port;
        entry.addrMode = NormalizeAddrMode(printer.addrMode);
        entry.tcpPortName = MakeTcpPortName(hostName, printer.port);
        entry.driverArchiveName = SanitizeFileName(entry.driverName) + L".zip";
        entry.driverArchivePath = JoinPath(GetDriverArchiveDirectory(), entry.driverArchiveName);
        DriverProfile probeProfile;
        std::wstring probeError;
        if (driver_probe::ProbeDriverProfile(printer.printerName, &probeProfile, &probeError) &&
            probeProfile.isCaptClass) {
            entry.captClass = true;
        }
        entries.push_back(entry);
    }

    return entries;
}

bool PrinterServer::EnsureFirewallPortRule(int port, const std::wstring& ruleName) const {
    if (port <= 0 || port > 65535) {
        return false;
    }

    std::wstring deleteCommand = L"netsh advfirewall firewall delete rule name=\"";
    deleteCommand += ruleName;
    deleteCommand += L"\" protocol=TCP localport=";
    deleteCommand += std::to_wstring(port);
    DWORD deleteExitCode = 0;
    RunHiddenProcess(deleteCommand, &deleteExitCode, nullptr);

    std::wstring command = L"netsh advfirewall firewall add rule name=\"";
    command += ruleName;
    command += L"\" dir=in action=allow protocol=TCP localport=";
    command += std::to_wstring(port);
    // Scope the rule to the local subnet: printers live on the same LAN
    // segment, so this keeps the print ports reachable where they are used
    // while the machine is not exposed on foreign/untrusted networks (a
    // laptop on hotel Wi-Fi previously opened these ports to that network).
    // The profile list stays "any" on purpose: office LANs classified as
    // Public by Windows must keep working.
    command += L" remoteip=localsubnet";

    DWORD exitCode = 0;
    std::wstring output;
    const bool ok = RunHiddenProcess(command, &exitCode, &output) && exitCode == 0;
    if (ok) {
        LogVerbose(FormatString(UiText(L"Firewall rule ready: %s (TCP %d)",
                                       L"已建立防火牆規則: %s (TCP %d)").c_str(),
                                ruleName.c_str(), port));
    } else {
        const std::wstring reason = Trim(output).empty() ? FormatLastErrorMessage() : Trim(output);
        Log(FormatString(UiText(L"Firewall rule failed: %s (TCP %d) - %s",
                                L"建立防火牆規則失敗: %s (TCP %d) - %s").c_str(),
                         ruleName.c_str(), port, reason.c_str()));
    }
    return ok;
}

void PrinterServer::EnsureFirewallRules() const {
    if (!IsRunningAsAdmin()) {
        Log(UiText(L"Firewall rule setup skipped because administrator privileges are required.",
                   L"略過建立防火牆規則，需系統管理員權限。"));
        return;
    }

    const std::vector<PrinterConfigEntry> printers = GetActivePrinters();
    for (const PrinterConfigEntry& printer : printers) {
        EnsureFirewallPortRule(printer.port, FormatString(L"%s RAW %d", kAppDisplayName, printer.port));
    }
    EnsureFirewallPortRule(GetWebPort(), FormatString(L"%s WEB %d", kAppDisplayName, GetWebPort()));
    // The LPD listener is inbound too; without this rule traditional LPD
    // clients (and phones on a Public-classified network) cannot reach port
    // 515 even though the listener itself is running.
    bool lpdEnabled = false;
    int lpdPort = 515;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        lpdEnabled = config_.enableLpd;
        lpdPort = config_.lpdPort;
    }
    if (lpdEnabled) {
        EnsureFirewallPortRule(lpdPort, FormatString(L"%s LPD %d", kAppDisplayName, lpdPort));
    }
    Log(FormatString(UiText(L"Firewall rules ready (%u rules).",
                            L"防火牆規則已就緒（共 %u 條）。").c_str(),
                     static_cast<unsigned>(printers.size() + 1 + (lpdEnabled ? 1u : 0u))));
}

bool PrinterServer::Start() {
    if (running_) {
        Log(UiText(L"Server is already running.", L"伺服器已在運行中。"));
        return false;
    }

    const std::vector<PrinterConfigEntry> printers = GetActivePrinters();
    if (printers.empty()) {
        Log(UiText(L"No configured printer entries.", L"目前沒有有效的印表機設定。"));
        return false;
    }

    // Build per-printer driver capability profiles so AUTO mode can pick a
    // concrete transport (RAW / XPS / RENDER) at job time. Probing is
    // best-effort: failures leave a conservative profile and are logged, but
    // never block startup.
    {
        // driverProfilesMutex_ is only ever held for map operations; the
        // slow probe work itself runs before the listeners accept traffic.
        std::lock_guard<std::mutex> lock(driverProfilesMutex_);
        driverProfiles_.clear();
        for (const PrinterConfigEntry& printer : printers) {
            DriverProfile profile;
            std::wstring probeError;
            if (!driver_probe::ProbeDriverProfile(printer.printerName, &profile, &probeError)) {
                Log(FormatString(L"[AUTO] Driver probe failed for %s: %s (using conservative RENDER default).",
                                 printer.printerName.c_str(), probeError.c_str()));
            } else {
                LogVerbose(FormatString(L"[AUTO] Driver profile for %s: %s",
                                        printer.printerName.c_str(),
                                        driver_probe::DescribeProfile(profile).c_str()));
            }
            driverProfiles_[printer.printerName] = profile;
        }
        Log(FormatString(UiText(L"Driver profiles ready (%u printers).",
                                L"驅動檔案已就緒（%u 台印表機）。").c_str(),
                         static_cast<unsigned>(printers.size())));
    }

    std::vector<int> ports;
    ports.reserve(printers.size());
    for (const PrinterConfigEntry& printer : printers) {
        if (std::find(ports.begin(), ports.end(), printer.port) != ports.end()) {
            Log(UiText(L"Duplicate RAW ports found in configuration.",
                       L"印表機設定中的 RAW 連接埠重複。"));
            return false;
        }
        ports.push_back(printer.port);
    }

    const int webPort = GetWebPort();
    if (std::find(ports.begin(), ports.end(), webPort) != ports.end()) {
        Log(UiText(L"Web port conflicts with a printer RAW port.",
                   L"網頁連接埠不可與印表機 RAW 連接埠重複。"));
        return false;
    }

    bool lpdEnabled = false;
    int lpdPort = 515;
    bool mdnsEnabled = true;
    {
        std::lock_guard<std::mutex> lock(configMutex_);
        lpdEnabled = config_.enableLpd;
        lpdPort = config_.lpdPort;
        mdnsEnabled = config_.enableMdns;
    }
    if (lpdEnabled && std::find(ports.begin(), ports.end(), lpdPort) != ports.end()) {
        Log(UiText(L"The LPD port conflicts with a printer RAW port.",
                   L"LPD 連接埠不可與印表機 RAW 連接埠重複。"));
        return false;
    }

    EnsureFirewallRules();

    // Trim the diagnostic archive before serving traffic so a machine that
    // has been running for years starts with a bounded %TEMP% footprint.
    CleanupJobArchiveQuota();

    std::vector<std::unique_ptr<ListenerContext>> newListeners;
    auto cleanupNewListeners = [&newListeners]() {
        for (std::unique_ptr<ListenerContext>& listener : newListeners) {
            if (listener->socketHandle != INVALID_SOCKET) {
                ::closesocket(listener->socketHandle);
                listener->socketHandle = INVALID_SOCKET;
            }
        }
        newListeners.clear();
    };
    // CreateRawListener builds one listening socket for a printer port.
    // family AF_INET binds 0.0.0.0 (all IPv4); AF_INET6 binds :: with
    // IPV6_V6ONLY so the two sockets never conflict and together accept
    // every address the clients may resolve the server hostname to.
    const auto createRawListener = [&](int family, PrinterConfigEntry printerEntry,
                                       std::vector<std::unique_ptr<ListenerContext>>& out) -> bool {
        std::unique_ptr<ListenerContext> listener(new ListenerContext());
        listener->printer = printerEntry;
        listener->socketHandle = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
        if (listener->socketHandle == INVALID_SOCKET) {
            return false;
        }
        // SO_REUSEADDR on Windows allows a second process to bind the same
        // port and silently steal or split the traffic. A listener that is
        // created fresh at startup does not need it; SO_EXCLUSIVEADDRUSE is
        // the documented safe alternative and surfaces port conflicts as a
        // bind error instead of a hijack.
        const BOOL exclusive = TRUE;
        ::setsockopt(listener->socketHandle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                     reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
        if (family == AF_INET6) {
            DWORD v6only = 1;
            ::setsockopt(listener->socketHandle, IPPROTO_IPV6, IPV6_V6ONLY,
                         reinterpret_cast<const char*>(&v6only), sizeof(v6only));
        }
        sockaddr_storage addr{};
        int addrLen = 0;
        if (family == AF_INET6) {
            sockaddr_in6* v6 = reinterpret_cast<sockaddr_in6*>(&addr);
            v6->sin6_family = AF_INET6;
            v6->sin6_addr = in6addr_any;
            v6->sin6_port = htons(static_cast<u_short>(printerEntry.port));
            addrLen = sizeof(sockaddr_in6);
        } else {
            sockaddr_in* v4 = reinterpret_cast<sockaddr_in*>(&addr);
            v4->sin_family = AF_INET;
            v4->sin_addr.s_addr = htonl(INADDR_ANY);
            v4->sin_port = htons(static_cast<u_short>(printerEntry.port));
            addrLen = sizeof(sockaddr_in);
        }
        if (::bind(listener->socketHandle, reinterpret_cast<sockaddr*>(&addr), addrLen) != 0) {
            ::closesocket(listener->socketHandle);
            return false;
        }
        if (::listen(listener->socketHandle, SOMAXCONN) != 0) {
            ::closesocket(listener->socketHandle);
            return false;
        }
        out.push_back(std::move(listener));
        return true;
    };

    // One concise startup line per port: "RAW %d (IPv4+IPv6)" when the
    // opportunistic IPv6 socket came up too, plain otherwise. The old code
    // logged once per socket (three lines per port on dual-stack machines),
    // which drowned the startup log.
    struct RawPortSummary { int port; std::wstring printerName; bool v6ok; };
    std::vector<RawPortSummary> rawSummaries;
    for (const PrinterConfigEntry& printer : printers) {
        if (!createRawListener(AF_INET, printer, newListeners)) {
            Log(UiText(L"Failed to bind RAW port (IPv4).",
                       L"綁定 RAW 連接埠（IPv4）失敗。"));
            cleanupNewListeners();
            return false;
        }
        // IPv6 listener is opportunistic: machines without IPv6 (or with it
        // disabled) keep working over IPv4 only. It exists so that clients
        // resolving the server hostname to an AAAA record (which used to
        // make the port monitor silently fail) can connect as well.
        const bool v6ok = createRawListener(AF_INET6, printer, newListeners);
        rawSummaries.push_back({printer.port, printer.printerName, v6ok});
    }

    listeners_ = std::move(newListeners);
    stopRequested_ = false;
    running_ = true;

    for (std::unique_ptr<ListenerContext>& listener : listeners_) {
        listener->thread = std::thread(&PrinterServer::RawAcceptLoop, this, listener.get());
    }
    for (const RawPortSummary& summary : rawSummaries) {
        if (summary.v6ok) {
            LogVerbose(FormatString(UiText(L"Listening on RAW %d (IPv4+IPv6) for printer: %s",
                                           L"已開始監聽 RAW %d（IPv4+IPv6），印表機: %s").c_str(),
                                    summary.port, summary.printerName.c_str()));
        } else {
            LogVerbose(FormatString(UiText(L"Listening on RAW %d for printer: %s",
                                           L"已開始監聽 RAW %d，印表機: %s").c_str(),
                                    summary.port, summary.printerName.c_str()));
            Log(FormatString(UiText(L"IPv6 RAW listener unavailable on port %d; IPv4 still active.",
                                    L"連接埠 %d 的 IPv6 RAW 監聽不可用，IPv4 繼續服務。").c_str(),
                             summary.port));
        }
    }
    Log(FormatString(UiText(L"RAW listeners ready (%u printers).",
                            L"RAW 監聽已就緒（%u 台印表機）。").c_str(),
                     static_cast<unsigned>(rawSummaries.size())));

    httpSocket_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (httpSocket_ != INVALID_SOCKET) {
        const BOOL exclusive = TRUE;
        ::setsockopt(httpSocket_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                     reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));

        sockaddr_in httpAddr{};
        httpAddr.sin_family = AF_INET;
        httpAddr.sin_addr.s_addr = htonl(INADDR_ANY);
        httpAddr.sin_port = htons(static_cast<u_short>(webPort));
        if (::bind(httpSocket_, reinterpret_cast<sockaddr*>(&httpAddr), sizeof(httpAddr)) == 0 && ::listen(httpSocket_, SOMAXCONN) == 0) {
            httpThread_ = std::thread(&PrinterServer::HttpAcceptLoop, this, httpSocket_);
            // IPv6 web listener is opportunistic, mirroring the RAW
            // listeners: serves clients that resolve the server hostname to
            // an AAAA record. Machines without IPv6 keep IPv4-only service.
            bool v6HttpUp = false;
            httpSocketV6_ = ::socket(AF_INET6, SOCK_STREAM, IPPROTO_TCP);
            if (httpSocketV6_ != INVALID_SOCKET) {
                const BOOL exclusive = TRUE;
                ::setsockopt(httpSocketV6_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                             reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
                const DWORD v6only = 1;
                ::setsockopt(httpSocketV6_, IPPROTO_IPV6, IPV6_V6ONLY,
                             reinterpret_cast<const char*>(&v6only), sizeof(v6only));
                sockaddr_in6 httpAddr6{};
                httpAddr6.sin6_family = AF_INET6;
                httpAddr6.sin6_addr = in6addr_any;
                httpAddr6.sin6_port = htons(static_cast<u_short>(webPort));
                if (::bind(httpSocketV6_, reinterpret_cast<sockaddr*>(&httpAddr6), sizeof(httpAddr6)) == 0 &&
                    ::listen(httpSocketV6_, SOMAXCONN) == 0) {
                    httpThreadV6_ = std::thread(&PrinterServer::HttpAcceptLoop, this, httpSocketV6_);
                    v6HttpUp = true;
                } else {
                    ::closesocket(httpSocketV6_);
                    httpSocketV6_ = INVALID_SOCKET;
                }
            }
            // One concise line; the (IPv4+IPv6) tag doubles as the IPv6
            // success indicator instead of a separate log line.
            LogEssential(FormatString(UiText(v6HttpUp ? L"Web setup page (IPv4+IPv6): %s"
                                             : L"Web setup page: %s",
                                    v6HttpUp ? L"網頁設定頁面（IPv4+IPv6）: %s"
                                             : L"網頁設定頁面: %s").c_str(),
                             GetWebUrl().c_str()));
        } else {
            Log(FormatString(UiText(L"Web server could not bind to port %d.",
                                    L"網頁伺服器無法綁定到連接埠 %d。").c_str(),
                             webPort));
            ::closesocket(httpSocket_);
            httpSocket_ = INVALID_SOCKET;
        }
    }

    LogEssential(UiText(L"Server started.", L"伺服器已啟動。"));
    StartDriverPackagingThread();

    // The LPD listener serves clients that only speak RFC 1179.
    if (lpdEnabled) {
        std::vector<LpdPrinterEntry> lpdEntries;
        for (const PrinterConfigEntry& printer : GetActivePrinters()) {
            LpdPrinterEntry entry;
            entry.printerName = printer.printerName;
            entry.queueName = printer.printerName;
            entry.port = printer.port;
            lpdEntries.push_back(entry);
        }
        std::wstring lpdError;
        if (StartLpdListener(lpdEntries, lpdPort, &lpdError)) {
            Log(lpdError);
        } else {
            Log(lpdError);
        }
    }

    // Advertise the queues over multicast DNS so clients can find them.
    if (mdnsEnabled) {
        // The LPD listener above (if any) is published alongside the raw
        // service: "_printer._tcp" is the type Android apps such as
        // PrinterShare actually browse for.
        bool lpdAdvertised = false;
        int lpdAdvertisePort = 0;
        {
            std::lock_guard<std::mutex> lock(configMutex_);
            lpdAdvertised = config_.enableLpd;
            lpdAdvertisePort = config_.lpdPort;
        }
        std::vector<MdnsPrinterEntry> mdnsEntries;
        for (const PrinterConfigEntry& printer : GetActivePrinters()) {
            MdnsPrinterEntry entry;
            entry.printerName = printer.printerName;
            entry.port = printer.port;
            entry.mode = NormalizePrintMode(printer.mode);
            entry.lpdPort = (lpdAdvertised && lpdAdvertisePort > 0) ? lpdAdvertisePort : 0;
            mdnsEntries.push_back(entry);
        }
        std::wstring mdnsError;
        if (!StartMdnsBroadcaster(mdnsEntries, &mdnsError)) {
            Log(mdnsError);
        } else if (!mdnsEntries.empty()) {
            Log(FormatString(UiText(L"mDNS discovery advertisement is active for %u printer(s).",
                                    L"已啟用 mDNS 探索廣播，共 %u 台印表機。").c_str(),
                             static_cast<unsigned int>(mdnsEntries.size())));
        }
    } else {
        Log(UiText(L"mDNS discovery advertisement is disabled.",
                   L"已停用 mDNS 探索廣播。"));
    }

    return true;
}

void PrinterServer::Stop() {
    const bool wasRunning = running_ || !listeners_.empty() || httpSocket_ != INVALID_SOCKET ||
                            httpSocketV6_ != INVALID_SOCKET;
    stopRequested_ = true;
    running_ = false;

    if (httpSocket_ != INVALID_SOCKET) {
        ::closesocket(httpSocket_);
        httpSocket_ = INVALID_SOCKET;
    }
    if (httpSocketV6_ != INVALID_SOCKET) {
        ::closesocket(httpSocketV6_);
        httpSocketV6_ = INVALID_SOCKET;
    }
    if (httpThread_.joinable()) {
        httpThread_.join();
    }
    if (httpThreadV6_.joinable()) {
        httpThreadV6_.join();
    }

    for (std::unique_ptr<ListenerContext>& listener : listeners_) {
        if (listener->socketHandle != INVALID_SOCKET) {
            ::closesocket(listener->socketHandle);
            listener->socketHandle = INVALID_SOCKET;
        }
    }
    for (std::unique_ptr<ListenerContext>& listener : listeners_) {
        if (listener->thread.joinable()) {
            listener->thread.join();
        }
    }
    listeners_.clear();

    // The accept loops are joined, so no new worker can start. In-flight jobs
    // still reference this object (log sink, driver profiles, GDI state);
    // draining them here is what makes Stop() and the destructor safe.
    WaitForActiveJobs();

    if (driverThread_.joinable()) {
        driverThread_.join();
    }

    StopMdnsBroadcaster();
    StopLpdListener();

    if (wasRunning) {
        Log(UiText(L"Server stopped.", L"伺服器已停止。"));
    }
}

bool PrinterServer::IsRunning() const {
    return running_;
}

std::wstring PrinterServer::GetWebUrl() const {
    const std::wstring ip = GetLocalIPv4Address();
    const int port = GetWebPort();
    if (port == 80) {
        return L"http://" + ip;
    }
    return L"http://" + ip + L":" + std::to_wstring(port);
}

std::wstring PrinterServer::GetLogDirectory() const {
    // Mirror AppendPersistentLogLine: prefer the exe-side logs folder and
    // fall back to %LOCALAPPDATA% when the primary location is not writable.
    const std::wstring primary = JoinPath(GetModuleDirectory(), L"logs");
    if (EnsureDirectory(primary)) return primary;
    const std::wstring localAppData = GetEnvVar(L"LOCALAPPDATA");
    if (!localAppData.empty()) {
        const std::wstring fallback = JoinPath(JoinPath(localAppData, L"PrtEasyServer"), L"logs");
        if (EnsureDirectory(fallback)) return fallback;
    }
    return primary;
}

std::wstring PrinterServer::ResolveEffectiveMode(const std::wstring& printerName, const std::vector<unsigned char>& data) const {
    DriverProfile profile;
    {
        // Short map read; never hold driverMutex_ (archive creation) here or
        // one slow web download would stall every print job on the server.
        std::lock_guard<std::mutex> lock(driverProfilesMutex_);
        auto it = driverProfiles_.find(printerName);
        if (it != driverProfiles_.end()) {
            profile = it->second;
        }
    }

    // 1. A native page-description language (PCL/PJL/PostScript) is forwarded
    //    verbatim via RAW whenever the queue can plausibly consume it. RAW
    //    keeps the payload's own paper-size, form and tray selections intact;
    //    rasterising throws them away (a 49 KB waybill job once rasterised
    //    into 98 Letter sheets that jammed the queue waiting for a custom
    //    sheet). Only a host-based queue — whose firmware cannot interpret
    //    the stream at all — benefits from the optional GhostPDL engine.
    if (LooksLikeNativePrintLanguage(data)) {
        const bool hostBasedQueue = profile.driverInstalled && profile.isHostBased;
        if (hostBasedQueue && IsPdlToolAvailable()) {
            return L"render";
        }
        return L"raw";
    }

    const RenderJobKind kind = DetectRenderJobKind(data);
    switch (kind) {
        case RenderJobKind::Xps:
            // Prefer the first-class XPS Print API when the driver can consume
            // XPS; otherwise rasterise through RENDER.
            return profile.isXpsCapable ? L"xps" : L"render";
        case RenderJobKind::Pdf:
            // PrintRendered rasterises via PDFium, or degrades to RAW when
            // PDFium is absent, so RENDER is always a safe choice here.
            return L"render";
        case RenderJobKind::Image:
            return L"render";
        case RenderJobKind::Text:
            return L"render";
        case RenderJobKind::Unknown:
        default:
            // Unrecognised binary (e.g. a host-based driver stream that missed
            // the native-language heuristics) must never be rendered as text:
            // one test page once exploded into 218 garbage pages. Pass it
            // through to the printer verbatim instead.
            return L"raw";
    }
}

bool PrinterServer::PrintRaw(const std::vector<unsigned char>& data, const std::wstring& printerName, const std::wstring& mode) const {
    const std::wstring normalizedMode = ToLowerCopy(mode);
    if (normalizedMode == L"auto") {
        // Defensive: callers should resolve AUTO before dispatching, but if an
        // "auto" value reaches here, resolve it now to a concrete transport.
        return PrintRaw(data, printerName, ResolveEffectiveMode(printerName, data));
    }
    if (normalizedMode == L"render") {
        RenderJobOptions options;
        std::wstring errorText;
        if (!PrintRendered(data, printerName, options, &errorText)) {
            Log(FormatString(L"Render print failed for %s: %s",
                             printerName.c_str(), errorText.c_str()));
            return false;
        }
        return true;
    }

    const bool xpsMode = (normalizedMode == L"xps");
    if (xpsMode) {
        if (!LooksLikeXpsPackage(data)) {
            Log(L"XPS mode selected, but received data does not look like a complete XPS/OpenXPS package; job rejected.");
            return false;
        }
        Log(FormatString(L"Detected XPS/OpenXPS package (%u bytes); submitting through Windows XPS Print API to %s.",
                         static_cast<unsigned int>(data.size()), printerName.c_str()));
        std::wstring errorText;
        if (!PrintXpsDocument(data, printerName, &errorText)) {
            Log(FormatString(L"XPS print failed for %s: %s", printerName.c_str(), errorText.c_str()));
            return false;
        }
        Log(FormatString(L"XPS job completed through Windows XPS Print API: %s (%u bytes).",
                         printerName.c_str(), static_cast<unsigned int>(data.size())));
        return true;
    }

    HANDLE printerHandle = nullptr;
    if (!::OpenPrinterW(const_cast<LPWSTR>(printerName.c_str()), &printerHandle, nullptr)) {
        Log(FormatString(UiText(L"OpenPrinter failed for %s: %s",
                                L"\u958b\u555f\u5370\u8868\u6a5f %s \u5931\u6557\uff1a%s").c_str(),
                         printerName.c_str(), FormatLastErrorMessage().c_str()));
        return false;
    }

    DOC_INFO_1W docInfo{};
    docInfo.pDocName = const_cast<LPWSTR>(L"PrtEasyServer RAW Job");
    docInfo.pDatatype = const_cast<LPWSTR>(L"RAW");

    DWORD jobId = ::StartDocPrinterW(printerHandle, 1, reinterpret_cast<LPBYTE>(&docInfo));
    if (jobId == 0) {
        Log(FormatString(UiText(L"StartDocPrinter failed for %s: %s",
                                L"\u958b\u59cb\u5217\u5370\u5de5\u4f5c %s \u5931\u6557\uff1a%s").c_str(),
                         printerName.c_str(), FormatLastErrorMessage().c_str()));
        ::ClosePrinter(printerHandle);
        return false;
    }

    if (!::StartPagePrinter(printerHandle)) {
        Log(FormatString(UiText(L"StartPagePrinter failed for %s: %s",
                                L"\u958b\u59cb\u5217\u5370\u9801\u9762 %s \u5931\u6557\uff1a%s").c_str(),
                         printerName.c_str(), FormatLastErrorMessage().c_str()));
        ::EndDocPrinter(printerHandle);
        ::ClosePrinter(printerHandle);
        return false;
    }

    DWORD written = 0;
    const BOOL ok = ::WritePrinter(printerHandle,
                                   const_cast<unsigned char*>(data.data()),
                                   static_cast<DWORD>(data.size()),
                                   &written);

    ::EndPagePrinter(printerHandle);
    ::EndDocPrinter(printerHandle);
    ::ClosePrinter(printerHandle);

    if (!ok || written != data.size()) {
        Log(FormatString(UiText(L"WritePrinter failed or incomplete for %s: %s",
                                L"\u5beb\u5165\u5370\u8868\u6a5f %s \u5931\u6557\uff1a%s").c_str(),
                         printerName.c_str(), FormatLastErrorMessage().c_str()));
        return false;
    }

    LogEssential(FormatString(UiText(L"Sent %lu bytes to printer: %s (spooler job #%lu)",
                            L"\u5df2\u50b3\u9001 %lu \u4f4d\u5143\u7d44\u5230\u5370\u8868\u6a5f\uff1a%s\uff08\u4f5c\u696d #%lu\uff09").c_str(),
                     written, printerName.c_str(), jobId));
    WatchRawJobStatus(printerName, jobId, written);
    return true;
}

// WritePrinter succeeding only means the local spooler accepted the RAW
// bytes; the job still has to leave the queue through the port monitor.
// A printer that is offline, paused, or waiting for paper keeps the job
// silently parked, which made "sent N bytes" misleading during diagnosis.
// Watch the job briefly and report how it ended.
void PrinterServer::WatchRawJobStatus(const std::wstring& printerName, DWORD jobId, DWORD bytes) const {
    HANDLE printerHandle = nullptr;
    if (!::OpenPrinterW(const_cast<LPWSTR>(printerName.c_str()), &printerHandle, nullptr)) {
        Log(FormatString(UiText(L"Could not reopen %s to observe spooler job #%lu: %s",
                                L"\u7121\u6cd5\u91cd\u65b0\u958b\u555f %s \u4ee5\u89c0\u5bdf\u5217\u5370\u5de5\u4f5c #%lu\uff1a%s").c_str(),
                         printerName.c_str(), jobId, FormatLastErrorMessage().c_str()));
        return;
    }

    auto describeStatus = [](DWORD status) -> std::wstring {
        std::wstring parts;
        auto append = [&parts](const wchar_t* text) {
            if (!parts.empty()) parts += L", ";
            parts += text;
        };
        if (status == 0) append(L"queued");
        if (status & JOB_STATUS_PAUSED) append(L"paused");
        if (status & JOB_STATUS_ERROR) append(L"error");
        if (status & JOB_STATUS_DELETING) append(L"deleting");
        if (status & JOB_STATUS_SPOOLING) append(L"spooling");
        if (status & JOB_STATUS_PRINTING) append(L"printing");
        if (status & JOB_STATUS_OFFLINE) append(L"printer offline");
        if (status & JOB_STATUS_PAPEROUT) append(L"paper out");
        if (status & JOB_STATUS_PRINTED) append(L"printed");
        if (status & JOB_STATUS_DELETED) append(L"deleted");
        if (status & JOB_STATUS_BLOCKED_DEVQ) append(L"blocked by device queue");
        if (status & JOB_STATUS_USER_INTERVENTION) append(L"user intervention required");
        if (status & JOB_STATUS_COMPLETE) append(L"complete");
        return parts;
    };

    const DWORD finishFlags = JOB_STATUS_PRINTED | JOB_STATUS_COMPLETE;
    const DWORD troubleFlags = JOB_STATUS_PAUSED | JOB_STATUS_ERROR | JOB_STATUS_OFFLINE |
                               JOB_STATUS_PAPEROUT | JOB_STATUS_BLOCKED_DEVQ |
                               JOB_STATUS_USER_INTERVENTION;

    const DWORD deadline = ::GetTickCount() + 8000;
    bool leftQueue = false;
    bool timedOutInFlight = false;
    std::wstring lastStatus;
    for (;;) {
        BYTE buffer[4096] = {};
        DWORD needed = 0;
        if (!::GetJobW(printerHandle, jobId, 1, buffer, sizeof(buffer), &needed)) {
            const DWORD error = ::GetLastError();
            if (error == ERROR_INVALID_PARAMETER || error == ERROR_NOT_FOUND ||
                error == ERROR_FILE_NOT_FOUND) {
                leftQueue = true;  // job no longer exists in the queue
                break;
            }
            lastStatus = UiText(L"status query failed", L"\u72c0\u614b\u67e5\u8a62\u5931\u6557");
            break;
        }
        const auto* job = reinterpret_cast<const JOB_INFO_1W*>(buffer);
        const DWORD status = job->Status;
        if ((status & finishFlags) != 0) {
            leftQueue = true;
            break;
        }
        lastStatus = describeStatus(status);
        if (((status & troubleFlags) != 0) &&
            ((status & (JOB_STATUS_PRINTING | JOB_STATUS_SPOOLING)) == 0)) {
            break;  // parked in a state that will not resolve by itself
        }
        if (::GetTickCount() >= deadline) {
            // Entry-level host-based printers often never report paper-out or
            // panel errors back to the spooler: the job just keeps showing
            // "printing" forever while the device waits. Distinguish that
            // from jobs parked with an explicit error flag.
            timedOutInFlight = ((status & (JOB_STATUS_PRINTING | JOB_STATUS_SPOOLING)) != 0);
            break;
        }
        ::Sleep(500);
    }

    ::ClosePrinter(printerHandle);

    if (leftQueue) {
        LogEssential(FormatString(UiText(L"Spooler job #%lu (%lu bytes) finished and left the queue for %s.",
                                L"\u5217\u5370\u5de5\u4f5c #%lu\uff08%lu \u4f4d\u5143\u7d44\uff09\u5df2\u5728 %s \u7684\u4f47\u5217\u5b8c\u6210\u4e26\u96e2\u958b\u4f47\u5217\u3002").c_str(),
                         jobId, bytes, printerName.c_str()));
        return;
    }
    if (timedOutInFlight) {
        LogEssential(FormatString(UiText(L"Spooler job #%lu (%lu bytes) for %s was still printing after 8 s with no completion. The printer accepted the job but produced no output - check the printer panel, paper, and its connection.",
                                L"\u5217\u5370\u5de5\u4f5c #%lu\uff08%lu \u4f4d\u5143\u7d44\uff09\u9001\u5f80 %s \u8d85\u904e 8 \u79d2\u4ecd\u5728\u5217\u5370\u4e2d\u672a\u5b8c\u6210\u3002\u5370\u8868\u6a5f\u5df2\u63a5\u6536\u5de5\u4f5c\u4f46\u6c92\u6709\u7522\u51fa\u7d19\u5f35\uff0c\u8acb\u6aa2\u67e5\u5370\u8868\u6a5f\u9762\u677f\u63d0\u793a\u3001\u7d19\u5f35\u8207\u9023\u7dda\u3002").c_str(),
                         jobId, bytes, printerName.c_str()));
        return;
    }
    LogEssential(FormatString(UiText(L"Spooler job #%lu (%lu bytes) for %s did not finish: %s. Check the printer queue and the printer itself.",
                            L"\u5217\u5370\u5de5\u4f5c #%lu\uff08%lu \u4f4d\u5143\u7d44\uff09\u9001\u5f80 %s \u672a\u5b8c\u6210\uff1a%s\u3002\u8acb\u6aa2\u67e5\u5370\u8868\u6a5f\u4f47\u5217\u8207\u5370\u8868\u6a5f\u672c\u8eab\u3002").c_str(),
                     jobId, bytes, printerName.c_str(), lastStatus.c_str()));
}

bool PrinterServer::PrintRendered(const std::vector<unsigned char>& data,
                                  const std::wstring& printerName,
                                  const RenderJobOptions& options,
                                  std::wstring* errorText) const {
    // A native page-description language (PCL/PJL or PostScript) cannot be
    // rasterised by the server's own renderers. With the optional GhostPDL
    // engine installed the payload is rasterised into pages here; otherwise
    // it is forwarded verbatim to the printer through the RAW path.
    std::vector<RenderPage> pages;
    if (LooksLikeNativePrintLanguage(data)) {
        if (IsPdlToolAvailable()) {
            Log(L"PCL/PostScript payload detected; rasterising with the GhostPDL engine.");
            LogVerbose(GetPdlToolStatus());
            std::wstring pdlError;
            std::vector<RenderPage> pdlPages;
            if (!RasterizePdlPages(data, 300, &pdlPages, &pdlError)) {
                Log(GetLastPdlDiagnostics());
                Log(L"GhostPDL rasterisation failed: " + pdlError +
                    L" Falling back to the RAW path.");
                std::wstring rawError;
                if (PrintRaw(data, printerName, L"raw")) {
                    return true;
                }
                if (errorText) {
                    *errorText = L"GhostPDL rasterisation failed (" + pdlError +
                                 L") and the spooler rejected the job verbatim: " + rawError;
                }
                return false;
            }
            Log(FormatString(UiText(L"PDL document rasterised into %u page(s) with GhostPDL.",
                                    L"已用 GhostPDL 將 PDL 文件渲染為 %u 頁。").c_str(),
                             static_cast<unsigned int>(pdlPages.size())));
            LogVerbose(GetLastPdlDiagnostics());
            pages = std::move(pdlPages);
        } else {
            Log(L"Payload is a native printer language (PCL/PostScript) and the GhostPDL "
                L"engine is not installed; forwarding verbatim through the RAW path.");
            std::wstring rawError;
            if (PrintRaw(data, printerName, L"raw")) {
                return true;
            }
            if (errorText) {
                *errorText = L"The job is a native printer language but the spooler "
                             L"rejected it verbatim: " + rawError;
            }
            return false;
        }
    } else {
        const RenderJobKind kind = DetectRenderJobKind(data);

        if (kind == RenderJobKind::Xps) {
            // XPS packages already have a first-class path through the Windows
            // XPS Print API, which handles them better than a raster round trip.
            std::wstring xpsError;
            if (PrintXpsDocument(data, printerName, &xpsError)) {
                Log(FormatString(L"XPS package submitted through the XPS Print API to %s.",
                                 printerName.c_str()));
                return true;
            }
            if (errorText) {
                *errorText = L"XPS submission failed and the payload cannot be rasterised: " + xpsError;
            }
            return false;
        }

        if (kind == RenderJobKind::Pdf && !IsPdfRendererAvailable()) {
            // Without PDFium the document cannot be rasterised. It is still
            // forwarded to the spooler unchanged, which works on queues whose
            // driver accepts PDF directly.
            Log(GetPdfRendererStatus());
            std::wstring rawError;
            if (PrintRaw(data, printerName, L"raw")) {
                return true;
            }
            if (errorText) {
                *errorText = L"The PDF could not be rasterised because PDFium is not available, "
                             L"and the spooler did not accept the document either: " + rawError;
            }
            return false;
        }

        std::wstring splitError;
        bool splitOk = false;
        try {
            splitOk = SplitRenderPages(data, kind, &pages, &splitError);
        } catch (const std::bad_alloc&) {
            splitError = L"The server ran out of memory while preparing the job for rendering. "
                         L"The document may be too large to rasterise.";
            splitOk = false;
        } catch (const std::exception& error) {
            splitError = L"The job could not be prepared for rendering: " + Utf8ToWide(error.what());
            splitOk = false;
        }
        if (!splitOk) {
            if (errorText) *errorText = splitError;
            return false;
        }

        if (kind == RenderJobKind::Pdf) {
            Log(FormatString(L"PDF document rasterised into %u page(s) with PDFium.",
                             static_cast<unsigned int>(pages.size())));
        }
    }

    // Label printer queues bypass the GDI path entirely: the rasterised
    // pages are encoded into the printer's own command language (ESC/POS or
    // ZPL, following the LPrint encoders) and sent verbatim. Encoding
    // failures fall through to the GDI render path below.
    {
        std::wstring labelDriverName;
        {
            std::lock_guard<std::mutex> lock(driverProfilesMutex_);
            auto it = driverProfiles_.find(printerName);
            if (it != driverProfiles_.end()) {
                labelDriverName = it->second.driverName;
            }
        }
        const LabelLanguage labelLanguage = DetectLabelLanguage(printerName, labelDriverName);
        if (labelLanguage != LabelLanguage::None) {
            const int headWidthDots = InferEscPosHeadWidthDots(printerName, labelDriverName);
            std::vector<unsigned char> labelStream;
            std::wstring encodeError;
            bool encodedAll = true;
            for (const RenderPage& page : pages) {
                std::vector<unsigned char> encoded;
                if (!EncodeLabelPage(labelLanguage, page, 8, headWidthDots, &encoded, &encodeError)) {
                    Log(FormatString(L"Label encoding skipped a page (%s); falling back to the GDI render path.",
                                     encodeError.c_str()));
                    encodedAll = false;
                    break;
                }
                labelStream.insert(labelStream.end(), encoded.begin(), encoded.end());
            }
            if (encodedAll) {
                Log(FormatString(L"Encoded %u page(s) as %s for label printer %s (%u bytes).",
                                 static_cast<unsigned int>(pages.size()),
                                 labelLanguage == LabelLanguage::Zpl ? L"ZPL" : L"ESC/POS",
                                 printerName.c_str(),
                                 static_cast<unsigned int>(labelStream.size())));
                if (PrintRaw(labelStream, printerName, L"raw")) {
                    return true;
                }
                if (errorText) {
                    *errorText = L"The label commands were generated but the spooler rejected them.";
                }
                return false;
            }
        }
    }

    RenderResult result;
    try {
        result = RenderPagesToPrinter(pages, printerName, options);
    } catch (const std::bad_alloc&) {
        result.ok = false;
        result.errorText = L"The server ran out of memory while rendering the job.";
    } catch (const std::exception& error) {
        result.ok = false;
        result.errorText = L"Rendering failed unexpectedly: " + Utf8ToWide(error.what());
    }
    if (!result.ok) {
        if (errorText) *errorText = result.errorText;
        return false;
    }

    Log(FormatString(L"Rendered %d page(s) through the printer driver to %s.",
                     result.pageCount, printerName.c_str()));
    return true;
}

void PrinterServer::RawAcceptLoop(ListenerContext* listener) {
    while (!stopRequested_) {
        sockaddr_storage clientAddr{};
        int clientLen = sizeof(clientAddr);
        SOCKET clientSocket = ::accept(listener->socketHandle, reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
        if (clientSocket == INVALID_SOCKET) {
            if (!stopRequested_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }

        // Bound both directions immediately: a stalled or vanished client
        // must release its worker thread instead of pinning it forever.
        ::setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO,
                     reinterpret_cast<const char*>(&kSocketTimeoutMs), sizeof(kSocketTimeoutMs));
        ::setsockopt(clientSocket, SOL_SOCKET, SO_SNDTIMEO,
                     reinterpret_cast<const char*>(&kSocketTimeoutMs), sizeof(kSocketTimeoutMs));

        // An allocation or thread-creation failure inside this loop would
        // otherwise escape as an unhandled exception and terminate the whole
        // server process; drop that one connection and keep listening. The
        // concurrency slot bounds how many jobs can be in flight at once.
        if (!AcquireJobSlot()) {
            ::closesocket(clientSocket);
            break;
        }
        RawClientJob* job = nullptr;
        try {
            job = new RawClientJob();
            job->clientSocket = clientSocket;
            job->clientAddress = clientAddr;
            job->printer = listener->printer;
            std::thread(&PrinterServer::HandleRawClientGuarded, this, job).detach();
        } catch (...) {
            JobLeave();  // release the slot acquired above
            delete job;
            ::closesocket(clientSocket);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

void PrinterServer::ReportSehCrash(PrinterServer* server, const wchar_t* where, unsigned int code) {
    if (server != nullptr) {
        server->Log(FormatString(L"%s handler crashed with structured exception 0x%08X. "
                                 L"The connection was dropped but the server keeps running.",
                                 where, code));
    }
}

void PrinterServer::HandleRawClientGuarded(RawClientJob* job) {
    if (job == nullptr) {
        return;
    }
    // Counts this worker as active so Stop() drains it before teardown.
    ScopedServerJob jobGuard(this);
#ifdef _MSC_VER
    HandleRawClientSehRun(job);
#else
    HandleRawClientInner(job->clientSocket, job->clientAddress, job->printer);
#endif
    delete job;
}

#ifdef _MSC_VER
void PrinterServer::HandleRawClientSehRun(RawClientJob* job) {
    // This frame must stay free of objects that require unwinding (C2712):
    // the inner call takes const references, so nothing is constructed here.
    __try {
        HandleRawClientInner(job->clientSocket, job->clientAddress, job->printer);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // No closesocket here: the inner handler owns the socket via RAII on
        // normal paths, and after a crash the handle value may already have
        // been recycled - closing it could kill an unrelated connection.
        // One leaked socket in a crash path is the cheaper failure mode.
        ReportSehCrash(this, L"Print connection", ::GetExceptionCode());
    }
}
#endif

void PrinterServer::HandleRawClientInner(SOCKET clientSocket, const sockaddr_storage& clientAddress,
                                         const PrinterConfigEntry& printer) {
    // This runs on a detached thread: an unhandled exception here would call
    // std::terminate and take the whole server down. Everything is guarded.
    try {
    // Single owner for the socket: exactly one close on every exit path.
    ScopedSocketClose socketGuard(clientSocket);
    char addressBuffer[64] = {};
    if (clientAddress.ss_family == AF_INET6) {
        const sockaddr_in6* v6 = reinterpret_cast<const sockaddr_in6*>(&clientAddress);
        ::InetNtopA(AF_INET6, &v6->sin6_addr, addressBuffer, sizeof(addressBuffer));
    } else {
        const sockaddr_in* v4 = reinterpret_cast<const sockaddr_in*>(&clientAddress);
        ::InetNtopA(AF_INET, &v4->sin_addr, addressBuffer, sizeof(addressBuffer));
    }
    const std::wstring clientLabel = Utf8ToWide(addressBuffer);
    LogEssential(FormatString(UiText(L"Client connected: %s -> %s:%d",
                            L"\u7528\u6236\u7aef\u5df2\u9023\u7dda\uff1a%s -> %s:%d").c_str(),
                     clientLabel.c_str(),
                     printer.printerName.c_str(),
                     printer.port));

    // Bound every connection: a stalled client must not hold a thread
    // forever, and an unbounded payload must not exhaust memory. The accept
    // loop already installed the timeouts; this is kept as belt-and-braces
    // for any path that reaches the handler without them.
    ::setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO,
                 reinterpret_cast<const char*>(&kSocketTimeoutMs), sizeof(kSocketTimeoutMs));

    constexpr std::size_t kMaxJobBytes = 256ULL * 1024ULL * 1024ULL;  // 256 MiB
    std::vector<unsigned char> data;
    data.reserve(65536);
    unsigned char buffer[8192] = {};
    bool receiveTimedOut = false;
    while (true) {
        const int received = ::recv(clientSocket, reinterpret_cast<char*>(buffer), sizeof(buffer), 0);
        if (received > 0) {
            if (data.size() + static_cast<std::size_t>(received) > kMaxJobBytes) {
                Log(FormatString(L"Job from %s exceeded the %u MiB limit and was discarded.",
                                 clientLabel.c_str(), 256u));
                data.clear();
                break;
            }
            data.insert(data.end(), buffer, buffer + received);
            continue;
        }
        if (received == 0) {
            break;  // clean close: the RAW 9100 job end marker
        }
        if (::WSAGetLastError() == WSAETIMEDOUT) {
            // A stalled client must NOT hand a truncated payload to the
            // printer: half a job prints as garbage pages with no warning.
            receiveTimedOut = true;
        }
        break;  // connection reset / other error: treat like a close
    }

    ::closesocket(clientSocket);
    socketGuard.release();  // explicit close above; the guard must not close again

    if (receiveTimedOut) {
        Log(FormatString(UiText(L"Receive timeout after %u bytes from %s; the job was discarded.",
                                L"\u63a5\u6536\u8d85\u6642\uff08\u5df2\u6536 %u \u4f4d\u5143\u7d44\uff0c\u4f86\u81ea %s\uff09\uff0c\u4efb\u52d9\u5df2\u68c4\u7528\u3002").c_str(),
                         static_cast<unsigned int>(data.size()), clientLabel.c_str()));
        return;
    }

    if (data.empty()) {
        // Typical source: the client installer's reachability probe or the
        // port monitor's status check — connect, then close without sending
        // any print data. Perfectly normal, so say so instead of sounding
        // like an error.
        Log(FormatString(UiText(L"Idle connection from %s closed without print data (port probe or status check - normal).",
                                L"\u4f86\u81ea %s \u7684\u9023\u7dda\u672a\u50b3\u9001\u5217\u5370\u8cc7\u6599\u5373\u95dc\u9589\uff08\u9023\u63a5\u57e0\u5075\u6e2c\u6216\u72c0\u614b\u6aa2\u67e5\uff0c\u5c6c\u6b63\u5e38\u73fe\u8c61\uff09\u3002").c_str(),
                         clientLabel.c_str()));
        return;
    }

    if (IsPjlStatusProbe(data)) {
        // Client printer-management software probing printer status via the
        // RAW port. Not a print job: do not queue it (a queued probe stays
        // "printing" forever and trips the 8-second no-output warning).
        Log(FormatString(UiText(L"PJL status probe from %s (%u bytes) ignored - not a print job.",
                                L"\u5df2\u5ffd\u7565\u4f86\u81ea %s \u7684 PJL \u72c0\u614b\u67e5\u8a62\uff08%u \u4f4d\u5143\u7d44\uff09\uff0c\u975e\u5217\u5370\u5de5\u4f5c\u3002").c_str(),
                         clientLabel.c_str(),
                         static_cast<unsigned int>(data.size())));
        return;
    }

    // Global memory budget: when too many payloads are already resident,
    // drop this job instead of pushing the server past the cap. The count
    // is released when this handler's byte guard goes out of scope.
    if (inFlightJobBytes_.load(std::memory_order_relaxed) +
            static_cast<long long>(data.size()) > kMaxInFlightJobBytes) {
        Log(FormatString(L"Job from %s rejected: %u MiB of job payload is already in flight.",
                         clientLabel.c_str(),
                         static_cast<unsigned int>(kMaxInFlightJobBytes / (1024ULL * 1024ULL))));
        return;
    }
    ScopedJobBytes jobBytesGuard(this, data.size());

    // Keep a copy of every received job for offline diagnosis (page-break
    // interpretation, raster quality, language detection). Render issues have
    // repeatedly required the exact payload to reproduce, so it is archived
    // before anything else can touch it. Files larger than 16 MiB are
    // truncated to the first 16 MiB, which is enough for stream analysis.
    {
        wchar_t tempRoot[MAX_PATH] = {};
        if (::GetEnvironmentVariableW(L"TEMP", tempRoot, MAX_PATH) > 0) {
            const std::wstring archiveDir =
                std::wstring(tempRoot) + L"\\PrtEasyServer_jobs";
            ::CreateDirectoryW(archiveDir.c_str(), nullptr);
            SYSTEMTIME st{};
            ::GetLocalTime(&st);
            std::wstring safeName = printer.printerName;
            for (wchar_t& ch : safeName) {
                if (ch == L'\\' || ch == L'/' || ch == L':' || ch == L'*' ||
                    ch == L'?' || ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
                    ch = L'_';
                }
            }
            std::wstring archivePath = archiveDir + L"\\job_" +
                FormatString(L"%04u%02u%02u_%02u%02u%02u_%03u_%s_%u.prn",
                             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                             gJobArchiveSequence.fetch_add(1) % 1000u,
                             safeName.c_str(), printer.port);
            const std::size_t kMaxDumpBytes = 16ULL * 1024ULL * 1024ULL;
            const std::size_t dumpBytes = std::min(data.size(), kMaxDumpBytes);
            HANDLE archive = ::CreateFileW(archivePath.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (archive != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                ::WriteFile(archive, data.data(), static_cast<DWORD>(dumpBytes), &written, nullptr);
                ::CloseHandle(archive);
                LogVerbose(FormatString(L"Received job archived for diagnosis: %s (%u of %u bytes).",
                                        archivePath.c_str(), static_cast<unsigned>(dumpBytes),
                                        static_cast<unsigned>(data.size())));
                // Keep the archive directory bounded; oldest files go first.
                CleanupJobArchiveQuota();
            }
        }
    }

    const bool autoMode = (ToLowerCopy(printer.mode) == L"auto");
    const std::wstring effectiveMode = autoMode ? ResolveEffectiveMode(printer.printerName, data) : printer.mode;

    const std::wstring modeLabel = autoMode ? (L"AUTO->" + effectiveMode)
                                            : (ToLowerCopy(printer.mode) == L"xps" ? L"XPS" : L"RAW");
    LogEssential(FormatString(L"Received %u bytes (%S) for printer %s in %s mode.",
                              static_cast<unsigned int>(data.size()),
                              DetectRawDataDescription(data).c_str(),
                              printer.printerName.c_str(),
                              modeLabel.c_str()));

    if (autoMode) {
        LogVerbose(FormatString(L"AUTO selected %s mode for %s (%S).",
                                effectiveMode.c_str(),
                                printer.printerName.c_str(),
                                DetectRawDataDescription(data).c_str()));
    }

    PrintRaw(data, printer.printerName, effectiveMode);
    } catch (const std::exception& error) {
        Log(std::wstring(L"Print connection handler aborted: ") + Utf8ToWide(error.what()));
    } catch (...) {
        Log(L"Print connection handler aborted by an unknown exception.");
    }
}

void PrinterServer::SendHttpResponse(SOCKET clientSocket,
                                     int statusCode,
                                     const std::string& statusText,
                                     const std::string& contentType,
                                     const std::string& body,
                                     const std::vector<std::pair<std::string, std::string>>& extraHeaders) const {
    std::ostringstream headers;
    headers << "HTTP/1.1 " << statusCode << ' ' << statusText << "\r\n";
    headers << BuildHttpHeaderLine("Content-Type", contentType);
    headers << BuildHttpHeaderLine("Content-Length", std::to_string(body.size()));
    headers << BuildHttpHeaderLine("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
    headers << BuildHttpHeaderLine("Pragma", "no-cache");
    headers << BuildHttpHeaderLine("Expires", "0");
    for (const auto& header : extraHeaders) {
        headers << BuildHttpHeaderLine(header.first, header.second);
    }
    headers << "\r\n";
    const std::string headerText = headers.str();
    SendAll(clientSocket, headerText.data(), headerText.size());
    SendAll(clientSocket, body.data(), body.size());
}

void PrinterServer::SendHttpFile(SOCKET clientSocket,
                                 const std::wstring& path,
                                 const std::string& contentType,
                                 const std::string& downloadName) const {
    std::ifstream input(path, std::ios::binary);
    if (!input.is_open()) {
        SendHttpResponse(clientSocket, 404, "Not Found", "text/plain; charset=utf-8", "Not found");
        return;
    }

    std::string data((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    std::vector<std::pair<std::string, std::string>> headers;
    headers.push_back({"Content-Disposition", "attachment; filename=\"" + MakeAsciiDownloadName(Utf8ToWide(downloadName)) +
                                              "\"; filename*=UTF-8''" + UrlEncode(downloadName)});
    SendHttpResponse(clientSocket, 200, "OK", contentType, data, headers);
}

void PrinterServer::HttpAcceptLoop(SOCKET listenSocket) {
    while (!stopRequested_ && listenSocket != INVALID_SOCKET) {
        sockaddr_storage clientAddr{};
        int clientLen = sizeof(clientAddr);
        SOCKET clientSocket = ::accept(listenSocket, reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
        if (clientSocket == INVALID_SOCKET) {
            if (!stopRequested_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            continue;
        }
        // Bound both directions (see RawAcceptLoop): HTTP request bodies and
        // driver-archive downloads must not hold a thread forever.
        ::setsockopt(clientSocket, SOL_SOCKET, SO_RCVTIMEO,
                     reinterpret_cast<const char*>(&kSocketTimeoutMs), sizeof(kSocketTimeoutMs));
        ::setsockopt(clientSocket, SOL_SOCKET, SO_SNDTIMEO,
                     reinterpret_cast<const char*>(&kSocketTimeoutMs), sizeof(kSocketTimeoutMs));
        bool slotAcquired = false;
        try {
            if (!AcquireJobSlot()) {
                ::closesocket(clientSocket);
                break;
            }
            slotAcquired = true;
            std::thread(&PrinterServer::HandleHttpClientGuarded, this, clientSocket).detach();
        } catch (...) {
            if (slotAcquired) {
                JobLeave();  // release the slot acquired above
            }
            ::closesocket(clientSocket);
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

void PrinterServer::HandleHttpClientGuarded(SOCKET clientSocket) {
    // Counts this worker as active so Stop() drains it before teardown.
    // The SEH frame lives in HandleHttpClientSehRun: a __try in this function
    // would trip C2712 because ScopedServerJob needs unwinding.
    ScopedServerJob jobGuard(this);
    HandleHttpClientSehRun(clientSocket);
}

#ifdef _MSC_VER
void PrinterServer::HandleHttpClientSehRun(SOCKET clientSocket) {
    __try {
        HandleHttpClientInner(clientSocket);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // No closesocket here (see HandleRawClientSehRun): the inner handler
        // owns the socket via RAII, and closing a possibly recycled handle
        // after a crash is worse than leaking one.
        ReportSehCrash(this, L"HTTP request", ::GetExceptionCode());
    }
}
#else
void PrinterServer::HandleHttpClientSehRun(SOCKET clientSocket) {
    HandleHttpClientInner(clientSocket);
}
#endif

void PrinterServer::HandleHttpClient(SOCKET clientSocket) {
    HandleHttpClientGuarded(clientSocket);
}

void PrinterServer::HandleHttpClientInner(SOCKET clientSocket) {
    // Detached thread: swallow any exception so a single bad request can
    // never terminate the whole server.
    try {
    // Single owner for the socket: exactly one close on every exit path.
    // Try-block locals are destroyed before the catch handlers run, so the
    // catch blocks below no longer close the socket themselves.
    ScopedSocketClose socketGuard(clientSocket);
    HttpRequestData requestData = ReadHttpRequestData(clientSocket);
    if (requestData.head.empty()) {
        return;
    }

    const std::string& method = requestData.method;
    // Route matching uses the bare path only: strip any query string.
    // Parameter extraction reads the full URL from requestData.path when
    // needed (GetQueryParam), so the query stays available there. Without
    // this, "POST /api/scan?device=..." never matches "path == /api/scan"
    // and falls into the method-not-allowed fallback.
    std::string path = requestData.path;
    const std::size_t queryMark = path.find('?');
    if (queryMark != std::string::npos) {
        path.resize(queryMark);
    }

    // "/api/printers" also starts with "/api/print", so it has to be
    // recognised first; otherwise the prefix match below swallows the
    // printer-list request and answers 405.
    const bool isPrintersPath = (path == "/api/printers" || path.rfind("/api/printers?", 0) == 0 ||
                                 path.rfind("/api/printers/", 0) == 0);

    // The print API accepts a document body and renders it through the
    // printer driver, so the client needs no driver of its own.
    if (!isPrintersPath && path.rfind("/api/print", 0) == 0) {
        if (method != "POST") {
            SendHttpResponse(clientSocket, 405, "Method Not Allowed", "text/plain; charset=utf-8",
                             "Only POST is supported by /api/print");
            return;
        }
        if (requestData.chunked) {
            SendHttpResponse(clientSocket, 411, "Length Required", "text/plain; charset=utf-8",
                             "Chunked request bodies are not supported. Send Content-Length.");
            return;
        }

        // P2-1: the print API makes the server parse arbitrary documents with
        // PDFium/GDI+/GhostPDL, which is the program's real remote attack
        // surface. Gate it with a shared token (when configured) and a
        // same-origin check so a malicious web page cannot relay documents
        // into the LAN through an internal user's browser (CSRF).
        std::wstring expectedToken;
        {
            std::lock_guard<std::mutex> lock(configMutex_);
            expectedToken = config_.printApiToken;
        }
        if (!expectedToken.empty()) {
            const std::string providedToken = GetHttpHeader(requestData.head, "X-Print-Token");
            if (providedToken != WideToUtf8(expectedToken)) {
                Log(L"Print API request rejected: missing or wrong X-Print-Token.");
                SendHttpResponse(clientSocket, 401, "Unauthorized", "text/plain; charset=utf-8",
                                 "A valid X-Print-Token header is required.");
                return;
            }
        }
        {
            const std::string origin = GetHttpHeader(requestData.head, "Origin");
            if (!origin.empty()) {
                const std::string originAuthority = origin.find("://") == std::string::npos
                                                        ? origin
                                                        : origin.substr(origin.find("://") + 3);
                const std::string host = GetHttpHeader(requestData.head, "Host");
                if (ToLowerAsciiCopy(originAuthority) != ToLowerAsciiCopy(host)) {
                    Log(FormatString(L"Print API request rejected: cross-origin request from %S.",
                                     origin.c_str()));
                    SendHttpResponse(clientSocket, 403, "Forbidden", "text/plain; charset=utf-8",
                                     "Cross-origin print requests are not allowed.");
                    return;
                }
            }
        }

        std::vector<std::wstring> printerNames;
        for (const PrinterConfigEntry& printer : GetActivePrinters()) {
            printerNames.push_back(printer.printerName);
        }

        HttpPrintRequest printRequest;
        std::wstring errorText;
        // Global memory budget (see HandleRawClientInner).
        if (inFlightJobBytes_.load(std::memory_order_relaxed) +
                static_cast<long long>(requestData.body.size()) > kMaxInFlightJobBytes) {
            SendHttpResponse(clientSocket, 503, "Service Unavailable", "text/plain; charset=utf-8",
                             "The server is busy with other print jobs; retry later.");
            return;
        }
        ScopedJobBytes httpBytesGuard(this, requestData.body.size());
        if (!ParseHttpPrintRequest(method, path, requestData.body, printerNames, &printRequest, &errorText)) {
            SendHttpResponse(clientSocket, 400, "Bad Request", "text/plain; charset=utf-8",
                             WideToUtf8(errorText));
            return;
        }
        // The parsed vector now owns the payload; release the duplicate
        // string copy so peak memory is one body instead of two.
        std::string().swap(requestData.body);

        RenderJobOptions options;
        options.copies = printRequest.copies;
        options.paperSize = printRequest.paperSize;
        options.orientation = printRequest.orientation;
        options.fitToPage = printRequest.fitToPage;
        options.scalePercent = printRequest.scalePercent;
        options.monochrome = printRequest.monochrome;
        options.fontSizePoints = printRequest.fontSizePoints;
        options.fontFace = printRequest.fontFace;

        std::wstring renderError;
        if (!PrintRendered(printRequest.body, printRequest.printerName, options, &renderError)) {
            Log(FormatString(L"HTTP print job failed for %s: %s",
                             printRequest.printerName.c_str(), renderError.c_str()));
            SendHttpResponse(clientSocket, 500, "Internal Server Error", "text/plain; charset=utf-8",
                             WideToUtf8(renderError));
            return;
        }

        Log(FormatString(L"HTTP print job completed for %s (%u bytes).",
                         printRequest.printerName.c_str(),
                         static_cast<unsigned int>(printRequest.body.size())));
        SendHttpResponse(clientSocket, 200, "OK", "text/plain; charset=utf-8", "OK");
        return;
    }

    if (path == "/api/printers") {
        std::vector<std::wstring> printerNames;
        for (const PrinterConfigEntry& printer : GetActivePrinters()) {
            printerNames.push_back(printer.printerName);
        }
        SendHttpResponse(clientSocket, 200, "OK", "application/json; charset=utf-8",
                         BuildPrintersJson(printerNames));
        return;
    }

    // --- Scan endpoints ---------------------------------------------------
    // List local WIA scanners (GET) and run a scan (POST). Both share the
    // print API token when one is configured, so a stray LAN client cannot
    // drive the scanner.
    if (path == "/api/scanners") {
        if (method != "GET") {
            SendHttpResponse(clientSocket, 405, "Method Not Allowed", "text/plain; charset=utf-8",
                             "Only GET is supported by /api/scanners");
            return;
        }
        std::wstring scanError;
        const std::vector<ScannerDevice> scanners = EnumerateScanners(&scanError);
        Log(FormatString(UiText(L"Scanner enumeration: %d device(s) found%s%s",
                                L"掃描器枚舉：找到 %d 台設備%s%s").c_str(),
                         static_cast<int>(scanners.size()),
                         scanError.empty() ? L"" : L", error: ",
                         scanError.empty() ? L"" : scanError.c_str()));
        std::ostringstream json;
        json << "{\"scanners\":[";
        for (std::size_t i = 0; i < scanners.size(); ++i) {
            if (i) json << ",";
            json << "{\"id\":\"" << WideToUtf8(JsonEscape(scanners[i].id)) << "\","
                 << "\"name\":\"" << WideToUtf8(JsonEscape(scanners[i].name)) << "\"}";
        }
        json << "]}";
        SendHttpResponse(clientSocket, 200, "OK", "application/json; charset=utf-8", json.str());
        return;
    }

    if (path == "/api/scan") {
        if (method != "POST") {
            SendHttpResponse(clientSocket, 405, "Method Not Allowed", "text/plain; charset=utf-8",
                             "Only POST is supported by /api/scan");
            return;
        }
        // Same token gate as the print API.
        std::wstring expectedToken;
        {
            std::lock_guard<std::mutex> lock(configMutex_);
            expectedToken = config_.printApiToken;
        }
        if (!expectedToken.empty()) {
            const std::string providedToken = GetHttpHeader(requestData.head, "X-Print-Token");
            if (providedToken != WideToUtf8(expectedToken)) {
                SendHttpResponse(clientSocket, 401, "Unauthorized", "text/plain; charset=utf-8",
                                 "A valid X-Print-Token header is required.");
                return;
            }
        }

        ScanOptions options;
        options.deviceId = Utf8ToWide(GetQueryParam(requestData.path, "device"));
        const std::string dpiParam = GetQueryParam(requestData.path, "dpi");
        const std::string colorParam = GetQueryParam(requestData.path, "color");
        const std::string duplexParam = GetQueryParam(requestData.path, "duplex");
        options.dpi = dpiParam.empty() ? 300 : std::atoi(dpiParam.c_str());
        if (options.dpi < 75) options.dpi = 75;
        if (options.dpi > 1200) options.dpi = 1200;
        options.colorMode = colorParam.empty() ? 0 : std::atoi(colorParam.c_str());
        if (options.colorMode < 0 || options.colorMode > 2) options.colorMode = 0;
        options.duplex = (duplexParam == "1" || duplexParam == "true");

        if (options.deviceId.empty()) {
            SendHttpResponse(clientSocket, 400, "Bad Request", "text/plain; charset=utf-8",
                             "Missing 'device' parameter.");
            return;
        }

        std::vector<ScannedPage> pages;
        std::wstring scanError;
        if (!PerformScan(options, &pages, &scanError)) {
            SendHttpResponse(clientSocket, 500, "Internal Server Error", "text/plain; charset=utf-8",
                             WideToUtf8(scanError.empty() ? L"Scan failed." : scanError));
            return;
        }
        if (pages.empty()) {
            SendHttpResponse(clientSocket, 500, "Internal Server Error", "text/plain; charset=utf-8",
                             "Scan produced no pages.");
            return;
        }

        // Single page -> JPEG; multiple pages -> merged PDF.
        const bool wantPdf = (GetQueryParam(requestData.path, "format") == "pdf") || pages.size() > 1;
        std::vector<unsigned char> responseBytes;
        std::string contentType;
        std::string downloadName;
        if (!wantPdf) {
            responseBytes = pages[0].jpeg;
            contentType = "image/jpeg";
            downloadName = "scan.jpg";
        } else {
            std::vector<std::vector<unsigned char>> jpegs;
            jpegs.reserve(pages.size());
            for (const ScannedPage& page : pages) {
                jpegs.push_back(page.jpeg);
            }
            responseBytes = BuildPdfFromJpegs(jpegs);
            contentType = "application/pdf";
            downloadName = "scan.pdf";
        }

        std::vector<std::pair<std::string, std::string>> headers;
        headers.push_back({"Content-Disposition",
                           "attachment; filename=\"" + MakeAsciiDownloadName(Utf8ToWide(downloadName)) +
                           "\"; filename*=UTF-8''" + UrlEncode(downloadName)});
        SendHttpResponse(clientSocket, 200, "OK", contentType,
                         std::string(responseBytes.begin(), responseBytes.end()), headers);
        return;
    }

    // --- Auto-update endpoints --------------------------------------------
    // GitHub-Releases based. The check is a plain GET; the apply endpoint
    // downloads the new EXE, arms the replacement helper and exits the
    // process shortly after the response has been sent (the helper restarts
    // the app automatically). LAN-trust model matches the driver download
    // endpoints, so no extra token here.
    if (path == "/api/update/check") {
        if (method != "GET") {
            SendHttpResponse(clientSocket, 405, "Method Not Allowed", "text/plain; charset=utf-8",
                             "Only GET is supported by /api/update/check");
            return;
        }
        UpdateCheckResult result;
        result.ok = CheckForUpdate(&result.info, &result.errorText);
        LogEssential(FormatString(
            UiText(L"Update check via web: current %s, latest %s%s%s",
                   L"網頁更新檢查：目前 %s，最新 %s%s%s").c_str(),
            result.info.currentVersion.c_str(), result.info.latestVersion.c_str(),
            result.ok ? L"" : L", error: ",
            result.ok ? L"" : result.errorText.c_str()));
        std::ostringstream json;
        json << "{\"ok\":" << (result.ok ? "true" : "false")
             << ",\"current\":\"" << WideToUtf8(JsonEscape(result.info.currentVersion)) << "\""
             << ",\"latest\":\"" << WideToUtf8(JsonEscape(result.info.latestVersion)) << "\""
             << ",\"updateAvailable\":" << (result.ok && result.info.updateAvailable ? "true" : "false");
        if (!result.ok) {
            json << ",\"error\":\"" << WideToUtf8(JsonEscape(result.errorText)) << "\"";
        }
        json << "}";
        SendHttpResponse(clientSocket, 200, "OK", "application/json; charset=utf-8", json.str());
        return;
    }

    if (path == "/api/update/apply") {
        if (method != "POST") {
            SendHttpResponse(clientSocket, 405, "Method Not Allowed", "text/plain; charset=utf-8",
                             "Only POST is supported by /api/update/apply");
            return;
        }
        std::wstring updateError;
        if (!PerformWebUpdate(&updateError)) {
            LogEssential(FormatString(
                UiText(L"Web-triggered update failed: %s",
                       L"網頁觸發更新失敗：%s").c_str(),
                updateError.c_str()));
            SendHttpResponse(clientSocket, 500, "Internal Server Error", "text/plain; charset=utf-8",
                             WideToUtf8(updateError.empty() ? std::wstring(L"Update failed.") : updateError));
            return;
        }
        LogEssential(UiText(L"Web-triggered update installed; exiting now so the updater can swap the EXE and restart.",
                            L"網頁觸發更新已就緒；程序即將退出，由更新器替換 EXE 並自動重啟。"));
        SendHttpResponse(clientSocket, 200, "OK", "application/json; charset=utf-8",
                         "{\"ok\":true,\"restarting\":true}");
        // Leave the process after the response has gone out; the PowerShell
        // helper waits for this exact PID, then swaps and restarts the EXE.
        std::thread([]() {
            ::Sleep(1200);
            ::ExitProcess(0);
        }).detach();
        return;
    }

    if (method != "GET") {
        SendHttpResponse(clientSocket, 405, "Method Not Allowed", "text/plain; charset=utf-8", "Only GET is supported");
        return;
    }

    const std::vector<WebPrinterEntry> entries = BuildWebEntries();

    if (path == "/" || path == "/index.html") {
        const std::string body = RenderWebPage();
        SendHttpResponse(clientSocket, 200, "OK", "text/html; charset=utf-8", body);
        return;
    }

    if (path == "/scan" || path == "/scan/") {
        const std::string body = RenderScanPage();
        SendHttpResponse(clientSocket, 200, "OK", "text/html; charset=utf-8", body);
        return;
    }

    if (path == "/update" || path == "/update/") {
        const std::string body = RenderUpdatePage();
        SendHttpResponse(clientSocket, 200, "OK", "text/html; charset=utf-8", body);
        return;
    }

    // Batch endpoints: /download/batch/<ids>.bat and /driver/batch/<ids>.zip
    // where <ids> is a comma-separated list of printer indices, e.g. "0,2,4".
    // Must be matched BEFORE the plain /download/ and /driver/ prefixes:
    // their atoi() would read "batch/0,2" as printer 0.
    const auto parseBatchSelection = [&entries](const std::string& token,
                                                std::vector<WebPrinterEntry>* selected) {
        std::vector<int> indices;
        std::string current;
        const auto flush = [&]() {
            if (!current.empty()) {
                indices.push_back(std::atoi(current.c_str()));
                current.clear();
            }
        };
        for (const char ch : token) {
            if (ch == ',') {
                flush();
            } else {
                current.push_back(ch);
            }
        }
        flush();
        std::vector<int> seen;
        for (int index : indices) {
            if (std::find(seen.begin(), seen.end(), index) != seen.end()) {
                continue;
            }
            seen.push_back(index);
            for (const WebPrinterEntry& entry : entries) {
                if (entry.index == index) {
                    selected->push_back(entry);
                    break;
                }
            }
        }
        std::sort(selected->begin(), selected->end(),
                  [](const WebPrinterEntry& a, const WebPrinterEntry& b) { return a.index < b.index; });
    };

    if (path.rfind("/download/batch/", 0) == 0 && path.size() > 21) {
        std::string token = path.substr(16);
        if (token.size() > 4 && token.compare(token.size() - 4, 4, ".bat") == 0) {
            token.resize(token.size() - 4);
            std::vector<WebPrinterEntry> selected;
            parseBatchSelection(token, &selected);
            if (!selected.empty()) {
                const std::wstring batchName = L"PrtEasyServer-Batch-Setup.bat";
                const std::string body = WideToUtf8(BuildBatchInstallerBatchContent(selected));
                std::vector<std::pair<std::string, std::string>> headers;
                headers.push_back({"Content-Disposition", "attachment; filename=\"PrtEasyServer-Batch-Setup.bat\""});
                SendHttpResponse(clientSocket, 200, "OK", "application/octet-stream", body, headers);
                return;
            }
        }
    }

    if (path.rfind("/driver/batch/", 0) == 0 && path.size() > 18) {
        std::string token = path.substr(14);
        if (token.size() > 4 && token.compare(token.size() - 4, 4, ".zip") == 0) {
            token.resize(token.size() - 4);
            std::vector<WebPrinterEntry> selected;
            parseBatchSelection(token, &selected);
            if (!selected.empty()) {
                // One-off merged archive: unique temp name inside the packages
                // folder, streamed out and deleted right after the transfer.
                const std::wstring zipPath = JoinPath(
                    GetDriverArchiveDirectory(),
                    L"batch_" + std::to_wstring(::GetCurrentProcessId()) + L"_" +
                        std::to_wstring(::GetTickCount()) + L".zip");
                std::wstring errorText;
                const bool built = BuildBatchDriverArchive(selected, zipPath, &errorText);
                if (built && FileExists(zipPath)) {
                    SendHttpFile(clientSocket, zipPath, "application/zip", "PrtEasyServer-Batch.zip");
                } else {
                    SendHttpResponse(clientSocket, 404, "Not Found", "text/plain; charset=utf-8",
                                     WideToUtf8(errorText.empty() ? L"Driver package unavailable." : errorText));
                }
                DeleteFileW(zipPath.c_str());
                return;
            }
        }
    }

    if (path.rfind("/download/", 0) == 0 && path.size() > 14) {
        const std::string token = path.substr(10);
        const std::size_t dot = token.find('.');
        const int index = std::atoi((dot == std::string::npos ? token : token.substr(0, dot)).c_str());
        for (const WebPrinterEntry& entry : entries) {
            if (entry.index == index) {
                const std::wstring batchName = SanitizeFileName(entry.printerName) + L"_" + std::to_wstring(entry.port) + L".bat";
                const std::string body = WideToUtf8(BuildInstallerBatchContent(entry));
                std::vector<std::pair<std::string, std::string>> headers;
                headers.push_back({"Content-Disposition", "attachment; filename=\"" + MakeAsciiDownloadName(batchName) +
                                                      "\"; filename*=UTF-8''" + UrlEncode(WideToUtf8(batchName))});
                SendHttpResponse(clientSocket, 200, "OK", "application/octet-stream", body, headers);
                return;
            }
        }
    }

    if (path.rfind("/driver/", 0) == 0 && path.size() > 11) {
        const std::string token = path.substr(8);
        const std::size_t dot = token.find('.');
        const int index = std::atoi((dot == std::string::npos ? token : token.substr(0, dot)).c_str());
        for (const WebPrinterEntry& entry : entries) {
            if (entry.index == index) {
                std::wstring archivePath;
                std::wstring errorText;
                if (EnsureDriverArchive(entry, &archivePath, &errorText) && FileExists(archivePath)) {
                    SendHttpFile(clientSocket, archivePath, "application/zip", WideToUtf8(entry.driverArchiveName));
                } else {
                    SendHttpResponse(clientSocket, 404, "Not Found", "text/plain; charset=utf-8", WideToUtf8(errorText.empty() ? L"Driver package unavailable." : errorText));
                }
                return;
            }
        }
    }

    SendHttpResponse(clientSocket, 404, "Not Found", "text/plain; charset=utf-8", "Not found");
    } catch (const std::exception& error) {
        Log(std::wstring(L"HTTP request handler aborted: ") + Utf8ToWide(error.what()));
    } catch (...) {
        Log(L"HTTP request handler aborted by an unknown exception.");
    }
}

bool PrinterServer::QueryDriverManifest(const WebPrinterEntry& entry, DriverManifestInfo* info, std::wstring* errorText) const {
    if (info == nullptr) {
        return false;
    }

    HANDLE printerHandle = nullptr;
    if (!::OpenPrinterW(const_cast<LPWSTR>(entry.printerName.c_str()), &printerHandle, nullptr)) {
        if (errorText) {
            *errorText = L"OpenPrinter failed while reading driver details.";
        }
        return false;
    }

    DWORD needed = 0;
    ::GetPrinterDriverW(printerHandle, nullptr, 6, nullptr, 0, &needed);
    if (needed == 0) {
        ::ClosePrinter(printerHandle);
        if (errorText) {
            *errorText = L"GetPrinterDriver could not report the required buffer size.";
        }
        return false;
    }

    std::vector<unsigned char> buffer(needed);
    if (!::GetPrinterDriverW(printerHandle, nullptr, 6, buffer.data(), needed, &needed)) {
        ::ClosePrinter(printerHandle);
        if (errorText) {
            *errorText = L"GetPrinterDriver failed.";
        }
        return false;
    }

    DRIVER_INFO_6W* driver = reinterpret_cast<DRIVER_INFO_6W*>(buffer.data());
    DriverManifestInfo manifest;
    manifest.driverName = driver->pName ? driver->pName : entry.driverName;
    manifest.archiveName = entry.driverArchiveName;
    manifest.infPath = GetDriverInfPathFromRegistry(manifest.driverName, driver->pEnvironment ? driver->pEnvironment : L"Windows x64");

    if (manifest.infPath.empty()) {
        ::ClosePrinter(printerHandle);
        if (errorText) {
            *errorText = L"INF path for the printer driver was not found in the registry.";
        }
        return false;
    }

    manifest.sourceFolder = manifest.infPath.substr(0, manifest.infPath.find_last_of(L"\\/"));

    std::vector<std::wstring> files;
    auto addFile = [&files](const std::wstring& path) {
        const std::wstring trimmed = Trim(path);
        if (trimmed.empty() || !FileExists(trimmed)) {
            return;
        }
        if (std::find(files.begin(), files.end(), trimmed) == files.end()) {
            files.push_back(trimmed);
        }
    };

    addFile(manifest.infPath);
    addFile(driver->pDriverPath ? driver->pDriverPath : L"");
    addFile(driver->pDataFile ? driver->pDataFile : L"");
    addFile(driver->pConfigFile ? driver->pConfigFile : L"");
    addFile(driver->pHelpFile ? driver->pHelpFile : L"");
    for (const std::wstring& dependent : SplitMultiSz(driver->pDependentFiles)) {
        addFile(dependent);
    }

    ::ClosePrinter(printerHandle);

    if (files.empty()) {
        if (errorText) {
            *errorText = L"No driver files were collected for packaging.";
        }
        return false;
    }

    manifest.files = files;

    if (!IsDriverStoreDirectory(manifest.sourceFolder)) {
        const std::vector<std::wstring> fileHints = BuildFileHintsFromPaths(manifest.files);
        std::wstring driverStoreFolder;
        std::wstring driverStoreInfPath;
        if (FindBestDriverStorePackage(manifest.driverName, fileHints, &driverStoreFolder, &driverStoreInfPath)) {
            manifest.sourceFolder = driverStoreFolder;
            manifest.infPath = driverStoreInfPath;
        }
    }

    *info = manifest;
    return true;
}

// Generated driver packages (zip + .devmode/.forms/.driverdata/.helper
// sidecars) live in a dedicated "packages" subfolder so the server directory
// stays tidy even with many printers. The directory is created on demand.
std::wstring PrinterServer::GetDriverArchiveDirectory() const {
    const std::wstring dir = JoinPath(GetModuleDirectory(), L"packages");
    ::CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

std::wstring PrinterServer::GetDriverArchivePath(const std::wstring& driverName) const {
    return JoinPath(GetDriverArchiveDirectory(), SanitizeFileName(driverName) + L".zip");
}

// Exports the queue's current printing-preferences DEVMODE (including the
// vendor's private dmDriverExtra area: label size, thermal transfer mode,
// speed, darkness...). Clients apply it after queue creation so the driver
// preferences dialog shows the server's configuration instead of factory
// defaults. Returns an empty vector if the queue has no usable DEVMODE.
std::vector<unsigned char> ExportQueueDevmode(const std::wstring& printerName) {
    std::vector<unsigned char> blob;
    if (printerName.empty()) {
        return blob;
    }
    PRINTER_DEFAULTSW defaults = {};
    defaults.DesiredAccess = PRINTER_ACCESS_USE;
    HANDLE printerHandle = nullptr;
    if (!::OpenPrinterW(const_cast<LPWSTR>(printerName.c_str()), &printerHandle, &defaults)) {
        return blob;
    }
    const int needed = ::DocumentPropertiesW(nullptr, printerHandle,
                                             const_cast<LPWSTR>(printerName.c_str()),
                                             nullptr, nullptr, 0);
    if (needed > 0) {
        blob.resize(static_cast<std::size_t>(needed));
        if (::DocumentPropertiesW(nullptr, printerHandle,
                                  const_cast<LPWSTR>(printerName.c_str()),
                                  reinterpret_cast<DEVMODEW*>(blob.data()), nullptr,
                                  DM_OUT_BUFFER) != IDOK) {
            blob.clear();
        }
    }
    ::ClosePrinter(printerHandle);
    return blob;
}

// Manually created paper forms live as REG_BINARY values in the spooler's
// registry forms database (32-byte FORM_INFO_1-style blobs: Size.cx, Size.cy,
// ImageableArea left/top/right/bottom, form id, then a reference counter at
// offset 28). Built-in paper sizes (A4, Letter, ...) are hard-wired in the
// spooler and never appear there. Forms installed by driver packages are
// referenced by their driver, so their reference counter is >= 1, while forms
// a human created via 打印服务器属性 -> 创建新表单 have 0. Filtering on that
// counter keeps driver-bundled forms (KANBAN, 自定义1-20, envelopes...) out of
// the client packages — only the ones users actually made are shipped.
static void CollectUserCreatedForms(const std::wstring& keyPath,
                                    std::map<std::wstring, DWORD>& forms) {
    HKEY key = nullptr;
    if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, keyPath.c_str(), 0,
                        KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return;
    }
    DWORD maxValueLen = 0;
    DWORD maxDataLen = 0;
    DWORD valueCount = 0;
    if (::RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                           &valueCount, &maxValueLen, &maxDataLen, nullptr, nullptr) == ERROR_SUCCESS &&
        valueCount > 0 && maxValueLen > 0) {
        std::vector<wchar_t> nameBuffer(static_cast<std::size_t>(maxValueLen) + 1, L'\0');
        std::vector<unsigned char> dataBuffer(maxDataLen > 0 ? maxDataLen : 1, 0);
        for (DWORD i = 0; i < valueCount; ++i) {
            DWORD nameLen = static_cast<DWORD>(nameBuffer.size());
            DWORD dataLen = static_cast<DWORD>(dataBuffer.size());
            DWORD type = 0;
            if (::RegEnumValueW(key, i, nameBuffer.data(), &nameLen, nullptr, &type,
                                dataBuffer.data(), &dataLen) == ERROR_SUCCESS &&
                nameLen > 0 && type == REG_BINARY && dataLen >= 32) {
                DWORD referenceCount = 0;
                std::memcpy(&referenceCount, dataBuffer.data() + 28, sizeof(referenceCount));
                std::wstring name(nameBuffer.data(), nameLen);
                std::transform(name.begin(), name.end(), name.begin(), ::towlower);
                forms.emplace(std::move(name), referenceCount);
            }
        }
    }
    ::RegCloseKey(key);
}

// Optional explicit allowlist of the paper forms that should be distributed
// to clients. Heuristics (FORM_BUILTIN flag, forms-registry reference
// counter) cannot reliably tell the forms a human created apart from the
// ones printer drivers register silently at install time, so the definitive
// source is a hand-edited file "distributed_forms.txt" next to the EXE:
//
//   ; comments start with ';' or '#'
//   [Epson LQ-730KII]
//   test
//   90x140mm
//
// Section headers name a printer queue (case-insensitive); entries listed
// before any section header apply to every queue. When the file exists the
// allowlist is authoritative — only listed forms are exported. When the file
// is missing or empty the exporter falls back to the registry reference
// counter heuristic (referenceCount == 0).
static std::map<std::wstring, std::vector<std::wstring>> LoadFormsAllowlist(bool* fileExists,
                                                                            std::map<std::wstring, int>* excludedNames) {
    std::map<std::wstring, std::vector<std::wstring>> result;
    if (fileExists) {
        *fileExists = false;
    }
    const std::wstring path = JoinPath(GetModuleDirectory(), L"distributed_forms.txt");
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return result;
    }
    if (fileExists) {
        *fileExists = true;
    }
    std::vector<unsigned char> data;
    DWORD bytesRead = 0;
    unsigned char chunk[4096];
    for (;;) {
        if (!::ReadFile(file, chunk, sizeof(chunk), &bytesRead, nullptr) || bytesRead == 0) {
            break;
        }
        data.insert(data.end(), chunk, chunk + bytesRead);
    }
    ::CloseHandle(file);

    std::wstring text;
    if (data.size() >= 2 && data[0] == 0xFF && data[1] == 0xFE) {
        // UTF-16 LE with BOM.
        text.assign(reinterpret_cast<const wchar_t*>(data.data() + 2), (data.size() - 2) / sizeof(wchar_t));
    } else {
        // UTF-8 with or without BOM.
        std::size_t offset = (data.size() >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) ? 3 : 0;
        const char* begin = reinterpret_cast<const char*>(data.data() + offset);
        int len = ::MultiByteToWideChar(CP_UTF8, 0, begin,
                                        static_cast<int>(data.size() - offset), nullptr, 0);
        if (len > 0) {
            text.resize(static_cast<std::size_t>(len));
            ::MultiByteToWideChar(CP_UTF8, 0, begin,
                                  static_cast<int>(data.size() - offset), &text[0], len);
        }
    }

    auto trim = [](const std::wstring& input) {
        std::size_t begin = input.find_first_not_of(L" \t\r\n\uFEFF");
        if (begin == std::wstring::npos) {
            return std::wstring();
        }
        std::size_t end = input.find_last_not_of(L" \t\r\n");
        return input.substr(begin, end - begin + 1);
    };

    std::wstring section = L"*";
    std::size_t position = 0;
    while (position <= text.size()) {
        std::size_t lineEnd = text.find(L'\n', position);
        std::wstring line = trim(text.substr(position,
            lineEnd == std::wstring::npos ? std::wstring::npos : lineEnd - position));
        if (lineEnd == std::wstring::npos) {
            break;
        }
        position = lineEnd + 1;
        if (line.empty() || line[0] == L';' || line[0] == L'#') {
            continue;
        }
        if (line.front() == L'[' && line.back() == L']') {
            section = trim(line.substr(1, line.size() - 2));
            std::transform(section.begin(), section.end(), section.begin(), ::towlower);
            continue;
        }
        // [排除]/[exclude]/[不分发]: names that must never be distributed,
        // regardless of mode. Everything else is a per-queue (or global "*")
        // strict-allowlist section.
        if (section == L"排除" || section == L"exclude" || section == L"不分发") {
            if (excludedNames) {
                std::wstring lower(line);
                std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
                (*excludedNames)[lower] = 1;
            }
            continue;
        }
        result[section].push_back(line);
    }
    return result;
}

// Serialize ONLY the paper forms that should be distributed to clients (see
// LoadFormsAllowlist). Driver-installed and built-in paper sizes are never
// exported. Wire format: uint32 count; per form: uint32 name char count,
// UTF-16 name bytes, then Size.cx, Size.cy, ImageableArea left/top/right/
// bottom as int32 values in 0.001mm units (FORM_INFO_1 layout verbatim).
std::vector<unsigned char> ExportQueueForms(const std::wstring& printerName) {
    std::vector<unsigned char> blob;
    if (printerName.empty()) {
        return blob;
    }
    // Candidate forms come from the machine-global forms registry only.
    // A queue's own Forms key is driver territory (spooler/driver-created
    // stock sizes), so queue-level entries are deliberately ignored.
    std::map<std::wstring, DWORD> userFormsInDb;
    CollectUserCreatedForms(L"SYSTEM\\CurrentControlSet\\Control\\Print\\Forms", userFormsInDb);
    bool allowlistFileExists = false;
    std::map<std::wstring, int> excludedNames;
    const std::map<std::wstring, std::vector<std::wstring>> allowlist =
        LoadFormsAllowlist(&allowlistFileExists, &excludedNames);
    // Strict mode only when the file defines allow sections for this queue
    // (or globally); a file with just [排除] entries stays in automatic mode.
    std::map<std::wstring, int> allowedNames;
    {
        std::wstring lowerQueue(printerName);
        std::transform(lowerQueue.begin(), lowerQueue.end(), lowerQueue.begin(), ::towlower);
        auto appendNames = [&allowedNames](const std::vector<std::wstring>& names) {
            for (const std::wstring& name : names) {
                std::wstring lower(name);
                std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
                allowedNames[lower] = 1;
            }
        };
        const auto globalIt = allowlist.find(L"*");
        if (globalIt != allowlist.end()) {
            appendNames(globalIt->second);
        }
        const auto queueIt = allowlist.find(lowerQueue);
        if (queueIt != allowlist.end()) {
            appendNames(queueIt->second);
        }
    }
    const bool strictAllowlist = !allowedNames.empty();
    auto shouldExportForm = [&](const wchar_t* name) {
        std::wstring lower(name);
        std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
        if (excludedNames.count(lower) > 0) {
            return false;
        }
        if (strictAllowlist) {
            return allowedNames.count(lower) > 0;
        }
        // Automatic mode: any manually created form (reference count 0 in
        // the global forms database) is distributed, so newly created paper
        // sizes reach clients without touching distributed_forms.txt.
        const auto it = userFormsInDb.find(lower);
        return it != userFormsInDb.end() && it->second == 0;
    };
    PRINTER_DEFAULTSW defaults = {};
    defaults.DesiredAccess = PRINTER_ACCESS_USE;
    HANDLE printerHandle = nullptr;
    if (!::OpenPrinterW(const_cast<LPWSTR>(printerName.c_str()), &printerHandle, &defaults)) {
        return blob;
    }
    DWORD needed = 0;
    DWORD returned = 0;
    ::EnumFormsW(printerHandle, 1, nullptr, 0, &needed, &returned);
    if (needed > 0) {
        std::vector<unsigned char> buffer(needed, 0);
        if (::EnumFormsW(printerHandle, 1, buffer.data(), needed, &needed, &returned) && returned > 0) {
            const FORM_INFO_1W* forms = reinterpret_cast<const FORM_INFO_1W*>(buffer.data());
            std::vector<const FORM_INFO_1W*> userForms;
            for (DWORD i = 0; i < returned; ++i) {
                if (forms[i].pName && forms[i].pName[0] != L'\0' &&
                    shouldExportForm(forms[i].pName)) {
                    userForms.push_back(&forms[i]);
                }
            }
            auto append = [&blob](const void* data, std::size_t size) {
                const unsigned char* p = reinterpret_cast<const unsigned char*>(data);
                blob.insert(blob.end(), p, p + size);
            };
            const DWORD count = static_cast<DWORD>(userForms.size());
            append(&count, sizeof(count));
            for (const FORM_INFO_1W* form : userForms) {
                const DWORD nameChars = static_cast<DWORD>(wcslen(form->pName));
                append(&nameChars, sizeof(nameChars));
                append(form->pName, nameChars * sizeof(wchar_t));
                append(&form->Size.cx, sizeof(form->Size.cx));
                append(&form->Size.cy, sizeof(form->Size.cy));
                append(&form->ImageableArea.left, sizeof(form->ImageableArea.left));
                append(&form->ImageableArea.top, sizeof(form->ImageableArea.top));
                append(&form->ImageableArea.right, sizeof(form->ImageableArea.right));
                append(&form->ImageableArea.bottom, sizeof(form->ImageableArea.bottom));
            }
        }
    }
    ::ClosePrinter(printerHandle);
    return blob;
}

// Serialize the queue's driver-private registry data. Seagull/TSC drivers
// keep the named label stocks shown on the driver's Stock tab (卷), saved
// presets, cleaning and status options under HKLM\...\Printers\<queue>\
// PrinterDriverData\Settings and \Presets — none of that lives in the
// DEVMODE, so a DEVMODE-only payload silently drops named stocks on clients.
// Only those two subtrees are exported; OS-managed siblings (DsDriver,
// DsSpooler, PnPData) are left alone. Wire format: uint32 entry count; per
// entry: uint32 subkey path char count, UTF-16 path relative to
// PrinterDriverData, uint32 value name char count, UTF-16 name, uint32
// registry type, uint32 data length, data bytes.
struct DriverDataEntry {
    std::wstring subPath;
    std::wstring name;
    DWORD type = 0;
    std::vector<unsigned char> data;
};

static void CollectDriverDataEntries(const std::wstring& fullPath,
                                     const std::wstring& subPath,
                                     std::vector<DriverDataEntry>& entries) {
    HKEY key = nullptr;
    if (::RegOpenKeyExW(HKEY_LOCAL_MACHINE, fullPath.c_str(), 0,
                        KEY_READ | KEY_WOW64_64KEY, &key) != ERROR_SUCCESS) {
        return;
    }
    DWORD valueCount = 0;
    DWORD maxValueNameLen = 0;
    if (::RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                           &valueCount, &maxValueNameLen, nullptr, nullptr, nullptr) == ERROR_SUCCESS &&
        valueCount > 0) {
        std::vector<wchar_t> nameBuf(static_cast<std::size_t>(maxValueNameLen) + 1, L'\0');
        for (DWORD i = 0; i < valueCount; ++i) {
            DWORD nameLen = static_cast<DWORD>(nameBuf.size());
            DWORD type = 0;
            DWORD dataLen = 0;
            if (::RegEnumValueW(key, i, nameBuf.data(), &nameLen, nullptr, &type,
                                nullptr, &dataLen) != ERROR_SUCCESS) {
                continue;
            }
            if (type != REG_SZ && type != REG_EXPAND_SZ && type != REG_BINARY &&
                type != REG_DWORD && type != REG_QWORD) {
                continue;
            }
            DriverDataEntry entry;
            entry.subPath = subPath;
            entry.name.assign(nameBuf.data(), nameLen);
            entry.type = type;
            entry.data.assign(dataLen, 0);
            DWORD got = dataLen;
            if (dataLen > 0 &&
                ::RegQueryValueExW(key, entry.name.c_str(), nullptr, nullptr,
                                   entry.data.data(), &got) != ERROR_SUCCESS) {
                continue;
            }
            entry.data.resize(got);
            entries.push_back(std::move(entry));
        }
    }
    DWORD subkeyCount = 0;
    DWORD maxSubkeyLen = 0;
    if (::RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, &subkeyCount, &maxSubkeyLen,
                           nullptr, nullptr, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS &&
        subkeyCount > 0) {
        std::vector<wchar_t> subBuf(static_cast<std::size_t>(maxSubkeyLen) + 1, L'\0');
        for (DWORD i = 0; i < subkeyCount; ++i) {
            DWORD subLen = static_cast<DWORD>(subBuf.size());
            if (::RegEnumKeyExW(key, i, subBuf.data(), &subLen, nullptr,
                                nullptr, nullptr, nullptr) != ERROR_SUCCESS) {
                continue;
            }
            const std::wstring child(subBuf.data(), subLen);
            const std::wstring childSub = subPath.empty() ? child : subPath + L"\\" + child;
            CollectDriverDataEntries(fullPath + L"\\" + child, childSub, entries);
        }
    }
    ::RegCloseKey(key);
}

std::vector<unsigned char> ExportQueueDriverData(const std::wstring& printerName) {
    std::vector<unsigned char> blob;
    if (printerName.empty()) {
        return blob;
    }
    const std::wstring driverDataRoot =
        L"SYSTEM\\CurrentControlSet\\Control\\Print\\Printers\\" + printerName + L"\\PrinterDriverData";
    std::vector<DriverDataEntry> entries;
    CollectDriverDataEntries(driverDataRoot + L"\\Settings", L"Settings", entries);
    CollectDriverDataEntries(driverDataRoot + L"\\Presets", L"Presets", entries);
    if (entries.empty()) {
        return blob;
    }
    auto append = [&blob](const void* data, std::size_t size) {
        const unsigned char* p = reinterpret_cast<const unsigned char*>(data);
        blob.insert(blob.end(), p, p + size);
    };
    auto appendString = [&blob, &append](const std::wstring& text) {
        const DWORD chars = static_cast<DWORD>(text.size());
        append(&chars, sizeof(chars));
        if (chars > 0) {
            append(text.data(), chars * sizeof(wchar_t));
        }
    };
    const DWORD count = static_cast<DWORD>(entries.size());
    append(&count, sizeof(count));
    for (const DriverDataEntry& entry : entries) {
        appendString(entry.subPath);
        appendString(entry.name);
        append(&entry.type, sizeof(entry.type));
        const DWORD dataLen = static_cast<DWORD>(entry.data.size());
        append(&dataLen, sizeof(dataLen));
        if (dataLen > 0) {
            append(entry.data.data(), entry.data.size());
        }
    }
    return blob;
}

bool PrinterServer::CreateDriverArchiveFromManifest(const DriverManifestInfo& info, const std::wstring& archivePath,
                                                    const std::vector<unsigned char>& devmodeBlob,
                                                    const std::vector<unsigned char>& formsBlob,
                                                    const std::vector<unsigned char>& driverDataBlob,
                                                    std::wstring* errorText) const {
    const std::wstring tempRoot = JoinPath(GetEnvVar(L"TEMP").empty() ? L"C:\\Windows\\Temp" : GetEnvVar(L"TEMP"),
                                           L"PrtEasyServer_" + SanitizeToken(info.driverName) + L"_" + std::to_wstring(::GetTickCount()));
    const std::wstring tempFiles = JoinPath(tempRoot, L"files");
    EnsureDirectory(tempFiles);

    int duplicateIndex = 1;
    for (const std::wstring& sourcePath : info.files) {
        std::wstring fileName = sourcePath.substr(sourcePath.find_last_of(L"\\/") + 1);
        std::wstring destPath = JoinPath(tempFiles, fileName);
        while (FileExists(destPath)) {
            const std::size_t dot = fileName.find_last_of(L'.');
            if (dot == std::wstring::npos) {
                destPath = JoinPath(tempFiles, fileName + L"_" + std::to_wstring(duplicateIndex++));
            } else {
                destPath = JoinPath(tempFiles,
                                    fileName.substr(0, dot) + L"_" + std::to_wstring(duplicateIndex++) + fileName.substr(dot));
            }
        }
        if (!CopyFileOverwrite(sourcePath, destPath)) {
            if (errorText) {
                *errorText = L"CopyFile failed while preparing the driver package.";
            }
            DeleteDirectoryTree(tempRoot);
            return false;
        }
    }

    DeleteFileW(archivePath.c_str());

    if (!devmodeBlob.empty()) {
        const std::wstring devmodePath = JoinPath(tempFiles, L"printer_devmode.bin");
        std::ofstream out(devmodePath, std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(reinterpret_cast<const char*>(devmodeBlob.data()),
                      static_cast<std::streamsize>(devmodeBlob.size()));
            out.close();
        }
    }
    if (!formsBlob.empty()) {
        // User-defined paper forms (e.g. Epson custom paper sizes live in the
        // machine-global forms database, not in the DEVMODE): the helper
        // recreates them with AddFormW before applying the preferences.
        const std::wstring formsPath = JoinPath(tempFiles, L"printer_forms.bin");
        std::ofstream out(formsPath, std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(reinterpret_cast<const char*>(formsBlob.data()),
                      static_cast<std::streamsize>(formsBlob.size()));
            out.close();
        }
    }
    if (!driverDataBlob.empty()) {
        // Driver-private registry payload (named label stocks, presets,
        // cleaning/status options of e.g. Seagull/TSC drivers, which live in
        // PrinterDriverData and not in the DEVMODE): the helper imports the
        // values into the client queue's registry before applying the
        // preferences.
        const std::wstring driverDataPath = JoinPath(tempFiles, L"printer_driverdata.bin");
        std::ofstream out(driverDataPath, std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(reinterpret_cast<const char*>(driverDataBlob.data()),
                      static_cast<std::streamsize>(driverDataBlob.size()));
            out.close();
        }
    }
    if ((!devmodeBlob.empty()) || (!formsBlob.empty()) || (!driverDataBlob.empty())) {
        // Ship the native devmode applier next to the payload so the client
        // setup script can apply preferences without PowerShell marshaling
        // (which crashed with 0xC0000374/0xC0000005 on some systems).
        const std::wstring helperSource =
            JoinPath(GetModuleDirectory(), L"PrtEasyServer-DevmodeApply.exe");
        if (FileExists(helperSource)) {
            CopyFileW(helperSource.c_str(),
                      JoinPath(tempFiles, L"PrtEasyServer-DevmodeApply.exe").c_str(),
                      FALSE);
        }
    }

    std::wstring zipError;
    if (!WriteZipArchiveForDirectory(tempFiles, archivePath, &zipError)) {
        DeleteDirectoryTree(tempRoot);
        if (errorText) {
            *errorText = zipError.empty() ? L"ZIP archive creation failed." : zipError;
        }
        return false;
    }

    DeleteDirectoryTree(tempRoot);
    return true;
}

bool PrinterServer::CreateDriverArchiveFromFolder(const std::wstring& sourceFolder, const std::wstring& archivePath,
                                                  const std::vector<unsigned char>& devmodeBlob,
                                                  const std::vector<unsigned char>& formsBlob,
                                                  const std::vector<unsigned char>& driverDataBlob,
                                                  std::wstring* errorText) const {
    if (!DirectoryExists(sourceFolder)) {
        if (errorText) {
            *errorText = L"Driver source folder does not exist.";
        }
        return false;
    }

    const std::vector<std::wstring> files = EnumerateFilesRecursive(sourceFolder);
    if (files.empty()) {
        if (errorText) {
            *errorText = L"No files were found in the driver source folder.";
        }
        return false;
    }

    const std::wstring tempRoot = JoinPath(GetEnvVar(L"TEMP").empty() ? L"C:\\Windows\\Temp" : GetEnvVar(L"TEMP"),
                                           L"PrtEasyServer_pkg_" + std::to_wstring(::GetTickCount()));
    const std::wstring tempFiles = JoinPath(tempRoot, L"files");
    EnsureDirectory(tempFiles);

    for (const std::wstring& sourcePath : files) {
        std::wstring relativePath = sourcePath.substr(sourceFolder.size());
        while (!relativePath.empty() && (relativePath.front() == L'\\' || relativePath.front() == L'/')) {
            relativePath.erase(relativePath.begin());
        }
        if (relativePath.empty()) {
            continue;
        }

        const std::wstring destPath = JoinPath(tempFiles, relativePath);
        if (!CopyFileOverwrite(sourcePath, destPath)) {
            if (errorText) {
                *errorText = L"CopyFile failed while copying the full driver package folder.";
            }
            DeleteDirectoryTree(tempRoot);
            return false;
        }
    }

    DeleteFileW(archivePath.c_str());

    if (!devmodeBlob.empty()) {
        const std::wstring devmodePath = JoinPath(tempFiles, L"printer_devmode.bin");
        std::ofstream out(devmodePath, std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(reinterpret_cast<const char*>(devmodeBlob.data()),
                      static_cast<std::streamsize>(devmodeBlob.size()));
            out.close();
        }
    }
    if (!formsBlob.empty()) {
        // User-defined paper forms (e.g. Epson custom paper sizes live in the
        // machine-global forms database, not in the DEVMODE): the helper
        // recreates them with AddFormW before applying the preferences.
        const std::wstring formsPath = JoinPath(tempFiles, L"printer_forms.bin");
        std::ofstream out(formsPath, std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(reinterpret_cast<const char*>(formsBlob.data()),
                      static_cast<std::streamsize>(formsBlob.size()));
            out.close();
        }
    }
    if (!driverDataBlob.empty()) {
        // Driver-private registry payload (named label stocks, presets,
        // cleaning/status options of e.g. Seagull/TSC drivers, which live in
        // PrinterDriverData and not in the DEVMODE): the helper imports the
        // values into the client queue's registry before applying the
        // preferences.
        const std::wstring driverDataPath = JoinPath(tempFiles, L"printer_driverdata.bin");
        std::ofstream out(driverDataPath, std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(reinterpret_cast<const char*>(driverDataBlob.data()),
                      static_cast<std::streamsize>(driverDataBlob.size()));
            out.close();
        }
    }
    if ((!devmodeBlob.empty()) || (!formsBlob.empty()) || (!driverDataBlob.empty())) {
        // Ship the native devmode applier next to the payload so the client
        // setup script can apply preferences without PowerShell marshaling
        // (which crashed with 0xC0000374/0xC0000005 on some systems).
        const std::wstring helperSource =
            JoinPath(GetModuleDirectory(), L"PrtEasyServer-DevmodeApply.exe");
        if (FileExists(helperSource)) {
            CopyFileW(helperSource.c_str(),
                      JoinPath(tempFiles, L"PrtEasyServer-DevmodeApply.exe").c_str(),
                      FALSE);
        }
    }

    std::wstring zipError;
    if (!WriteZipArchiveForDirectory(tempFiles, archivePath, &zipError)) {
        DeleteDirectoryTree(tempRoot);
        if (errorText) {
            *errorText = zipError.empty() ? L"ZIP archive creation failed for the driver folder." : zipError;
        }
        return false;
    }

    DeleteDirectoryTree(tempRoot);
    return true;
}

// Configuration-only package for CAPT-class queues (Canon LBP2900/3000...):
// the vendor driver cannot be used on clients, so the archive carries just
// the queue preferences (DEVMODE + user-defined forms + driver registry
// data) plus the helper EXE that applies them. The helper recreates the
// forms (machine-global, driver-independent) and maps the standard public
// DEVMODE fields onto whatever driver the client ended up with.
bool CreateConfigOnlyArchive(const std::vector<unsigned char>& devmodeBlob,
                             const std::vector<unsigned char>& formsBlob,
                             const std::vector<unsigned char>& driverDataBlob,
                             const std::wstring& archivePath,
                             std::wstring* errorText) {
    if (devmodeBlob.empty() && formsBlob.empty() && driverDataBlob.empty()) {
        if (errorText) {
            *errorText = L"The queue has no preferences to distribute.";
        }
        return false;
    }
    const std::wstring tempRoot = JoinPath(GetEnvVar(L"TEMP").empty() ? L"C:\\Windows\\Temp" : GetEnvVar(L"TEMP"),
                                           L"PrtEasyServer_cfg_" + std::to_wstring(::GetTickCount()));
    const std::wstring tempFiles = JoinPath(tempRoot, L"files");
    EnsureDirectory(tempFiles);
    auto writeFile = [&tempFiles](const wchar_t* name, const std::vector<unsigned char>& blob) {
        if (blob.empty()) {
            // Only ship files that carry data: an empty forms/driverdata file
            // would make the client helper log a confusing read-failure.
            return;
        }
        std::ofstream out(JoinPath(tempFiles, name), std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(reinterpret_cast<const char*>(blob.data()),
                      static_cast<std::streamsize>(blob.size()));
        }
    };
    writeFile(L"printer_devmode.bin", devmodeBlob);
    writeFile(L"printer_forms.bin", formsBlob);
    writeFile(L"printer_driverdata.bin", driverDataBlob);
    const std::wstring helperSource = JoinPath(GetModuleDirectory(), L"PrtEasyServer-DevmodeApply.exe");
    if (FileExists(helperSource)) {
        CopyFileW(helperSource.c_str(), JoinPath(tempFiles, L"PrtEasyServer-DevmodeApply.exe").c_str(), FALSE);
    }
    std::wstring zipError;
    const bool ok = WriteZipArchiveForDirectory(tempFiles, archivePath, &zipError);
    DeleteDirectoryTree(tempRoot);
    if (!ok) {
        if (errorText) {
            *errorText = zipError.empty() ? L"ZIP archive creation failed for the configuration package." : zipError;
        }
        return false;
    }
    return true;
}

bool PrinterServer::EnsureDriverArchive(const WebPrinterEntry& entry, std::wstring* archivePath, std::wstring* errorText) {
    std::lock_guard<std::mutex> lock(driverMutex_);
    const std::wstring finalPath = entry.driverArchivePath.empty() ? GetDriverArchivePath(entry.driverName) : entry.driverArchivePath;
    if (archivePath) {
        *archivePath = finalPath;
    }

    // Export the server queue's current preferences so clients can apply them.
    // Failure is non-fatal: the archive simply ships without a devmode payload.
    const std::vector<unsigned char> devmodeBlob = ExportQueueDevmode(entry.printerName);
    const std::vector<unsigned char> formsBlob = ExportQueueForms(entry.printerName);
    const std::vector<unsigned char> driverDataBlob = ExportQueueDriverData(entry.printerName);
    const std::wstring devmodeCachePath = finalPath + L".devmode";
    const std::wstring formsCachePath = finalPath + L".forms";
    const std::wstring driverDataCachePath = finalPath + L".driverdata";
    const std::wstring helperCachePath = finalPath + L".helper";

    if (entry.captClass) {
        // No sidecar caching: the package is tiny (payloads + helper) and is
        // rebuilt on demand so queue preference changes go out immediately.
        return CreateConfigOnlyArchive(devmodeBlob, formsBlob, driverDataBlob,
                                       finalPath, errorText);
    }

    if (FileExists(finalPath)) {
        bool upToDate = true;
        if (!devmodeBlob.empty()) {
            std::ifstream in(devmodeCachePath, std::ios::binary);
            std::vector<unsigned char> cached;
            if (in) {
                cached.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            upToDate = (cached == devmodeBlob);
        }
        if (upToDate) {
            // The forms payload must match even when empty (queue has no
            // custom forms) — otherwise a stale package keeps shipping the
            // previously exported forms forever.
            std::ifstream in(formsCachePath, std::ios::binary | std::ios::ate);
            const std::streamoff cachedSize = in ? in.tellg() : std::streamoff(-1);
            const bool formsMatch = (formsBlob.empty() && cachedSize <= 0) ||
                                    (!formsBlob.empty() && cachedSize ==
                                        static_cast<std::streamoff>(formsBlob.size()));
            if (formsMatch && !formsBlob.empty()) {
                std::ifstream contents(formsCachePath, std::ios::binary);
                std::vector<unsigned char> cached;
                cached.assign(std::istreambuf_iterator<char>(contents),
                              std::istreambuf_iterator<char>());
                upToDate = (cached == formsBlob);
            } else {
                upToDate = formsMatch;
            }
        }
        if (upToDate) {
            // Same staleness rule for the driver-registry payload.
            std::ifstream in(driverDataCachePath, std::ios::binary | std::ios::ate);
            const std::streamoff cachedSize = in ? in.tellg() : std::streamoff(-1);
            const bool dataMatch = (driverDataBlob.empty() && cachedSize <= 0) ||
                                   (!driverDataBlob.empty() && cachedSize ==
                                       static_cast<std::streamoff>(driverDataBlob.size()));
            if (dataMatch && !driverDataBlob.empty()) {
                std::ifstream contents(driverDataCachePath, std::ios::binary);
                std::vector<unsigned char> cached;
                cached.assign(std::istreambuf_iterator<char>(contents),
                              std::istreambuf_iterator<char>());
                upToDate = (cached == driverDataBlob);
            } else {
                upToDate = dataMatch;
            }
        }
        if (upToDate) {
            // The packaged helper EXE must match the current build too —
            // otherwise updating the helper (e.g. new forms-sync behaviour)
            // never reaches clients while the queue payloads stay unchanged.
            const std::wstring helperPath =
                JoinPath(GetModuleDirectory(), L"PrtEasyServer-DevmodeApply.exe");
            if (FileExists(helperPath)) {
                std::ifstream in(helperPath, std::ios::binary);
                std::vector<unsigned char> currentHelper;
                if (in) {
                    currentHelper.assign(std::istreambuf_iterator<char>(in),
                                         std::istreambuf_iterator<char>());
                }
                std::ifstream cachedIn(helperCachePath, std::ios::binary);
                std::vector<unsigned char> cachedHelper;
                if (cachedIn) {
                    cachedHelper.assign(std::istreambuf_iterator<char>(cachedIn),
                                        std::istreambuf_iterator<char>());
                }
                upToDate = (!currentHelper.empty() && cachedHelper == currentHelper);
            }
        }
        if (upToDate) {
            return true;
        }
        // Queue settings changed since the archive was built — rebuild it.
        DeleteFileW(finalPath.c_str());
    }

    DriverManifestInfo info;
    std::wstring queryError;
    if (!QueryDriverManifest(entry, &info, &queryError)) {
        if (errorText) {
            *errorText = queryError;
        }
        return false;
    }

    std::wstring createError;
    const bool preferFullFolder = !info.sourceFolder.empty() &&
                                  DirectoryExists(info.sourceFolder) &&
                                  !IsWindowsInfDirectory(info.sourceFolder);

    bool ok = false;
    if (preferFullFolder) {
        ok = CreateDriverArchiveFromFolder(info.sourceFolder, finalPath, devmodeBlob, formsBlob, driverDataBlob, &createError);
        if (!ok && IsDriverStoreDirectory(info.sourceFolder)) {
            // DriverStore folder should have been enough; fall back only as last resort.
            std::wstring manifestError;
            if (CreateDriverArchiveFromManifest(info, finalPath, devmodeBlob, formsBlob, driverDataBlob, &manifestError)) {
                ok = true;
            } else if (createError.empty()) {
                createError = manifestError;
            }
        }
    } else {
        ok = CreateDriverArchiveFromManifest(info, finalPath, devmodeBlob, formsBlob, driverDataBlob, &createError);
    }

    if (!ok) {
        if (errorText) {
            *errorText = createError;
        }
        return false;
    }

    if (!devmodeBlob.empty()) {
        std::ofstream out(devmodeCachePath, std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(reinterpret_cast<const char*>(devmodeBlob.data()),
                      static_cast<std::streamsize>(devmodeBlob.size()));
        }
    }
    if (!formsBlob.empty()) {
        std::ofstream out(formsCachePath, std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(reinterpret_cast<const char*>(formsBlob.data()),
                      static_cast<std::streamsize>(formsBlob.size()));
        }
    }
    if (!driverDataBlob.empty()) {
        std::ofstream out(driverDataCachePath, std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(reinterpret_cast<const char*>(driverDataBlob.data()),
                      static_cast<std::streamsize>(driverDataBlob.size()));
        }
    }
    {
        // Record which helper EXE went into the freshly built archive so the
        // up-to-date check above can detect helper-only updates.
        const std::wstring helperPath =
            JoinPath(GetModuleDirectory(), L"PrtEasyServer-DevmodeApply.exe");
        std::ifstream in(helperPath, std::ios::binary);
        if (in) {
            std::vector<unsigned char> currentHelper(
                (std::istreambuf_iterator<char>(in)),
                std::istreambuf_iterator<char>());
            if (!currentHelper.empty()) {
                std::ofstream out(helperCachePath, std::ios::binary | std::ios::trunc);
                if (out) {
                    out.write(reinterpret_cast<const char*>(currentHelper.data()),
                              static_cast<std::streamsize>(currentHelper.size()));
                }
            }
        }
    }
    return true;
}

void PrinterServer::StartDriverPackagingThread() {
    if (driverThread_.joinable()) {
        driverThread_.join();
    }
    driverThread_ = std::thread(&PrinterServer::DriverPackagingWorker, this);
}

void PrinterServer::DriverPackagingWorker() {
    std::vector<WebPrinterEntry> entries = BuildWebEntries();
    // One-time tidy-up: packages generated by older versions sat next to the
    // EXE; move them (with their sidecar caches) into the packages folder so
    // upgrading never leaves stale duplicates in the server directory.
    const std::wstring packageDir = GetDriverArchiveDirectory();
    static const wchar_t* kSidecarExts[] = { L"", L".devmode", L".forms", L".driverdata", L".helper" };
    for (const WebPrinterEntry& entry : entries) {
        for (const wchar_t* ext : kSidecarExts) {
            const std::wstring legacyPath =
                JoinPath(GetModuleDirectory(), entry.driverArchiveName + ext);
            if (!FileExists(legacyPath)) {
                continue;
            }
            const std::wstring newPath = JoinPath(packageDir, entry.driverArchiveName + ext);
            DeleteFileW(newPath.c_str());
            MoveFileW(legacyPath.c_str(), newPath.c_str());
        }
    }
    std::vector<std::wstring> seen;
    std::vector<std::wstring> packagedNames;
    for (const WebPrinterEntry& entry : entries) {
        if (stopRequested_) {
            return;
        }
        if (std::find(seen.begin(), seen.end(), entry.driverArchiveName) != seen.end()) {
            continue;
        }
        seen.push_back(entry.driverArchiveName);

        std::wstring archivePath;
        std::wstring errorText;
        if (EnsureDriverArchive(entry, &archivePath, &errorText)) {
            // Collect for a single summary line instead of one log line per
            // driver: N printers sharing drivers produced N near-identical
            // startup lines. Failures are still logged individually below.
            packagedNames.push_back(entry.driverArchiveName);
        } else {
            Log(FormatString(UiText(L"Driver package skipped for %s: %s",
                                    L"略過驅動封裝 %s: %s").c_str(),
                             entry.driverName.c_str(), errorText.c_str()));
        }
    }
    if (!packagedNames.empty()) {
        std::wstring joined;
        for (std::size_t i = 0; i < packagedNames.size(); ++i) {
            if (i > 0) {
                joined += L"、";
            }
            joined += packagedNames[i];
        }
        Log(FormatString(UiText(L"%u driver package(s) ready: %s",
                                L"驅動封裝完成 %u 個: %s").c_str(),
                         static_cast<unsigned int>(packagedNames.size()),
                         joined.c_str()));
    }
}

std::wstring PrinterServer::BuildInstallerBatchContent(const WebPrinterEntry& entry) const {
    const AppConfig config = GetConfigCopy();
    LocalizationManager localizer;
    localizer.Initialize(config.language);

    const auto escapePsLiteral = [](const std::wstring& value) {
        return ReplaceAll(value, L"'", L"''");
    };

    DriverManifestInfo manifest;
    std::wstring manifestError;
    std::wstring infName;
    if (QueryDriverManifest(entry, &manifest, &manifestError)) {
        infName = manifest.infPath.substr(manifest.infPath.find_last_of(L"\\/") + 1);
    }

    std::wstring psScriptTemplate;
    psScriptTemplate.reserve(24000);
    psScriptTemplate += LR"PS(
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
Add-Type -AssemblyName System.Windows.Forms
$printerName = '__PRINTER_NAME__'
$requestedDriverName = '__DRIVER_NAME__'
$driverName = '__DRIVER_NAME__'
$portName = '__PORT_NAME__'
$hostName = '__HOST_NAME__'
$hostIp = '__HOST_IP__'
$portNumber = __PORT_NUMBER__
$driverArchiveName = '__DRIVER_ARCHIVE_NAME__'
$driverInfName = '__DRIVER_INF_NAME__'
$captMode = __CAPT_MODE__
$successTitle = '__INSTALLER_SUCCESS_TITLE__'
$successMessage = '__INSTALLER_SUCCESS_MESSAGE__'
$missingTitle = '__INSTALLER_MISSING_TITLE__'
$missingMessage = '__INSTALLER_MISSING_MESSAGE__'
$queueFailedTitle = '__INSTALLER_QUEUE_FAILED_TITLE__'
$queueFailedMessage = '__INSTALLER_QUEUE_FAILED_MESSAGE__'
$extractArchiveError = '__INSTALLER_ERROR_EXTRACT_ARCHIVE__'
$createPortError = '__INSTALLER_ERROR_CREATE_PORT__'
$scriptDir = $env:SCRIPT_DIR
if (($null -eq $scriptDir) -or ([string]$scriptDir).Trim() -eq '') {
    $scriptDir = (Get-Location).Path
}
$driverArchivePath = Join-Path -Path $scriptDir -ChildPath $driverArchiveName
$driverTempRoot = Join-Path -Path $env:TEMP -ChildPath ('PrtEasyServer_' + [System.IO.Path]::GetFileNameWithoutExtension($driverArchiveName))
function Write-SetupLog($message) {
    try {
        $logPath = Join-Path -Path $env:TEMP -ChildPath 'PrtEasyServer_setup.log'
        ('[' + (Get-Date -Format 'yyyy-MM-dd HH:mm:ss') + '] ' + $message) | Out-File -LiteralPath $logPath -Append -Encoding utf8
    } catch {
    }
}
Write-SetupLog ('installer start; scriptDir=' + $scriptDir + ' zip=' + $driverArchivePath + ' exists=' + (Test-Path -LiteralPath $driverArchivePath) + ' capt=' + $captMode)
function Test-Command($name) {
    return [bool](Get-Command -Name $name -ErrorAction SilentlyContinue)
}
function Escape-WqlValue($value) {
    if ($null -eq $value) { return '' }
    return ([string]$value).Replace("'", "''")
}
function Get-PrintingAdminScript($scriptName) {
    $baseFolder = Join-Path -Path $env:WINDIR -ChildPath 'System32/Printing_Admin_Scripts'
    $candidates = @()
    foreach ($language in @($PSUICulture, $PSCulture, 'en-US')) {
        if (($null -ne $language) -and ([string]$language).Trim() -ne '') {
            $candidates += (Join-Path -Path $baseFolder -ChildPath ($language + '/' + $scriptName))
        }
    }
    $candidates += (Join-Path -Path $baseFolder -ChildPath $scriptName)
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate) {
            return $candidate
        }
    }
    return $null
}
# How the printer port targets the server. AUTO (default): probe the server
# computer name first so the connection survives DHCP address changes on the
# server (the server listens on both IPv4 and IPv6, so whichever address the
# port monitor resolves the name to can connect); if the name is unreachable
# from this client (DNS/mDNS miss, name change), fall back to the numeric
# IPv4 address captured when the installer was generated. 'ip' uses the
# address directly; 'name' uses the computer name directly.
function Test-ServerReachable($candidateHost, $candidatePort) {
    $client = $null
    try {
        $client = New-Object System.Net.Sockets.TcpClient
        $client.Connect($candidateHost, [int]$candidatePort)
        return [bool]$client.Connected
    } catch {
        return $false
    } finally {
        if ($client) { $client.Close() }
    }
}
$addrMode = '__ADDR_MODE__'
$targetHost = $hostName
if ($addrMode -eq 'ip') {
    $targetHost = $hostIp
} elseif ($addrMode -ne 'name') {
    if (-not (Test-ServerReachable $targetHost $portNumber)) {
        if (Test-ServerReachable $hostIp $portNumber) {
            $targetHost = $hostIp
        }
    }
}
function Get-InstalledPrinterPort($targetPortName) {
    if (Test-Command 'Get-PrinterPort') {
        return Get-PrinterPort -Name $targetPortName -ErrorAction SilentlyContinue
    }
    $escaped = Escape-WqlValue $targetPortName
    return Get-WmiObject -Class Win32_TCPIPPrinterPort -Filter ('Name=''' + $escaped + '''') -ErrorAction SilentlyContinue
}
function Ensure-PrinterPort($targetPortName, $targetHostName, $targetPortNumber) {
    $existing = Get-InstalledPrinterPort $targetPortName
    if ($existing) {
        # The port name exists, but it may point at an old host or port number
        # (server settings changed since the last install). Update in place.
        $currentHost = ''
        $currentPort = 0
        try {
            if ($existing.PSObject.Properties['PrinterHostAddress']) {
                $currentHost = [string]$existing.PrinterHostAddress
            } elseif ($existing.PSObject.Properties['HostAddress']) {
                $currentHost = [string]$existing.HostAddress
            }
            if ($existing.PSObject.Properties['PortNumber']) {
                $currentPort = [int]$existing.PortNumber
            }
        } catch { }
        if (($currentHost -eq $targetHostName) -and ($currentPort -eq [int]$targetPortNumber)) {
            return $true
        }
        if (Test-Command 'Set-PrinterPort') {
            try {
                Set-PrinterPort -Name $targetPortName -PrinterHostAddress $targetHostName -PortNumber ([int]$targetPortNumber) -ErrorAction Stop
                return $true
            } catch { }
        }
        try {
            $wmiPort = Get-WmiObject -Class Win32_TCPIPPrinterPort -Filter ('Name=''' + (Escape-WqlValue $targetPortName) + '''') -ErrorAction Stop
            if ($wmiPort) {
                $wmiPort.HostAddress = $targetHostName
                $wmiPort.PortNumber = [int]$targetPortNumber
                $wmiPort.Put() | Out-Null
            }
        } catch { }
        return $true
    }
    if (Test-Command 'Add-PrinterPort') {
        Add-PrinterPort -Name $targetPortName -PrinterHostAddress $targetHostName -PortNumber $targetPortNumber
        return [bool](Get-InstalledPrinterPort $targetPortName)
    }
    $prnport = Get-PrintingAdminScript 'prnport.vbs'
    if (-not $prnport) {
        return $false
    }
    $portArgs = @('//nologo', $prnport, '-a', '-r', $targetPortName, '-h', $targetHostName, '-o', 'raw', '-n', [string]$targetPortNumber)
    $portProcess = Start-Process -FilePath 'cscript.exe' -ArgumentList $portArgs -PassThru -Wait -WindowStyle Hidden
    if ($portProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 500 }
    return [bool](Get-InstalledPrinterPort $targetPortName)
}
function Get-InstalledDriver($targetName) {
    if (($null -eq $targetName) -or ([string]$targetName).Trim() -eq '') { return $null }
    if (Test-Command 'Get-PrinterDriver') {
        $matched = Get-PrinterDriver -Name $targetName -ErrorAction SilentlyContinue
        if (-not $matched) {
            $matched = Get-PrinterDriver -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -eq $targetName -or $_.Name -like ($targetName + '*') -or $targetName -like ($_.Name + '*') } |
                Select-Object -First 1
        }
        if ($matched) { return $matched }
    }
    $drivers = Get-WmiObject -Class Win32_PrinterDriver -ErrorAction SilentlyContinue
    if (-not $drivers) { return $null }
    return $drivers |
        Where-Object { $_.Name -eq $targetName -or $_.Name -like ($targetName + '*') -or $targetName -like ($_.Name + '*') } |
        Select-Object -First 1
}
)PS";
    psScriptTemplate += LR"PS(
function Get-InstalledPrinter($targetPrinterName) {
    if (Test-Command 'Get-Printer') {
        return Get-Printer -Name $targetPrinterName -ErrorAction SilentlyContinue
    }
    $escaped = Escape-WqlValue $targetPrinterName
    return Get-WmiObject -Class Win32_Printer -Filter ('Name=''' + $escaped + '''') -ErrorAction SilentlyContinue
}
function Expand-ZipCompat($zipPath, $destinationPath) {
    if (Test-Path -LiteralPath $destinationPath) {
        Remove-Item -LiteralPath $destinationPath -Recurse -Force
    }
    New-Item -ItemType Directory -Path $destinationPath -Force | Out-Null
    if (Test-Command 'Expand-Archive') {
        Expand-Archive -LiteralPath $zipPath -DestinationPath $destinationPath -Force
        return
    }
    try {
        Add-Type -AssemblyName System.IO.Compression.FileSystem -ErrorAction Stop
        [System.IO.Compression.ZipFile]::ExtractToDirectory($zipPath, $destinationPath)
        return
    } catch {
    }
    $shell = New-Object -ComObject Shell.Application
    $archiveNamespace = $shell.NameSpace($zipPath)
    $destinationNamespace = $shell.NameSpace($destinationPath)
    if ($archiveNamespace -and $destinationNamespace) {
        $destinationNamespace.CopyHere($archiveNamespace.Items(), 16)
        Start-Sleep -Seconds 2
        return
    }
    throw $extractArchiveError
}
function Add-TrustedPublisherCertFromCatalog($infPath) {
    # Drivers signed by a vendor CA trigger the "Do you want to install this
    # device software?" security dialog unless the publisher certificate is
    # already trusted. Import the catalog signer into the machine
    # TrustedPublisher store so pnputil installs silently.
    try {
        $catalogDir = Split-Path -Parent $infPath
        $catalogs = Get-ChildItem -LiteralPath $catalogDir -Filter '*.cat' -ErrorAction SilentlyContinue
        if (-not $catalogs) { return }
        $signers = @()
        foreach ($catalog in $catalogs) {
            $signature = Get-AuthenticodeSignature -LiteralPath $catalog.FullName -ErrorAction SilentlyContinue
            if ($signature -and $signature.SignerCertificate) {
                $signers += $signature.SignerCertificate
            }
        }
        if (-not $signers) {
            Write-SetupLog ('no catalog signer found: ' + $catalogDir)
            return
        }
        $cerPath = Join-Path $env:TEMP 'PrtEasyServer_publisher.cer'
        foreach ($signer in $signers) {
            [System.IO.File]::WriteAllBytes($cerPath, $signer.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert))
            $addProcess = Start-Process -FilePath 'certutil.exe' -ArgumentList @('-f', '-addstore', 'TrustedPublisher', ('"{0}"' -f $cerPath)) -PassThru -Wait -WindowStyle Hidden
            Write-SetupLog ('trusted publisher added exit=' + $addProcess.ExitCode + ' subject=' + $signer.Subject)
        }
        Remove-Item -LiteralPath $cerPath -Force -ErrorAction SilentlyContinue
    } catch {
        Write-SetupLog ('trusted publisher import failed: ' + $_.Exception.Message)
    }
}
function Install-DriverFromInf($infPath, $modelName) {
    Add-TrustedPublisherCertFromCatalog $infPath
    # pnputil first: it stages the package through the PnP driver store with
    # proper catalog validation (printui /ia fails silently on some Windows
    # 11 builds even for perfectly signed packages) and its exit code and
    # console output are diagnosable.
    if (Test-Path -LiteralPath (Join-Path -Path $env:WINDIR -ChildPath 'System32\pnputil.exe')) {
        Write-SetupLog ('pnputil /add-driver ' + $infPath)
        $pnputilArgs = @('/add-driver', ('"{0}"' -f $infPath), '/install')
        $pnputilProcess = Start-Process -FilePath 'pnputil.exe' -ArgumentList $pnputilArgs -PassThru -Wait -WindowStyle Hidden -RedirectStandardOutput ($env:TEMP + '\PrtEasyServer_pnputil_out.txt') -RedirectStandardError ($env:TEMP + '\PrtEasyServer_pnputil_err.txt')
        Write-SetupLog ('pnputil exit=' + $pnputilProcess.ExitCode)
        Start-Sleep -Milliseconds 500
        $resolved = Get-InstalledDriver $modelName
        if ($resolved) {
            Write-SetupLog ('pnputil staged driver: ' + $resolved.Name)
            return $resolved
        }
    }
    $printUiArgs = @(
        'printui.dll,PrintUIEntry',
        '/ia',
        ('/m "{0}"' -f $modelName),
        ('/f "{0}"' -f $infPath),
        '/q'
    )
    $installProcess = Start-Process -FilePath 'rundll32.exe' -ArgumentList $printUiArgs -PassThru -Wait -WindowStyle Hidden
    Write-SetupLog ('printui /ia exit=' + $installProcess.ExitCode + ' model=' + $modelName)
    if ($installProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 800 }
    return Get-InstalledDriver $modelName
}
function Install-PrinterFromInf($infPath, $modelName, $targetPrinterName, $targetPortName) {
    $printUiArgs = @(
        'printui.dll,PrintUIEntry',
        '/if',
        ('/b "{0}"' -f $targetPrinterName),
        ('/f "{0}"' -f $infPath),
        ('/r "{0}"' -f $targetPortName),
        ('/m "{0}"' -f $modelName),
        '/z',
        '/q'
    )
    $installProcess = Start-Process -FilePath 'rundll32.exe' -ArgumentList $printUiArgs -PassThru -Wait -WindowStyle Hidden
    if ($installProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 1200 }
    return Get-InstalledPrinter $targetPrinterName
}
function Install-DriverPackage($rootPath, $expectedInfName, $modelName) {
    $candidateInfs = @()
    if (($null -ne $expectedInfName) -and ([string]$expectedInfName).Trim() -ne '') {
        foreach ($item in (Get-ChildItem -LiteralPath $rootPath -Filter $expectedInfName -Recurse -ErrorAction SilentlyContinue | Where-Object { -not $_.PSIsContainer })) {
            if ($candidateInfs -notcontains $item.FullName) { $candidateInfs += $item.FullName }
        }
    }
    foreach ($item in (Get-ChildItem -LiteralPath $rootPath -Filter '*.inf' -Recurse -ErrorAction SilentlyContinue | Where-Object { -not $_.PSIsContainer })) {
        if ($candidateInfs -notcontains $item.FullName) { $candidateInfs += $item.FullName }
    }
    foreach ($infPath in $candidateInfs) {
        try {
            $resolved = Install-DriverFromInf $infPath $modelName
            if ($resolved) { return (New-Object PSObject -Property @{ Name = $resolved.Name; InfPath = $infPath }) }
        } catch {
        }
    }
    return $null
}
)PS";
    psScriptTemplate += LR"PS(
function Install-PrinterPackage($rootPath, $expectedInfName, $modelNames, $targetPrinterName, $targetPortName) {
    $candidateInfs = @()
    if (($null -ne $expectedInfName) -and ([string]$expectedInfName).Trim() -ne '') {
        foreach ($item in (Get-ChildItem -LiteralPath $rootPath -Filter $expectedInfName -Recurse -ErrorAction SilentlyContinue | Where-Object { -not $_.PSIsContainer })) {
            if ($candidateInfs -notcontains $item.FullName) { $candidateInfs += $item.FullName }
        }
    }
    foreach ($item in (Get-ChildItem -LiteralPath $rootPath -Filter '*.inf' -Recurse -ErrorAction SilentlyContinue | Where-Object { -not $_.PSIsContainer })) {
        if ($candidateInfs -notcontains $item.FullName) { $candidateInfs += $item.FullName }
    }
    foreach ($infPath in $candidateInfs) {
        foreach ($modelName in $modelNames) {
            if (($null -eq $modelName) -or ([string]$modelName).Trim() -eq '') { continue }
            try {
                $installedPrinter = Install-PrinterFromInf $infPath $modelName $targetPrinterName $targetPortName
                if ($installedPrinter) { return $installedPrinter }
            } catch {
            }
        }
    }
    return $null
}
function Apply-PrinterDevmode($printerName, $devmodePath, $formsPath, $driverDataPath) {
    # Preferred: native helper shipped next to the payload (correct struct
    # layouts + zeroed slack; avoids PowerShell marshaler crashes such as
    # 0xC0000374 heap corruption and 0xC0000005 access violation). It also
    # recreates the server's user-defined paper forms and imports the
    # driver-private registry data (named label stocks etc.) before applying.
    $helper = Join-Path -Path (Split-Path -Parent $devmodePath) -ChildPath 'PrtEasyServer-DevmodeApply.exe'
    if (Test-Path -LiteralPath $helper) {
        try {
            $helperArgs = @($printerName, $devmodePath)
            if (($null -ne $formsPath) -and (Test-Path -LiteralPath $formsPath)) { $helperArgs += $formsPath }
            if (($null -ne $driverDataPath) -and (Test-Path -LiteralPath $driverDataPath)) { $helperArgs += $driverDataPath }
            $lines = @(& $helper @helperArgs 2>&1 | ForEach-Object { [string]$_ })
            Write-SetupLog ('devmode helper: ' + ($lines -join ' | '))
        } catch {
            Write-SetupLog ('devmode helper failed: ' + $_.Exception.Message)
        }
        return
    }
    # Fallback: inline P/Invoke. PRINTER_INFO_8W/9W are pointer-only structs
    # ({ DEVMODEW *pDevMode; }): the pointer sits at offset 0, with generous
    # zeroed slack around both buffers.
    try {
        $bytes = [System.IO.File]::ReadAllBytes($devmodePath)
        if (($null -eq $bytes) -or ($bytes.Length -lt 72)) {
            Write-SetupLog 'devmode apply skipped: payload too small'
            return
        }
        # DEVMODEW: dmDeviceName is 32 WCHARs, so dmSize is at offset 68 and
        # dmDriverExtra at 70. The payload must be exactly dmSize+dmDriverExtra.
        $dmSize = [BitConverter]::ToUInt16($bytes, 68)
        $dmExtra = [BitConverter]::ToUInt16($bytes, 70)
        if (($dmSize -lt 72) -or (($dmSize + $dmExtra) -ne $bytes.Length)) {
            Write-SetupLog ('devmode apply skipped: size mismatch (dmSize=' + $dmSize + ' dmExtra=' + $dmExtra + ' file=' + $bytes.Length + ')')
            return
        }
        Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class PrtDevmode {
    public struct PRINTER_DEFAULTS {
        public IntPtr pDatatype;
        public IntPtr pDevMode;
        public uint DesiredAccess;
    }
    [DllImport("winspool.drv", CharSet=CharSet.Unicode, SetLastError=true)]
    public static extern bool OpenPrinter(string pPrinterName, out IntPtr phPrinter, ref PRINTER_DEFAULTS pDefault);
    [DllImport("winspool.drv", SetLastError=true)]
    public static extern bool ClosePrinter(IntPtr hPrinter);
    [DllImport("winspool.drv", CharSet=CharSet.Unicode, SetLastError=true)]
    public static extern int DocumentProperties(IntPtr hWnd, IntPtr hPrinter, string pDeviceName, IntPtr pDevModeOutput, IntPtr pDevModeInput, int fMode);
    [DllImport("winspool.drv", SetLastError=true)]
    public static extern bool SetPrinter(IntPtr hPrinter, int level, IntPtr buffer, int command);
}
"@
        $hPrinter = [IntPtr]::Zero
        $defaults = New-Object PrtDevmode+PRINTER_DEFAULTS
        $defaults.DesiredAccess = 0xF000C  # PRINTER_ALL_ACCESS
        if (-not [PrtDevmode]::OpenPrinter($printerName, [ref]$hPrinter, [ref]$defaults)) {
            Write-SetupLog 'devmode apply failed: OpenPrinter denied'
            return
        }
        try {
            # Reject payloads built for a different driver version: the current
            # driver reports the DEVMODE size it expects.
            $required = [PrtDevmode]::DocumentProperties([IntPtr]::Zero, $hPrinter, $printerName, [IntPtr]::Zero, [IntPtr]::Zero, 0)
            if ($required -ne $bytes.Length) {
                Write-SetupLog ('devmode apply skipped: driver expects ' + $required + ' bytes, payload is ' + $bytes.Length)
                return
            }
            $dmBuffer = [System.Runtime.InteropServices.Marshal]::AllocHGlobal($bytes.Length + 64)
            try {
                [System.Runtime.InteropServices.Marshal]::Copy($bytes, 0, $dmBuffer, $bytes.Length)
                $infoBuffer = [System.Runtime.InteropServices.Marshal]::AllocHGlobal(256)
                try {
                    [System.Runtime.InteropServices.Marshal]::WriteIntPtr($infoBuffer, 0, $dmBuffer)
                    $okGlobal = [PrtDevmode]::SetPrinter($hPrinter, 8, $infoBuffer, 0)
                    $okPerUser = [PrtDevmode]::SetPrinter($hPrinter, 9, $infoBuffer, 0)
                    Write-SetupLog ('devmode applied: global=' + $okGlobal + ' perUser=' + $okPerUser)
                } finally {
                    [System.Runtime.InteropServices.Marshal]::FreeHGlobal($infoBuffer)
                }
            } finally {
                [System.Runtime.InteropServices.Marshal]::FreeHGlobal($dmBuffer)
            }
        } finally {
            [PrtDevmode]::ClosePrinter($hPrinter) | Out-Null
        }
    } catch {
        Write-SetupLog ('devmode apply failed: ' + $_.Exception.Message)
    }
}
function Ensure-PrinterQueue($targetPrinterName, $targetDriverName, $targetPortName) {
    $existing = Get-InstalledPrinter $targetPrinterName
    if ($existing) {
        # Queue already exists: re-point it at the current port so changed
        # server ports take effect without deleting the queue manually.
        $currentPort = ''
        try { $currentPort = [string]$existing.PortName } catch { }
        if ($currentPort -ne $targetPortName) {
            if (Test-Command 'Set-Printer') {
                try {
                    Set-Printer -Name $targetPrinterName -PortName $targetPortName -ErrorAction Stop
                    return $true
                } catch { }
            }
            try {
                $wmiPrinter = Get-WmiObject -Class Win32_Printer -Filter ('Name=''' + (Escape-WqlValue $targetPrinterName) + '''') -ErrorAction Stop
                if ($wmiPrinter) {
                    $wmiPrinter.PortName = $targetPortName
                    $wmiPrinter.Put() | Out-Null
                }
            } catch { }
        }
        return $true
    }
    if (Test-Command 'Add-Printer') {
        Add-Printer -Name $targetPrinterName -DriverName $targetDriverName -PortName $targetPortName
        return [bool](Get-InstalledPrinter $targetPrinterName)
    }
    $prnmngr = Get-PrintingAdminScript 'prnmngr.vbs'
    if (-not $prnmngr) { return $false }
    $printerArgs = @('//nologo', $prnmngr, '-a', '-p', $targetPrinterName, '-m', $targetDriverName, '-r', $targetPortName)
    $printerProcess = Start-Process -FilePath 'cscript.exe' -ArgumentList $printerArgs -PassThru -Wait -WindowStyle Hidden
    if ($printerProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 800 }
    return [bool](Get-InstalledPrinter $targetPrinterName)
}
if (-not (Ensure-PrinterPort $portName $targetHost $portNumber)) {
    Write-SetupLog ('port creation failed: ' + $portName)
    throw ($createPortError + $portName)
}
Write-SetupLog ('port ready: ' + $portName)
$packageExpanded = $false
$driverExists = Get-InstalledDriver $driverName
if ($driverExists) { $driverName = $driverExists.Name }
if ((-not $driverExists) -and ($captMode -eq 1)) {
    # CAPT-class printer (e.g. Canon LBP2900): the vendor CAPT driver only
    # accepts its own ports and rejects the standard TCP/IP RAW port used
    # here, so clients must print through an inbox class driver instead;
    # the server rasterises the resulting PostScript/PCL stream.
    $classCandidates = @('Microsoft PS Class Driver', 'Microsoft PCL6 Class Driver', 'MS Publisher Imagesetter')
    foreach ($candidateName in $classCandidates) {
        $candidate = Get-InstalledDriver $candidateName
        if (-not $candidate) {
            if (Test-Command 'Add-PrinterDriver') {
                try {
                    Add-PrinterDriver -Name $candidateName -ErrorAction Stop
                    $candidate = Get-InstalledDriver $candidateName
                } catch { }
            }
            if (-not $candidate) {
                $ntprint = Join-Path -Path $env:WINDIR -ChildPath 'inf\ntprint.inf'
                $prndrvr = Get-PrintingAdminScript 'prndrvr.vbs'
                if ((Test-Path -LiteralPath $ntprint) -and $prndrvr) {
                    $drvArgs = @('//nologo', $prndrvr, '-ad', '-m', $candidateName, '-i', $ntprint)
                    $drvProcess = Start-Process -FilePath 'cscript.exe' -ArgumentList $drvArgs -PassThru -Wait -WindowStyle Hidden
                    if ($drvProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 800 }
                    $candidate = Get-InstalledDriver $candidateName
                }
            }
        }
        if ($candidate) { $driverName = $candidate.Name; $driverExists = $candidate; break }
    }
}
# Expand the package whenever it exists — not only when the driver is
# missing: the server's printing preferences (printer_devmode.bin /
# printer_forms.bin) live inside the package and must be applied even on
# re-runs where the driver is already staged, otherwise repeated installs
# silently keep factory-default preferences.
if (Test-Path -LiteralPath $driverArchivePath) {
    try {
        Write-SetupLog ('expanding driver package to ' + $driverTempRoot)
        Expand-ZipCompat $driverArchivePath $driverTempRoot
        $packageExpanded = $true
    } catch {
        Write-SetupLog ('driver package expand failed: ' + $_.Exception.Message)
    }
}
if ((-not $driverExists) -and $packageExpanded) {
    try {
        $installedDriver = Install-DriverPackage $driverTempRoot $driverInfName $requestedDriverName
        if ($installedDriver) {
            $driverExists = Get-InstalledDriver $installedDriver.Name
            if ($driverExists) { $driverName = $driverExists.Name }
        } else {
            Write-SetupLog ('no INF in ' + $driverTempRoot + ' staged a driver matching ' + $requestedDriverName)
        }
    } catch {
        Write-SetupLog ('driver package install failed: ' + $_.Exception.Message)
    }
}
$queueCreated = $false
if ($driverExists) {
    $queueCreated = Ensure-PrinterQueue $printerName $driverName $portName
    Write-SetupLog ('queue create: driver=' + $driverName + ' port=' + $portName + ' result=' + $queueCreated)
} else {
    Write-SetupLog ('no driver available; queue creation skipped')
}
)PS";
    psScriptTemplate += LR"PS(
if ((-not $queueCreated) -and (Test-Path -LiteralPath $driverArchivePath)) {
    if (-not $packageExpanded) {
        try {
            Expand-ZipCompat $driverArchivePath $driverTempRoot
            $packageExpanded = $true
        } catch {
        }
    }
}
if ((-not $queueCreated) -and $packageExpanded) {
    $modelNames = @()
    foreach ($candidateName in @($driverName, $requestedDriverName)) {
        if (($null -ne $candidateName) -and ([string]$candidateName).Trim() -ne '' -and ($modelNames -notcontains $candidateName)) {
            $modelNames += $candidateName
        }
    }
    try {
        $installedPrinter = Install-PrinterPackage $driverTempRoot $driverInfName $modelNames $printerName $portName
        if ($installedPrinter) { $queueCreated = $true }
    } catch {
    }
}
# Apply the server's printing preferences (DEVMODE, including vendor-private
# settings such as label size, thermal transfer mode, speed and darkness) to
# the freshly created queue, before the extracted package is cleaned up.
if ($packageExpanded) {
    try {
        $devmodePath = Join-Path -Path $driverTempRoot -ChildPath 'printer_devmode.bin'
        $formsPath = Join-Path -Path $driverTempRoot -ChildPath 'printer_forms.bin'
        $driverDataPath = Join-Path -Path $driverTempRoot -ChildPath 'printer_driverdata.bin'
        if (Test-Path -LiteralPath $devmodePath) {
            if (Get-InstalledPrinter $printerName) {
                Apply-PrinterDevmode $printerName $devmodePath $formsPath $driverDataPath
            } else {
                Write-SetupLog 'devmode skipped: queue not present'
            }
        }
    } catch {
        Write-SetupLog ('devmode step failed: ' + $_.Exception.Message)
    }
}
if (Test-Path -LiteralPath $driverTempRoot) {
    try { Remove-Item -LiteralPath $driverTempRoot -Recurse -Force } catch {}
}
$openPrintersFolder = {
    try {
        $shell = New-Object -ComObject Shell.Application
        $shell.Open('shell:PrintersFolder')
    } catch {
        Start-Process explorer.exe -ArgumentList 'shell:PrintersFolder'
    }
}
$printerInstalled = Get-InstalledPrinter $printerName
if ((-not $printerInstalled) -and $queueCreated) {
    $printerInstalled = Get-InstalledPrinter $printerName
}
if ($printerInstalled) {
    Write-SetupLog ('success: queue ready, driver=' + $driverName)
    [System.Windows.Forms.MessageBox]::Show(
        $successMessage,
        $successTitle,
        [System.Windows.Forms.MessageBoxButtons]::OK,
        [System.Windows.Forms.MessageBoxIcon]::Information
    ) | Out-Null
    & $openPrintersFolder
} else {
    Write-SetupLog ('final: printerInstalled=' + [bool]$printerInstalled + ' driverExists=' + [bool]$driverExists + ' queueCreated=' + $queueCreated)
    $manualTitle = $missingTitle
    $manualMessage = $missingMessage
    if ($driverExists) {
        $manualTitle = $queueFailedTitle
        $manualMessage = $queueFailedMessage
    }
    $setupLogPath = Join-Path -Path $env:TEMP -ChildPath 'PrtEasyServer_setup.log'
    $manualMessage = $manualMessage.Replace('__SETUP_LOG_PATH__', $setupLogPath)
    [System.Windows.Forms.MessageBox]::Show(
        $manualMessage,
        $manualTitle,
        [System.Windows.Forms.MessageBoxButtons]::OK,
        [System.Windows.Forms.MessageBoxIcon]::Warning
    ) | Out-Null
    Start-Process rundll32.exe -ArgumentList 'printui.dll,PrintUIEntry /il'
}
)PS";

    std::wstring psScript = psScriptTemplate;
    psScript = ReplaceAll(psScript, L"__INSTALLER_SUCCESS_TITLE__", escapePsLiteral(localizer.Get(L"installer_success_title")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_SUCCESS_MESSAGE__", escapePsLiteral(localizer.Get(L"installer_success_message")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_MISSING_TITLE__", escapePsLiteral(localizer.Get(L"installer_missing_title")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_MISSING_MESSAGE__", escapePsLiteral(localizer.Get(L"installer_missing_message")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_QUEUE_FAILED_TITLE__", escapePsLiteral(localizer.Get(L"installer_queue_failed_title")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_QUEUE_FAILED_MESSAGE__", escapePsLiteral(localizer.Get(L"installer_queue_failed_message")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_ERROR_EXTRACT_ARCHIVE__", escapePsLiteral(localizer.Get(L"installer_error_extract_archive")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_ERROR_CREATE_PORT__", escapePsLiteral(localizer.Get(L"installer_error_create_port")));
    psScript = ReplaceAll(psScript, L"__PRINTER_NAME__", ReplaceAll(entry.printerName, L"'", L"''"));
    psScript = ReplaceAll(psScript, L"__DRIVER_NAME__", ReplaceAll(entry.driverName, L"'", L"''"));
    psScript = ReplaceAll(psScript, L"__PORT_NAME__", ReplaceAll(entry.tcpPortName, L"'", L"''"));
    psScript = ReplaceAll(psScript, L"__HOST_NAME__", ReplaceAll(entry.hostName, L"'", L"''"));
    psScript = ReplaceAll(psScript, L"__HOST_IP__", ReplaceAll(entry.hostIp, L"'", L"''"));
    psScript = ReplaceAll(psScript, L"__ADDR_MODE__", NormalizeAddrMode(entry.addrMode));
    psScript = ReplaceAll(psScript, L"__PORT_NUMBER__", std::to_wstring(entry.port));
    psScript = ReplaceAll(psScript, L"__DRIVER_ARCHIVE_NAME__", ReplaceAll(entry.driverArchiveName, L"'", L"''"));
    psScript = ReplaceAll(psScript, L"__DRIVER_INF_NAME__", ReplaceAll(infName, L"'", L"''"));
    psScript = ReplaceAll(psScript, L"__CAPT_MODE__", entry.captClass ? L"1" : L"0");

    std::wostringstream batch;
    batch << L"@echo off\r\n";
    // The batch file is written in UTF-8 (the embedded PowerShell payload
    // requires it), but cmd.exe decodes batch files with the OEM codepage
    // (GBK on Chinese systems) — every Chinese echo would print as mojibake.
    // Switch the console to UTF-8 before any localized echo runs.
    batch << L"chcp 65001 >nul\r\n";
    batch << L"rem " << kAppDisplayName << L" readable installer\r\n";
    batch << L"setlocal\r\n\r\n";
    batch << L"set \"SCRIPT_DIR=%~dp0\"\r\n";
    batch << L"set \"SELF=%~f0\"\r\n";
    batch << L"set \"PS1OUT=%TEMP%\\PrtEasyServer_Setup_%RANDOM%_%RANDOM%.ps1\"\r\n\r\n";
    // Self-elevation: printer/port installation requires administrator
    // rights. When launched by double-click without them, re-launch this
    // same script through the UAC prompt so users no longer need to
    // right-click "Run as administrator". The elevated copy restarts the
    // script from the top; SCRIPT_DIR is re-derived from %~dp0 there, so
    // the download folder still resolves correctly.
    batch << L"net session >nul 2>&1\r\n";
    batch << L"if not \"%errorlevel%\"==\"0\" (\r\n";
    batch << L"    echo " << localizer.Get(L"installer_request_admin") << L"\r\n";
    batch << L"    powershell.exe -NoProfile -Command \"Start-Process -FilePath '%SELF%' -Verb RunAs\"\r\n";
    batch << L"    if errorlevel 1 (\r\n";
    batch << L"        echo " << localizer.Get(L"installer_elevation_cancelled") << L"\r\n";
    batch << L"        pause\r\n";
    batch << L"    )\r\n";
    batch << L"    exit /b 0\r\n";
    batch << L")\r\n\r\n";
    batch << L"powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \"$prefix = '#PS1# '; $lines = [System.IO.File]::ReadAllLines($env:SELF, [System.Text.Encoding]::UTF8); $ps = foreach ($line in $lines) { if ($line.StartsWith($prefix)) { $line.Substring($prefix.Length) } }; $utf8Bom = New-Object System.Text.UTF8Encoding -ArgumentList $true; [System.IO.File]::WriteAllLines($env:PS1OUT, [string[]]$ps, $utf8Bom)\"\r\n";
    batch << L"if errorlevel 1 (\r\n";
    batch << L"    echo " << localizer.Get(L"installer_extract_script_failed") << L"\r\n";
    batch << L"    pause\r\n";
    batch << L"    exit /b 1\r\n";
    batch << L")\r\n\r\n";
    batch << L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"%PS1OUT%\"\r\n";
    batch << L"set \"ERR=%ERRORLEVEL%\"\r\n\r\n";
    batch << L"del \"%PS1OUT%\" >nul 2>nul\r\n\r\n";
    batch << L"if not \"%ERR%\"==\"0\" (\r\n";
    batch << L"    echo " << localizer.Get(L"installer_batch_failed") << L"\r\n";
    batch << L"    pause\r\n";
    batch << L"    exit /b %ERR%\r\n";
    batch << L")\r\n\r\n";
    batch << L"endlocal\r\n";
    batch << L"exit /b 0\r\n\r\n";
    batch << L"# POWERSHELL_START - plain UTF-8 PowerShell lines follow\r\n";

    std::wistringstream lines(psScript);
    std::wstring line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == L'\r') {
            line.pop_back();
        }
        batch << L"#PS1# " << line << L"\r\n";
    }

    return batch.str();
}

bool PrinterServer::BuildBatchDriverArchive(const std::vector<WebPrinterEntry>& entries,
                                            const std::wstring& zipPath,
                                            std::wstring* errorText) {
    // One merged archive; each selected printer keeps its own pkg_<n>/ sub
    // folder (driver files + devmode/forms/driverdata payloads + helper EXE;
    // CAPT-class printers ship a configuration-only package). The numbering
    // must match BuildBatchInstallerBatchContent exactly.
    std::vector<std::pair<std::wstring, std::wstring>> sources;
    int position = 0;
    for (const WebPrinterEntry& entry : entries) {
        const int positionIndex = position++;
        std::wstring archivePath;
        std::wstring archiveError;
        if (!EnsureDriverArchive(entry, &archivePath, &archiveError) || !FileExists(archivePath)) {
            Log(FormatString(UiText(L"Batch package: skipping %s (%s)",
                                    L"批次驅動包：略過 %s (%s)").c_str(),
                             entry.printerName.c_str(), archiveError.c_str()));
            continue;
        }
        sources.emplace_back(archivePath, L"pkg_" + std::to_wstring(positionIndex) + L"/");
    }
    if (sources.empty()) {
        if (errorText) {
            *errorText = L"No driver package could be prepared for the selected printers.";
        }
        return false;
    }
    return MergeZipArchives(sources, zipPath, errorText);
}

std::wstring PrinterServer::BuildBatchInstallerBatchContent(const std::vector<WebPrinterEntry>& entries) const {
    const AppConfig config = GetConfigCopy();
    LocalizationManager localizer;
    localizer.Initialize(config.language);

    const auto escapePsLiteral = [](const std::wstring& value) {
        return ReplaceAll(value, L"'", L"''");
    };

    // Per-printer hashtable lines. Position index matches
    // BuildBatchDriverArchive so pkg_<n>/ folders line up with the ZIP.
    std::vector<std::wstring> printerLines;
    int position = 0;
    for (const WebPrinterEntry& entry : entries) {
        const std::wstring pkgFolder = L"pkg_" + std::to_wstring(position);
        ++position;
        std::wstring infName;
        DriverManifestInfo manifest;
        std::wstring manifestError;
        if (QueryDriverManifest(entry, &manifest, &manifestError)) {
            infName = manifest.infPath.substr(manifest.infPath.find_last_of(L"\\/") + 1);
        }
        std::wostringstream line;
        line << L"    @{ name='" << escapePsLiteral(entry.printerName)
             << L"'; portName='" << escapePsLiteral(entry.tcpPortName)
             << L"'; hostName='" << escapePsLiteral(entry.hostName)
             << L"'; hostIp='" << escapePsLiteral(entry.hostIp)
             << L"'; portNumber=" << entry.port
             << L"; driverName='" << escapePsLiteral(entry.driverName)
             << L"'; infName='" << escapePsLiteral(infName)
             << L"'; pkgFolder='" << pkgFolder
             << L"'; captMode=" << (entry.captClass ? 1 : 0)
             << L"; addrMode='" << NormalizeAddrMode(entry.addrMode) << L"' }";
        printerLines.push_back(line.str());
    }
    std::wstring printerList;
    for (std::size_t i = 0; i < printerLines.size(); ++i) {
        if (i > 0) {
            printerList += L"\r\n";
        }
        printerList += printerLines[i];
        if (i + 1 < printerLines.size()) {
            printerList += L",";
        }
    }

    std::wstring psScriptTemplate;
    psScriptTemplate.reserve(40000);
    psScriptTemplate += LR"PS(
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
Add-Type -AssemblyName System.Windows.Forms
$batchZipName = '__BATCH_ZIP_NAME__'
$multiTitle = '__INSTALLER_MULTI_TITLE__'
$multiBody = '__INSTALLER_MULTI_BODY__'
$multiFailPrefix = '__INSTALLER_MULTI_FAIL__'
$createPortError = '__INSTALLER_ERROR_CREATE_PORT__'
$scriptDir = $env:SCRIPT_DIR
if (($null -eq $scriptDir) -or ([string]$scriptDir).Trim() -eq '') {
    $scriptDir = (Get-Location).Path
}
$batchZipPath = Join-Path -Path $scriptDir -ChildPath $batchZipName
$batchTempRoot = Join-Path -Path $env:TEMP -ChildPath 'PrtEasyServer_Batch'
function Write-SetupLog($message) {
    try {
        $logPath = Join-Path -Path $env:TEMP -ChildPath 'PrtEasyServer_setup.log'
        ('[' + (Get-Date -Format 'yyyy-MM-dd HH:mm:ss') + '] ' + $message) | Out-File -LiteralPath $logPath -Append -Encoding utf8
    } catch {
    }
}
function Test-Command($name) {
    return [bool](Get-Command -Name $name -ErrorAction SilentlyContinue)
}
function Escape-WqlValue($value) {
    if ($null -eq $value) { return '' }
    return ([string]$value).Replace("'", "''")
}
function Get-PrintingAdminScript($scriptName) {
    $baseFolder = Join-Path -Path $env:WINDIR -ChildPath 'System32/Printing_Admin_Scripts'
    $candidates = @()
    foreach ($language in @($PSUICulture, $PSCulture, 'en-US')) {
        if (($null -ne $language) -and ([string]$language).Trim() -ne '') {
            $candidates += (Join-Path -Path $baseFolder -ChildPath ($language + '/' + $scriptName))
        }
    }
    $candidates += (Join-Path -Path $baseFolder -ChildPath $scriptName)
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate) {
            return $candidate
        }
    }
    return $null
}
# How each printer port targets the server. AUTO (default): probe the server
# computer name first so the connection survives DHCP address changes on the
# server; if the name is unreachable from this client (DNS/mDNS miss, name
# change), fall back to the numeric IPv4 address captured when the installer
# was generated. 'ip' uses the address directly; 'name' uses the name directly.
function Test-ServerReachable($candidateHost, $candidatePort) {
    $client = $null
    try {
        $client = New-Object System.Net.Sockets.TcpClient
        $client.Connect($candidateHost, [int]$candidatePort)
        return [bool]$client.Connected
    } catch {
        return $false
    } finally {
        if ($client) { $client.Close() }
    }
}
function Get-InstalledPrinterPort($targetPortName) {
    if (Test-Command 'Get-PrinterPort') {
        return Get-PrinterPort -Name $targetPortName -ErrorAction SilentlyContinue
    }
    $escaped = Escape-WqlValue $targetPortName
    return Get-WmiObject -Class Win32_TCPIPPrinterPort -Filter ('Name=''' + $escaped + '''') -ErrorAction SilentlyContinue
}
function Ensure-PrinterPort($targetPortName, $targetHostName, $targetPortNumber) {
    $existing = Get-InstalledPrinterPort $targetPortName
    if ($existing) {
        # The port name exists, but it may point at an old host or port number
        # (server settings changed since the last install). Update in place.
        $currentHost = ''
        $currentPort = 0
        try {
            if ($existing.PSObject.Properties['PrinterHostAddress']) {
                $currentHost = [string]$existing.PrinterHostAddress
            } elseif ($existing.PSObject.Properties['HostAddress']) {
                $currentHost = [string]$existing.HostAddress
            }
            if ($existing.PSObject.Properties['PortNumber']) {
                $currentPort = [int]$existing.PortNumber
            }
        } catch { }
        if (($currentHost -eq $targetHostName) -and ($currentPort -eq [int]$targetPortNumber)) {
            return $true
        }
        if (Test-Command 'Set-PrinterPort') {
            try {
                Set-PrinterPort -Name $targetPortName -PrinterHostAddress $targetHostName -PortNumber ([int]$targetPortNumber) -ErrorAction Stop
                return $true
            } catch { }
        }
        try {
            $wmiPort = Get-WmiObject -Class Win32_TCPIPPrinterPort -Filter ('Name=''' + (Escape-WqlValue $targetPortName) + '''') -ErrorAction Stop
            if ($wmiPort) {
                $wmiPort.HostAddress = $targetHostName
                $wmiPort.PortNumber = [int]$targetPortNumber
                $wmiPort.Put() | Out-Null
            }
        } catch { }
        return $true
    }
    if (Test-Command 'Add-PrinterPort') {
        Add-PrinterPort -Name $targetPortName -PrinterHostAddress $targetHostName -PortNumber $targetPortNumber
        return [bool](Get-InstalledPrinterPort $targetPortName)
    }
    $prnport = Get-PrintingAdminScript 'prnport.vbs'
    if (-not $prnport) {
        return $false
    }
    $portArgs = @('//nologo', $prnport, '-a', '-r', $targetPortName, '-h', $targetHostName, '-o', 'raw', '-n', [string]$targetPortNumber)
    $portProcess = Start-Process -FilePath 'cscript.exe' -ArgumentList $portArgs -PassThru -Wait -WindowStyle Hidden
    if ($portProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 500 }
    return [bool](Get-InstalledPrinterPort $targetPortName)
}
function Get-InstalledDriver($targetName) {
    if (($null -eq $targetName) -or ([string]$targetName).Trim() -eq '') { return $null }
    if (Test-Command 'Get-PrinterDriver') {
        $matched = Get-PrinterDriver -Name $targetName -ErrorAction SilentlyContinue
        if (-not $matched) {
            $matched = Get-PrinterDriver -ErrorAction SilentlyContinue |
                Where-Object { $_.Name -eq $targetName -or $_.Name -like ($targetName + '*') -or $targetName -like ($_.Name + '*') } |
                Select-Object -First 1
        }
        if ($matched) { return $matched }
    }
    $drivers = Get-WmiObject -Class Win32_PrinterDriver -ErrorAction SilentlyContinue
    if (-not $drivers) { return $null }
    return $drivers |
        Where-Object { $_.Name -eq $targetName -or $_.Name -like ($targetName + '*') -or $targetName -like ($_.Name + '*') } |
        Select-Object -First 1
}
function Get-InstalledPrinter($targetPrinterName) {
    if (Test-Command 'Get-Printer') {
        return Get-Printer -Name $targetPrinterName -ErrorAction SilentlyContinue
    }
    $escaped = Escape-WqlValue $targetPrinterName
    return Get-WmiObject -Class Win32_Printer -Filter ('Name=''' + $escaped + '''') -ErrorAction SilentlyContinue
}
function Expand-ZipCompat($zipPath, $destinationPath) {
    if (Test-Path -LiteralPath $destinationPath) {
        Remove-Item -LiteralPath $destinationPath -Recurse -Force
    }
    New-Item -ItemType Directory -Path $destinationPath -Force | Out-Null
    if (Test-Command 'Expand-Archive') {
        Expand-Archive -LiteralPath $zipPath -DestinationPath $destinationPath -Force
        return
    }
    try {
        Add-Type -AssemblyName System.IO.Compression.FileSystem -ErrorAction Stop
        [System.IO.Compression.ZipFile]::ExtractToDirectory($zipPath, $destinationPath)
        return
    } catch {
    }
    $shell = New-Object -ComObject Shell.Application
    $archiveNamespace = $shell.NameSpace($zipPath)
    $destinationNamespace = $shell.NameSpace($destinationPath)
    if ($archiveNamespace -and $destinationNamespace) {
        $destinationNamespace.CopyHere($archiveNamespace.Items(), 16)
        Start-Sleep -Seconds 2
        return
    }
    throw 'The driver package could not be extracted.'
}
function Add-TrustedPublisherCertFromCatalog($infPath) {
    # Drivers signed by a vendor CA trigger the "Do you want to install this
    # device software?" security dialog unless the publisher certificate is
    # already trusted. Import the catalog signer into the machine
    # TrustedPublisher store so pnputil installs silently.
    try {
        $catalogDir = Split-Path -Parent $infPath
        $catalogs = Get-ChildItem -LiteralPath $catalogDir -Filter '*.cat' -ErrorAction SilentlyContinue
        if (-not $catalogs) { return }
        $signers = @()
        foreach ($catalog in $catalogs) {
            $signature = Get-AuthenticodeSignature -LiteralPath $catalog.FullName -ErrorAction SilentlyContinue
            if ($signature -and $signature.SignerCertificate) {
                $signers += $signature.SignerCertificate
            }
        }
        if (-not $signers) {
            Write-SetupLog ('no catalog signer found: ' + $catalogDir)
            return
        }
        $cerPath = Join-Path $env:TEMP 'PrtEasyServer_publisher.cer'
        foreach ($signer in $signers) {
            [System.IO.File]::WriteAllBytes($cerPath, $signer.Export([System.Security.Cryptography.X509Certificates.X509ContentType]::Cert))
            $addProcess = Start-Process -FilePath 'certutil.exe' -ArgumentList @('-f', '-addstore', 'TrustedPublisher', ('"{0}"' -f $cerPath)) -PassThru -Wait -WindowStyle Hidden
            Write-SetupLog ('trusted publisher added exit=' + $addProcess.ExitCode + ' subject=' + $signer.Subject)
        }
        Remove-Item -LiteralPath $cerPath -Force -ErrorAction SilentlyContinue
    } catch {
        Write-SetupLog ('trusted publisher import failed: ' + $_.Exception.Message)
    }
}
function Install-DriverFromInf($infPath, $modelName) {
    Add-TrustedPublisherCertFromCatalog $infPath
    # pnputil first: it stages the package through the PnP driver store with
    # proper catalog validation (printui /ia fails silently on some Windows
    # 11 builds even for perfectly signed packages).
    if (Test-Path -LiteralPath (Join-Path -Path $env:WINDIR -ChildPath 'System32\pnputil.exe')) {
        Write-SetupLog ('pnputil /add-driver ' + $infPath)
        $pnputilArgs = @('/add-driver', ('"{0}"' -f $infPath), '/install')
        $pnputilProcess = Start-Process -FilePath 'pnputil.exe' -ArgumentList $pnputilArgs -PassThru -Wait -WindowStyle Hidden -RedirectStandardOutput ($env:TEMP + '\PrtEasyServer_pnputil_out.txt') -RedirectStandardError ($env:TEMP + '\PrtEasyServer_pnputil_err.txt')
        Write-SetupLog ('pnputil exit=' + $pnputilProcess.ExitCode)
        Start-Sleep -Milliseconds 500
        $resolved = Get-InstalledDriver $modelName
        if ($resolved) {
            Write-SetupLog ('pnputil staged driver: ' + $resolved.Name)
            return $resolved
        }
    }
    $printUiArgs = @(
        'printui.dll,PrintUIEntry',
        '/ia',
        ('/m "{0}"' -f $modelName),
        ('/f "{0}"' -f $infPath),
        '/q'
    )
    $installProcess = Start-Process -FilePath 'rundll32.exe' -ArgumentList $printUiArgs -PassThru -Wait -WindowStyle Hidden
    Write-SetupLog ('printui /ia exit=' + $installProcess.ExitCode + ' model=' + $modelName)
    if ($installProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 800 }
    return Get-InstalledDriver $modelName
}
function Install-PrinterFromInf($infPath, $modelName, $targetPrinterName, $targetPortName) {
    $printUiArgs = @(
        'printui.dll,PrintUIEntry',
        '/if',
        ('/b "{0}"' -f $targetPrinterName),
        ('/f "{0}"' -f $infPath),
        ('/r "{0}"' -f $targetPortName),
        ('/m "{0}"' -f $modelName),
        '/z',
        '/q'
    )
    $installProcess = Start-Process -FilePath 'rundll32.exe' -ArgumentList $printUiArgs -PassThru -Wait -WindowStyle Hidden
    if ($installProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 1200 }
    return Get-InstalledPrinter $targetPrinterName
}
function Install-DriverPackage($rootPath, $expectedInfName, $modelName) {
    $candidateInfs = @()
    if (($null -ne $expectedInfName) -and ([string]$expectedInfName).Trim() -ne '') {
        foreach ($item in (Get-ChildItem -LiteralPath $rootPath -Filter $expectedInfName -Recurse -ErrorAction SilentlyContinue | Where-Object { -not $_.PSIsContainer })) {
            if ($candidateInfs -notcontains $item.FullName) { $candidateInfs += $item.FullName }
        }
    }
    foreach ($item in (Get-ChildItem -LiteralPath $rootPath -Filter '*.inf' -Recurse -ErrorAction SilentlyContinue | Where-Object { -not $_.PSIsContainer })) {
        if ($candidateInfs -notcontains $item.FullName) { $candidateInfs += $item.FullName }
    }
    foreach ($infPath in $candidateInfs) {
        try {
            $resolved = Install-DriverFromInf $infPath $modelName
            if ($resolved) { return (New-Object PSObject -Property @{ Name = $resolved.Name; InfPath = $infPath }) }
        } catch {
        }
    }
    return $null
}
function Install-PrinterPackage($rootPath, $expectedInfName, $modelNames, $targetPrinterName, $targetPortName) {
    $candidateInfs = @()
    if (($null -ne $expectedInfName) -and ([string]$expectedInfName).Trim() -ne '') {
        foreach ($item in (Get-ChildItem -LiteralPath $rootPath -Filter $expectedInfName -Recurse -ErrorAction SilentlyContinue | Where-Object { -not $_.PSIsContainer })) {
            if ($candidateInfs -notcontains $item.FullName) { $candidateInfs += $item.FullName }
        }
    }
    foreach ($item in (Get-ChildItem -LiteralPath $rootPath -Filter '*.inf' -Recurse -ErrorAction SilentlyContinue | Where-Object { -not $_.PSIsContainer })) {
        if ($candidateInfs -notcontains $item.FullName) { $candidateInfs += $item.FullName }
    }
    foreach ($infPath in $candidateInfs) {
        foreach ($modelName in $modelNames) {
            if (($null -eq $modelName) -or ([string]$modelName).Trim() -eq '') { continue }
            try {
                $installedPrinter = Install-PrinterFromInf $infPath $modelName $targetPrinterName $targetPortName
                if ($installedPrinter) { return $installedPrinter }
            } catch {
            }
        }
    }
    return $null
}
function Apply-PrinterDevmode($printerName, $devmodePath, $formsPath, $driverDataPath) {
    # Preferred: native helper shipped next to the payload (correct struct
    # layouts + zeroed slack). It also recreates the server's user-defined
    # paper forms and imports the driver-private registry data before applying.
    $helper = Join-Path -Path (Split-Path -Parent $devmodePath) -ChildPath 'PrtEasyServer-DevmodeApply.exe'
    if (Test-Path -LiteralPath $helper) {
        try {
            $helperArgs = @($printerName, $devmodePath)
            if (($null -ne $formsPath) -and (Test-Path -LiteralPath $formsPath)) { $helperArgs += $formsPath }
            if (($null -ne $driverDataPath) -and (Test-Path -LiteralPath $driverDataPath)) { $helperArgs += $driverDataPath }
            $lines = @(& $helper @helperArgs 2>&1 | ForEach-Object { [string]$_ })
            Write-SetupLog ('devmode helper: ' + ($lines -join ' | '))
        } catch {
            Write-SetupLog ('devmode helper failed: ' + $_.Exception.Message)
        }
        return
    }
    # Fallback: inline P/Invoke. PRINTER_INFO_8W/9W are pointer-only structs
    # ({ DEVMODEW *pDevMode; }): the pointer sits at offset 0.
    try {
        $bytes = [System.IO.File]::ReadAllBytes($devmodePath)
        if (($null -eq $bytes) -or ($bytes.Length -lt 72)) {
            Write-SetupLog 'devmode apply skipped: payload too small'
            return
        }
        $dmSize = [BitConverter]::ToUInt16($bytes, 68)
        $dmExtra = [BitConverter]::ToUInt16($bytes, 70)
        if (($dmSize -lt 72) -or (($dmSize + $dmExtra) -ne $bytes.Length)) {
            Write-SetupLog ('devmode apply skipped: size mismatch (dmSize=' + $dmSize + ' dmExtra=' + $dmExtra + ' file=' + $bytes.Length + ')')
            return
        }
        Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class PrtDevmode {
    public struct PRINTER_DEFAULTS {
        public IntPtr pDatatype;
        public IntPtr pDevMode;
        public uint DesiredAccess;
    }
    [DllImport("winspool.drv", CharSet=CharSet.Unicode, SetLastError=true)]
    public static extern bool OpenPrinter(string pPrinterName, out IntPtr phPrinter, ref PRINTER_DEFAULTS pDefault);
    [DllImport("winspool.drv", SetLastError=true)]
    public static extern bool ClosePrinter(IntPtr hPrinter);
    [DllImport("winspool.drv", CharSet=CharSet.Unicode, SetLastError=true)]
    public static extern int DocumentProperties(IntPtr hWnd, IntPtr hPrinter, string pDeviceName, IntPtr pDevModeOutput, IntPtr pDevModeInput, int fMode);
    [DllImport("winspool.drv", SetLastError=true)]
    public static extern bool SetPrinter(IntPtr hPrinter, int level, IntPtr buffer, int command);
}
"@
        $hPrinter = [IntPtr]::Zero
        $defaults = New-Object PrtDevmode+PRINTER_DEFAULTS
        $defaults.DesiredAccess = 0xF000C  # PRINTER_ALL_ACCESS
        if (-not [PrtDevmode]::OpenPrinter($printerName, [ref]$hPrinter, [ref]$defaults)) {
            Write-SetupLog 'devmode apply failed: OpenPrinter denied'
            return
        }
        try {
            $required = [PrtDevmode]::DocumentProperties([IntPtr]::Zero, $hPrinter, $printerName, [IntPtr]::Zero, [IntPtr]::Zero, 0)
            if ($required -ne $bytes.Length) {
                Write-SetupLog ('devmode apply skipped: driver expects ' + $required + ' bytes, payload is ' + $bytes.Length)
                return
            }
            $dmBuffer = [System.Runtime.InteropServices.Marshal]::AllocHGlobal($bytes.Length + 64)
            try {
                [System.Runtime.InteropServices.Marshal]::Copy($bytes, 0, $dmBuffer, $bytes.Length)
                $infoBuffer = [System.Runtime.InteropServices.Marshal]::AllocHGlobal(256)
                try {
                    [System.Runtime.InteropServices.Marshal]::WriteIntPtr($infoBuffer, 0, $dmBuffer)
                    $okGlobal = [PrtDevmode]::SetPrinter($hPrinter, 8, $infoBuffer, 0)
                    $okPerUser = [PrtDevmode]::SetPrinter($hPrinter, 9, $infoBuffer, 0)
                    Write-SetupLog ('devmode applied: global=' + $okGlobal + ' perUser=' + $okPerUser)
                } finally {
                    [System.Runtime.InteropServices.Marshal]::FreeHGlobal($infoBuffer)
                }
            } finally {
                [System.Runtime.InteropServices.Marshal]::FreeHGlobal($dmBuffer)
            }
        } finally {
            [PrtDevmode]::ClosePrinter($hPrinter) | Out-Null
        }
    } catch {
        Write-SetupLog ('devmode apply failed: ' + $_.Exception.Message)
    }
}
function Ensure-PrinterQueue($targetPrinterName, $targetDriverName, $targetPortName) {
    $existing = Get-InstalledPrinter $targetPrinterName
    if ($existing) {
        # Queue already exists: re-point it at the current port so changed
        # server ports take effect without deleting the queue manually.
        $currentPort = ''
        try { $currentPort = [string]$existing.PortName } catch { }
        if ($currentPort -ne $targetPortName) {
            if (Test-Command 'Set-Printer') {
                try {
                    Set-Printer -Name $targetPrinterName -PortName $targetPortName -ErrorAction Stop
                    return $true
                } catch { }
            }
            try {
                $wmiPrinter = Get-WmiObject -Class Win32_Printer -Filter ('Name=''' + (Escape-WqlValue $targetPrinterName) + '''') -ErrorAction Stop
                if ($wmiPrinter) {
                    $wmiPrinter.PortName = $targetPortName
                    $wmiPrinter.Put() | Out-Null
                }
            } catch { }
        }
        return $true
    }
    if (Test-Command 'Add-Printer') {
        Add-Printer -Name $targetPrinterName -DriverName $targetDriverName -PortName $targetPortName
        return [bool](Get-InstalledPrinter $targetPrinterName)
    }
    $prnmngr = Get-PrintingAdminScript 'prnmngr.vbs'
    if (-not $prnmngr) { return $false }
    $printerArgs = @('//nologo', $prnmngr, '-a', '-p', $targetPrinterName, '-m', $targetDriverName, '-r', $targetPortName)
    $printerProcess = Start-Process -FilePath 'cscript.exe' -ArgumentList $printerArgs -PassThru -Wait -WindowStyle Hidden
    if ($printerProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 800 }
    return [bool](Get-InstalledPrinter $targetPrinterName)
}
$printers = @(
__PRINTERS_LIST__
)
$okNames = @()
$failNames = @()
$batchExpanded = $false
if (Test-Path -LiteralPath $batchZipPath) {
    try {
        Write-SetupLog ('batch installer start; zip=' + $batchZipPath + ' printers=' + $printers.Count)
        Expand-ZipCompat $batchZipPath $batchTempRoot
        $batchExpanded = $true
    } catch {
        Write-SetupLog ('batch package expand failed: ' + $_.Exception.Message)
    }
} else {
    Write-SetupLog ('batch installer start; zip missing: ' + $batchZipPath + ' printers=' + $printers.Count)
}
foreach ($p in $printers) {
    $printerName = [string]$p.name
    $requestedDriverName = [string]$p.driverName
    $driverName = [string]$p.driverName
    $portName = [string]$p.portName
    $hostName = [string]$p.hostName
    $hostIp = [string]$p.hostIp
    $portNumber = [int]$p.portNumber
    $driverInfName = [string]$p.infName
    $captMode = [int]$p.captMode
    $addrMode = [string]$p.addrMode
    $targetHost = $hostName
    if ($addrMode -eq 'ip') {
        $targetHost = $hostIp
    } elseif ($addrMode -ne 'name') {
        if (-not (Test-ServerReachable $targetHost $portNumber)) {
            if (Test-ServerReachable $hostIp $portNumber) {
                $targetHost = $hostIp
            }
        }
    }
    if ([string]$p.pkgFolder -ne '') {
        $driverTempRoot = Join-Path -Path $batchTempRoot -ChildPath ([string]$p.pkgFolder)
        $packageExpanded = $batchExpanded
    } else {
        # Legacy layout with no pkg folder (older packages): no payload.
        $driverTempRoot = Join-Path -Path $batchTempRoot -ChildPath 'pkg_absent'
        $packageExpanded = $false
    }
    Write-SetupLog ('install begin: ' + $printerName)
    try {
        if (-not (Ensure-PrinterPort $portName $targetHost $portNumber)) {
            Write-SetupLog ('port creation failed: ' + $portName)
            throw ($createPortError + $portName)
        }
        Write-SetupLog ('port ready: ' + $portName)
        $driverExists = Get-InstalledDriver $driverName
        if ($driverExists) { $driverName = $driverExists.Name }
        if ((-not $driverExists) -and ($captMode -eq 1)) {
            # CAPT-class printer: vendor CAPT driver rejects standard TCP/IP
            # RAW ports; install an inbox class driver instead.
            $classCandidates = @('Microsoft PS Class Driver', 'Microsoft PCL6 Class Driver', 'MS Publisher Imagesetter')
            foreach ($candidateName in $classCandidates) {
                $candidate = Get-InstalledDriver $candidateName
                if (-not $candidate) {
                    if (Test-Command 'Add-PrinterDriver') {
                        try {
                            Add-PrinterDriver -Name $candidateName -ErrorAction Stop
                            $candidate = Get-InstalledDriver $candidateName
                        } catch { }
                    }
                    if (-not $candidate) {
                        $ntprint = Join-Path -Path $env:WINDIR -ChildPath 'inf\ntprint.inf'
                        $prndrvr = Get-PrintingAdminScript 'prndrvr.vbs'
                        if ((Test-Path -LiteralPath $ntprint) -and $prndrvr) {
                            $drvArgs = @('//nologo', $prndrvr, '-ad', '-m', $candidateName, '-i', $ntprint)
                            $drvProcess = Start-Process -FilePath 'cscript.exe' -ArgumentList $drvArgs -PassThru -Wait -WindowStyle Hidden
                            if ($drvProcess.ExitCode -eq 0) { Start-Sleep -Milliseconds 800 }
                            $candidate = Get-InstalledDriver $candidateName
                        }
                    }
                }
                if ($candidate) { $driverName = $candidate.Name; $driverExists = $candidate; break }
            }
        }
        if ((-not $driverExists) -and $packageExpanded) {
            try {
                $installedDriver = Install-DriverPackage $driverTempRoot $driverInfName $requestedDriverName
                if ($installedDriver) {
                    $driverExists = Get-InstalledDriver $installedDriver.Name
                    if ($driverExists) { $driverName = $driverExists.Name }
                } else {
                    Write-SetupLog ('no INF in ' + $driverTempRoot + ' staged a driver matching ' + $requestedDriverName)
                }
            } catch {
                Write-SetupLog ('driver package install failed: ' + $_.Exception.Message)
            }
        }
        $queueCreated = $false
        if ($driverExists) {
            $queueCreated = Ensure-PrinterQueue $printerName $driverName $portName
            Write-SetupLog ('queue create: driver=' + $driverName + ' port=' + $portName + ' result=' + $queueCreated)
        } else {
            Write-SetupLog ('no driver available; queue creation skipped')
        }
        if ((-not $queueCreated) -and $packageExpanded) {
            $modelNames = @()
            foreach ($candidateName in @($driverName, $requestedDriverName)) {
                if (($null -ne $candidateName) -and ([string]$candidateName).Trim() -ne '' -and ($modelNames -notcontains $candidateName)) {
                    $modelNames += $candidateName
                }
            }
            try {
                $installedPrinter = Install-PrinterPackage $driverTempRoot $driverInfName $modelNames $printerName $portName
                if ($installedPrinter) { $queueCreated = $true }
            } catch {
            }
        }
        # Apply the server's printing preferences (DEVMODE, forms and
        # vendor-private driver data) to the freshly created queue.
        if ($packageExpanded) {
            try {
                $devmodePath = Join-Path -Path $driverTempRoot -ChildPath 'printer_devmode.bin'
                $formsPath = Join-Path -Path $driverTempRoot -ChildPath 'printer_forms.bin'
                $driverDataPath = Join-Path -Path $driverTempRoot -ChildPath 'printer_driverdata.bin'
                if (Test-Path -LiteralPath $devmodePath) {
                    if (Get-InstalledPrinter $printerName) {
                        Apply-PrinterDevmode $printerName $devmodePath $formsPath $driverDataPath
                    } else {
                        Write-SetupLog 'devmode skipped: queue not present'
                    }
                }
            } catch {
                Write-SetupLog ('devmode step failed: ' + $_.Exception.Message)
            }
        }
    } catch {
        Write-SetupLog ('install failed: ' + $printerName + ' - ' + $_.Exception.Message)
    }
    $printerInstalled = Get-InstalledPrinter $printerName
    if ($printerInstalled) { $okNames += $printerName } else { $failNames += $printerName }
    Write-SetupLog ('install done: ' + $printerName + ' ok=' + [bool]$printerInstalled)
}
if (Test-Path -LiteralPath $batchTempRoot) {
    try { Remove-Item -LiteralPath $batchTempRoot -Recurse -Force } catch {}
}
try {
    $shell = New-Object -ComObject Shell.Application
    $shell.Open('shell:PrintersFolder')
} catch {
    Start-Process explorer.exe -ArgumentList 'shell:PrintersFolder'
}
Write-SetupLog ('batch summary: ok=' + $okNames.Count + ' failed=' + $failNames.Count)
$summaryMessage = ($multiBody -f $okNames.Count, $failNames.Count)
if ($failNames.Count -gt 0) {
    $summaryMessage += ($multiFailPrefix + ($failNames -join ', '))
}
[System.Windows.Forms.MessageBox]::Show(
    $summaryMessage,
    $multiTitle,
    [System.Windows.Forms.MessageBoxButtons]::OK,
    [System.Windows.Forms.MessageBoxIcon]::Information
) | Out-Null
if ($okNames.Count -eq 0) {
    Start-Process rundll32.exe -ArgumentList 'printui.dll,PrintUIEntry /il'
}
)PS";

    std::wstring psScript = psScriptTemplate;
    psScript = ReplaceAll(psScript, L"__PRINTERS_LIST__", printerList);
    psScript = ReplaceAll(psScript, L"__BATCH_ZIP_NAME__", L"PrtEasyServer-Batch.zip");
    psScript = ReplaceAll(psScript, L"__INSTALLER_MULTI_TITLE__", escapePsLiteral(localizer.Get(L"installer_multi_title")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_MULTI_BODY__", escapePsLiteral(localizer.Get(L"installer_multi_body")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_MULTI_FAIL__", escapePsLiteral(localizer.Get(L"installer_multi_fail")));
    psScript = ReplaceAll(psScript, L"__INSTALLER_ERROR_CREATE_PORT__", escapePsLiteral(localizer.Get(L"installer_error_create_port")));

    std::wostringstream batch;
    batch << L"@echo off\r\n";
    // Same console-codepage rationale as the single-printer installer: the
    // embedded PowerShell payload is UTF-8, so switch the console first.
    batch << L"chcp 65001 >nul\r\n";
    batch << L"rem " << kAppDisplayName << L" batch installer\r\n";
    batch << L"setlocal\r\n\r\n";
    batch << L"set \"SCRIPT_DIR=%~dp0\"\r\n";
    batch << L"set \"SELF=%~f0\"\r\n";
    batch << L"set \"PS1OUT=%TEMP%\\PrtEasyServer_Batch_%RANDOM%_%RANDOM%.ps1\"\r\n\r\n";
    // Self-elevation: printer/port installation requires administrator
    // rights; relaunch this same script through the UAC prompt when needed.
    batch << L"net session >nul 2>&1\r\n";
    batch << L"if not \"%errorlevel%\"==\"0\" (\r\n";
    batch << L"    echo " << localizer.Get(L"installer_request_admin") << L"\r\n";
    batch << L"    powershell.exe -NoProfile -Command \"Start-Process -FilePath '%SELF%' -Verb RunAs\"\r\n";
    batch << L"    if errorlevel 1 (\r\n";
    batch << L"        echo " << localizer.Get(L"installer_elevation_cancelled") << L"\r\n";
    batch << L"        pause\r\n";
    batch << L"    )\r\n";
    batch << L"    exit /b 0\r\n";
    batch << L")\r\n\r\n";
    batch << L"powershell.exe -NoProfile -ExecutionPolicy Bypass -Command \"$prefix = '#PS1# '; $lines = [System.IO.File]::ReadAllLines($env:SELF, [System.Text.Encoding]::UTF8); $ps = foreach ($line in $lines) { if ($line.StartsWith($prefix)) { $line.Substring($prefix.Length) } }; $utf8Bom = New-Object System.Text.UTF8Encoding -ArgumentList $true; [System.IO.File]::WriteAllLines($env:PS1OUT, [string[]]$ps, $utf8Bom)\"\r\n";
    batch << L"if errorlevel 1 (\r\n";
    batch << L"    echo " << localizer.Get(L"installer_extract_script_failed") << L"\r\n";
    batch << L"    pause\r\n";
    batch << L"    exit /b 1\r\n";
    batch << L")\r\n\r\n";
    batch << L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"%PS1OUT%\"\r\n";
    batch << L"set \"ERR=%ERRORLEVEL%\"\r\n\r\n";
    batch << L"del \"%PS1OUT%\" >nul 2>nul\r\n\r\n";
    batch << L"if not \"%ERR%\"==\"0\" (\r\n";
    batch << L"    echo " << localizer.Get(L"installer_batch_failed") << L"\r\n";
    batch << L"    pause\r\n";
    batch << L"    exit /b %ERR%\r\n";
    batch << L")\r\n\r\n";
    batch << L"endlocal\r\n";
    batch << L"exit /b 0\r\n\r\n";
    batch << L"# POWERSHELL_START - plain UTF-8 PowerShell lines follow\r\n";

    std::wistringstream lines(psScript);
    std::wstring line;
    while (std::getline(lines, line)) {
        if (!line.empty() && line.back() == L'\r') {
            line.pop_back();
        }
        batch << L"#PS1# " << line << L"\r\n";
    }

    return batch.str();
}

std::string PrinterServer::RenderWebPage() const {
    const AppConfig config = GetConfigCopy();
    LocalizationManager localizer;
    localizer.Initialize(config.language);

    const std::vector<WebPrinterEntry> entries = BuildWebEntries();
    const bool traditionalChinese = (localizer.GetCurrentLanguage() == L"tw");
    const bool simplifiedChinese = (localizer.GetCurrentLanguage() == L"zh-cn");
    const std::string htmlLang = traditionalChinese ? "zh-Hant" : (simplifiedChinese ? "zh-Hans" : "en");
    const std::wstring hostNameWide = GetComputerNameShort();
    const std::wstring activeNameWide = GetActiveComputerNameShort();
    // A rename that has not been activated by a reboot yet: the configured
    // name (registry / Windows Settings) differs from the active one. The
    // page shows the new name, but clients cannot resolve it until restart.
    const bool renamePending = ToLowerCopy(hostNameWide) != ToLowerCopy(activeNameWide);
    const std::wstring hostIpWide = GetLocalIPv4Address();
    const int webPort = GetWebPort();
    const std::wstring webEntryWide = webPort == 80 ? hostIpWide : (hostIpWide + L":" + std::to_wstring(webPort));
    const std::string hostName = HtmlEscape(WideToUtf8(hostNameWide));
    const std::string hostIp = HtmlEscape(WideToUtf8(hostIpWide));
    const std::string webEntry = HtmlEscape(WideToUtf8(webEntryWide));
    const std::string pageTitle = HtmlEscape(WideToUtf8(localizer.Get(L"web_title")));
    const std::string eyebrow = HtmlEscape(WideToUtf8(localizer.Get(L"web_eyebrow")));
    const std::string heading = HtmlEscape(WideToUtf8(localizer.Get(L"web_heading")));
    const std::string introServerPrefix = HtmlEscape(WideToUtf8(localizer.Get(L"web_intro_server_prefix")));
    const std::string introServerSuffix = HtmlEscape(WideToUtf8(localizer.Get(L"web_intro_server_suffix")));
    const std::string introDownload = HtmlEscape(WideToUtf8(localizer.Get(L"web_intro_download")));
    const std::string introFolder = HtmlEscape(WideToUtf8(localizer.Get(L"web_intro_folder")));
    const std::string manualPrefix = HtmlEscape(WideToUtf8(localizer.Get(L"web_manual_prefix")));
    const std::string manualOr = HtmlEscape(WideToUtf8(localizer.Get(L"web_manual_or")));
    const std::string manualRecommend = HtmlEscape(WideToUtf8(localizer.Get(L"web_manual_recommend")));
    const std::string accessLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_access_url")));
    const std::string serverHostLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_server_host")));
    const std::string countLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_available_count")));
    const std::string rawPortLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_raw_port")));
    const std::string downloadSetupLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_download_setup")));
    const std::string downloadDriverLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_download_driver")));
    const std::string batchHeading = HtmlEscape(WideToUtf8(localizer.Get(L"web_batch_heading")));
    const std::string batchHint = HtmlEscape(WideToUtf8(localizer.Get(L"web_batch_hint")));
    const std::string selectAllLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_select_all")));
    const std::wstring batchSelectedTemplate = localizer.Get(L"web_batch_selected");
    const std::string batchDownloadSetupLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_batch_download_setup")));
    const std::string batchDownloadDriverLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_batch_download_driver")));
    const std::string footerNote = HtmlEscape(WideToUtf8(localizer.Get(L"web_footer_note")));
    const std::string emptyTitle = HtmlEscape(WideToUtf8(localizer.Get(L"web_empty_title")));
    const std::string emptyBody = HtmlEscape(WideToUtf8(localizer.Get(L"web_empty_body")));
    const std::string apiHeading = HtmlEscape(WideToUtf8(localizer.Get(L"web_api_heading")));
    const std::string apiBody = HtmlEscape(WideToUtf8(localizer.Get(L"web_api_body")));
    const std::string apiExampleLabel = HtmlEscape(WideToUtf8(localizer.Get(L"web_api_example")));
    const std::string apiList = HtmlEscape(WideToUtf8(localizer.Get(L"web_api_list")));

    std::ostringstream cards;
    if (entries.empty()) {
        cards << "<section class=\"card\"><h2>" << emptyTitle << "</h2><p>" << emptyBody << "</p></section>";
    } else {
        for (const WebPrinterEntry& entry : entries) {
            const std::wstring badgeText = FormatString(localizer.Get(L"web_printer_badge").c_str(), entry.index);
            cards << "<section class=\"card\">";
            cards << "<div class=\"badge\"><label class=\"pick\"><input type=\"checkbox\" class=\"pick-check\" value=\"" << entry.index << "\" checked><span>" << HtmlEscape(WideToUtf8(badgeText)) << "</span></label></div>";
            cards << "<h2>" << HtmlEscape(WideToUtf8(entry.printerName)) << "</h2>";
            cards << "<p class=\"raw-line\"><strong>" << rawPortLabel << ":</strong> <span class=\"pill-inline\">" << entry.port << "</span></p>";
            if (entry.captClass) {
                cards << "<p style=\"margin:10px 0 0;padding:8px 10px;background:#fff7e6;border:1px solid #f0d9a6;border-radius:6px;font-size:13px;line-height:1.5;color:#8a4b00;\">"
                      << HtmlEscape(WideToUtf8(localizer.Get(L"web_capt_note"))) << "</p>";
            }
            cards << "<div class=\"actions\">";
            cards << "<a class=\"button-link\" href=\"/download/" << entry.index << ".bat\">" << downloadSetupLabel << "</a>";
            cards << "<a class=\"button-link secondary\" href=\"/driver/" << entry.index << ".zip\">" << downloadDriverLabel << "</a>";
            cards << "</div></section>";
        }
    }

    // The example uses the first printer so the snippet is directly usable.
    std::string apiExample;
    if (!entries.empty()) {
        apiExample = "curl -X POST --data-binary @document.pdf \"" + webEntry +
                     "/api/print?printer=" + UrlEncode(WideToUtf8(entries.front().printerName)) + "\"";
    }

    std::ostringstream html;
    html << "<!DOCTYPE html><html lang=\"" << htmlLang << "\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">";
    html << "<title>" << pageTitle << "</title>";
    html << "<style>"
            "body{margin:0;font-family:'Segoe UI',Arial,sans-serif;color:#173127;background:linear-gradient(150deg,#eff7ea,#f7fbff);}"
            ".page{max-width:1120px;margin:0 auto;padding:16px 0 28px;}"
            ".hero,.card{background:rgba(255,255,255,.94);border:1px solid #d7e1d4;border-radius:24px;box-shadow:0 16px 40px rgba(21,54,39,.12);}"
            ".hero{padding:28px 30px 26px;margin-bottom:26px;}"
            ".hero h1{margin:18px 0 18px;font-size:58px;line-height:1.08;letter-spacing:.01em;}"
            ".hero p{margin:0 0 12px;color:#527060;line-height:1.9;font-size:16px;}"
            ".pill-inline,.summary-pill,.badge{display:inline-flex;align-items:center;padding:6px 14px;border-radius:999px;background:rgba(45,133,89,.10);border:1px solid #cfe0d2;color:#14533d;}"
            ".badge{font-weight:700;margin-bottom:10px;}"
            ".summary-row{display:flex;flex-wrap:wrap;gap:10px;margin-top:18px;}"
            ".summary-pill{background:rgba(255,255,255,.92);box-shadow:0 6px 14px rgba(21,54,39,.08);color:#234c39;}"
            ".grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(320px,1fr));gap:18px;}"
            ".code{background:#10261c;color:#d8f0e2;border-radius:14px;padding:14px 16px;overflow-x:auto;font-family:Consolas,'Courier New',monospace;font-size:13.5px;line-height:1.7;white-space:pre-wrap;word-break:break-all;}"
            ".card{padding:22px 22px 20px;}"
            ".card h2{margin:8px 0 14px;font-size:26px;line-height:1.3;}"
            ".card p{margin:0;color:#234c39;font-size:16px;line-height:1.8;}"
            ".raw-line{margin-top:8px;}"
            "a{color:#0f6c8b;}"
            ".button-link{display:flex;justify-content:center;align-items:center;text-decoration:none;font-weight:700;padding:14px 16px;border-radius:14px;background:#267848;color:#fff;box-sizing:border-box;}"
            ".button-link.secondary{background:#4ca067;}"
            ".button-link.disabled{opacity:.45;pointer-events:none;}"
            ".actions{display:grid;gap:10px;margin-top:16px;}"
            ".batch-actions{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-top:14px;}"
            ".pick{display:inline-flex;align-items:center;gap:6px;cursor:pointer;font-weight:700;}"
            ".pick input,.pick-all input{width:17px;height:17px;accent-color:#267848;cursor:pointer;}"
            ".pick-all{display:inline-flex;align-items:center;gap:8px;cursor:pointer;font-weight:700;color:#14533d;}"
            ".batch-count{color:#527060;font-weight:600;}"
            ".footer{padding:18px 4px 0;color:#4f6d5e;font-size:15px;line-height:1.9;}"
            ".footer p{margin:0 0 4px;}"
            ".footer a{color:#0f6c8b;text-decoration:underline;font-weight:600;}"
            "@media (max-width:720px){.page{padding:12px 12px 24px;}.hero{padding:22px 20px;}.hero h1{font-size:40px;}.grid{grid-template-columns:1fr;}.batch-actions{grid-template-columns:1fr;}}"
            "</style></head><body><main class=\"page\">";
    html << "<section class=\"hero\"><div class=\"badge\">" << eyebrow << "</div><h1>" << heading << "</h1>";
    html << "<p>" << introServerPrefix << " <span class=\"pill-inline\">" << hostName << "</span> " << introServerSuffix << "</p>";
    html << "<p>" << introDownload << "</p>";
    html << "<p>" << introFolder << "</p>";
    html << "<p>" << manualPrefix << " <span class=\"pill-inline\">" << hostName << "</span> " << manualOr << " <span class=\"pill-inline\">" << hostIp << "</span></p>";
    html << "<p>" << manualRecommend << "</p>";
    if (renamePending) {
        html << "<p>" << HtmlEscape(WideToUtf8(localizer.Get(L"web_rename_pending"))) << "</p>";
    }
    html << "<div class=\"summary-row\">";
    html << "<span class=\"summary-pill\">" << serverHostLabel << ": " << hostName << "</span>";
    html << "<span class=\"summary-pill\">" << accessLabel << ": " << webEntry << "</span>";
    html << "<span class=\"summary-pill\">" << countLabel << ": " << entries.size() << "</span>";
    html << "</div>";
    html << "<div style=\"margin-top:16px;\"><a class=\"button-link\" style=\"display:inline-flex;\" href=\"/scan\">"
         << HtmlEscape(WideToUtf8(localizer.Get(L"web_scan_link"))) << "</a></div>";
    html << "<div style=\"margin-top:10px;\"><a class=\"button-link secondary\" style=\"display:inline-flex;\" href=\"/update\">"
         << HtmlEscape(WideToUtf8(localizer.Get(L"web_update_link"))) << "</a></div>";
    html << "</section>";
    if (!entries.empty()) {
        // Batch download bar: tick printers (or select all), grab one BAT and
        // one merged driver ZIP, and the client installs every selected
        // printer in one go.
        html << "<section class=\"card\" style=\"margin-bottom:18px\">";
        html << "<h2>" << batchHeading << "</h2>";
        html << "<p>" << batchHint << "</p>";
        html << "<div class=\"batch-actions\">";
        html << "<a class=\"button-link\" id=\"batch-bat\" href=\"#\">" << batchDownloadSetupLabel << "</a>";
        html << "<a class=\"button-link secondary\" id=\"batch-driver\" href=\"#\">" << batchDownloadDriverLabel << "</a>";
        html << "</div>";
        html << "<p style=\"margin-top:12px;display:flex;align-items:center;gap:14px;flex-wrap:wrap;\">"
             << "<label class=\"pick-all\"><input type=\"checkbox\" id=\"select-all\" checked><span>" << selectAllLabel << "</span></label>"
             << "<span class=\"batch-count\" id=\"batch-count\"></span></p>";
        html << "</section>";
    }
    html << "<section class=\"grid\">" << cards.str() << "</section>";
    if (!entries.empty()) {
        html << "<section class=\"card\" style=\"margin-top:18px\">";
        html << "<h2>" << apiHeading << "</h2>";
        html << "<p>" << apiBody << "</p>";
        html << "<p><strong>" << apiExampleLabel << "</strong></p>";
        html << "<pre class=\"code\">" << apiExample << "</pre>";
        html << "<p>" << apiList << "</p>";
        html << "</section>";
    }
    html << "<section class=\"footer\">";
    html << "<p>" << footerNote << "</p>";
    html << "</section>";
    if (!entries.empty()) {
        // The wiring script must run AFTER the printer cards exist: an inline
        // <script> executes the moment the parser reaches it, and any element
        // below it would not be in the DOM yet (querySelectorAll would return
        // an empty, permanently dead set). Emitting it at the end of <body>
        // guarantees every checkbox/button above is already parsed.
        html << "<script>"
             << "(function(){"
             << "var boxes=document.querySelectorAll('input.pick-check');"
             << "var all=document.getElementById('select-all');"
             << "var bat=document.getElementById('batch-bat');"
             << "var drv=document.getElementById('batch-driver');"
             << "var count=document.getElementById('batch-count');"
             << "var tpl=\"" << ReplaceAll(WideToUtf8(JsonEscape(batchSelectedTemplate)), "<", "\\u003c") << "\";"
             << "function ids(){var a=[];boxes.forEach(function(b){if(b.checked)a.push(b.value);});return a.join(',');}"
             << "function refresh(){"
             << "var v=ids();var n=0;boxes.forEach(function(b){if(b.checked)n++;});"
             << "if(count)count.textContent=tpl.replace('{0}',n);"
             << "if(v===''){bat.classList.add('disabled');drv.classList.add('disabled');bat.removeAttribute('href');drv.removeAttribute('href');}"
             << "else{bat.href='/download/batch/'+v+'.bat';drv.href='/driver/batch/'+v+'.zip';bat.classList.remove('disabled');drv.classList.remove('disabled');}"
             << "if(all){all.checked=(n===boxes.length);all.indeterminate=(n>0&&n<boxes.length);}"
             << "}"
             << "boxes.forEach(function(b){b.addEventListener('change',refresh);});"
             << "all.addEventListener('change',function(){boxes.forEach(function(b){b.checked=all.checked;});refresh();});"
             << "refresh();"
             << "})();"
             << "</script>";
    }
    html << "</main></body></html>";
    return html.str();
}

std::string PrinterServer::RenderScanPage() const {
    const AppConfig config = GetConfigCopy();
    LocalizationManager localizer;
    localizer.Initialize(config.language);
    const bool traditionalChinese = (localizer.GetCurrentLanguage() == L"tw");
    const bool simplifiedChinese = (localizer.GetCurrentLanguage() == L"zh-cn");
    const std::string htmlLang = traditionalChinese ? "zh-Hant" : (simplifiedChinese ? "zh-Hans" : "en");

    std::wstring scanError;
    const std::vector<ScannerDevice> scanners = EnumerateScanners(&scanError);
    const bool hasScanners = !scanners.empty();
    if (!hasScanners) {
        Log(L"Scan page: no scanners found" + (scanError.empty() ? std::wstring(L".") : (L", reason: " + scanError)));
    }

    // Hard-coded trilingual strings (this page is small enough to keep its
    // strings inline instead of extending the localisation table).
    const auto T = [&](const char* en, const wchar_t* zh) -> std::string {
        if (simplifiedChinese || traditionalChinese) return WideToUtf8(zh);
        return en;
    };
    const std::string title = T("Scan", L"扫描");
    const std::string heading = T("Network Scan", L"网络扫描");
    const std::string eyebrow = T("PrtEasyServer", L"PrtEasyServer");
    const std::string intro = T(
        "Drive the scanner attached to this computer from any device on the network.",
        L"从局域网内任意设备驱动连接在本机上的扫描仪。");
    const std::string scannerLabel = T("Scanner", L"扫描仪");
    const std::string noScanner = T(
        "No scanner detected. Connect a scanner (or multifunction printer) to this computer and install its driver first.",
        L"未检测到扫描仪。请先将扫描仪（或多功能打印机）连接到本机并安装驱动。");
    const std::string dpiLabel = T("Resolution", L"分辨率");
    const std::string colorLabel = T("Color mode", L"颜色模式");
    const std::string colorOpt0 = T("Color", L"彩色");
    const std::string colorOpt1 = T("Grayscale", L"灰度");
    const std::string colorOpt2 = T("Black & white", L"黑白");
    const std::string duplexLabel = T("Use document feeder (ADF)", L"使用进纸器 (ADF)");
    const std::string scanBtn = T("Start scan", L"开始扫描");
    const std::string scanningText = T("Scanning…", L"扫描中…");
    const std::string downloadHint = T(
        "When the scan completes it downloads automatically.",
        L"扫描完成后会自动下载。");
    const std::string errorPrefix = T("Scan failed", L"扫描失败");
    const std::string backLink = T("Back to printers", L"返回打印机列表");
    const std::string tokenNote = T(
        "The scan API shares the print API token (X-Print-Token) when one is set.",
        L"扫描接口与打印接口共用令牌（X-Print-Token，若已设置）。");

    std::ostringstream html;
    html << "<!DOCTYPE html><html lang=\"" << htmlLang << "\"><head><meta charset=\"utf-8\">"
         << "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
         << "<title>" << title << "</title><style>"
            "body{margin:0;font-family:'Segoe UI',Arial,sans-serif;color:#173127;background:linear-gradient(150deg,#eff7ea,#f7fbff);}"
            ".page{max-width:760px;margin:0 auto;padding:16px 0 28px;}"
            ".hero,.card{background:rgba(255,255,255,.94);border:1px solid #d7e1d4;border-radius:24px;box-shadow:0 16px 40px rgba(21,54,39,.12);}"
            ".hero{padding:28px 30px 26px;margin-bottom:22px;}"
            ".hero h1{margin:16px 0 12px;font-size:42px;line-height:1.1;}"
            ".hero p{margin:0;color:#527060;line-height:1.8;font-size:16px;}"
            ".card{padding:22px 24px;}"
            "label{display:block;font-weight:700;color:#14533d;margin:18px 0 6px;font-size:15px;}"
            "select,input[type=number]{width:100%;padding:11px 12px;border:1px solid #c9d8cd;border-radius:10px;font-size:15px;color:#173127;background:#fff;box-sizing:border-box;}"
            ".row{display:flex;gap:16px;flex-wrap:wrap;}"
            ".row>div{flex:1;min-width:140px;}"
            ".check{display:flex;align-items:center;gap:8px;margin-top:18px;font-weight:600;color:#234c39;}"
            ".check input{width:17px;height:17px;accent-color:#267848;}"
            ".button-link{display:flex;justify-content:center;align-items:center;text-decoration:none;font-weight:700;padding:14px 16px;border-radius:14px;background:#267848;color:#fff;box-sizing:border-box;border:none;width:100%;font-size:16px;cursor:pointer;margin-top:20px;}"
            ".button-link:disabled{opacity:.5;cursor:not-allowed;}"
            ".status{margin-top:14px;font-size:15px;color:#527060;min-height:22px;}"
            ".status.err{color:#b32d2d;}"
            ".back{margin-top:18px;}"
            "a{color:#0f6c8b;}"
            ".note{margin-top:14px;font-size:13px;color:#527060;line-height:1.7;}"
            "@media (max-width:720px){.page{padding:12px;}.hero h1{font-size:34px;}}"
            "</style></head><body><main class=\"page\">";

    html << "<section class=\"hero\"><div class=\"badge\" style=\"display:inline-flex;padding:6px 14px;border-radius:999px;background:rgba(45,133,89,.10);border:1px solid #cfe0d2;color:#14533d;font-weight:700;\">"
         << eyebrow << "</div><h1>" << heading << "</h1><p>" << intro << "</p></section>";

    html << "<section class=\"card\">";
    if (!hasScanners) {
        html << "<p style=\"color:#527060;line-height:1.8;\">" << noScanner << "</p>";
        if (!scanError.empty()) {
            html << "<p class=\"note\">" << HtmlEscape(WideToUtf8(scanError)) << "</p>";
        }
    } else {
        html << "<label>" << scannerLabel << "</label><select id=\"scanner\">";
        for (const ScannerDevice& device : scanners) {
            html << "<option value=\"" << HtmlEscape(WideToUtf8(device.id)) << "\">"
                 << HtmlEscape(WideToUtf8(device.name)) << "</option>";
        }
        html << "</select>";

        html << "<div class=\"row\">";
        html << "<div><label>" << dpiLabel << "</label><select id=\"dpi\">"
             << "<option value=\"150\">150</option><option value=\"300\" selected>300</option>"
             << "<option value=\"600\">600</option></select></div>";
        html << "<div><label>" << colorLabel << "</label><select id=\"color\">"
             << "<option value=\"0\" selected>" << colorOpt0 << "</option>"
             << "<option value=\"1\">" << colorOpt1 << "</option>"
             << "<option value=\"2\">" << colorOpt2 << "</option></select></div>";
        html << "</div>";

        html << "<label class=\"check\"><input type=\"checkbox\" id=\"duplex\"><span>" << duplexLabel << "</span></label>";

        html << "<button class=\"button-link\" id=\"scan-btn\">" << scanBtn << "</button>";
        html << "<div class=\"status\" id=\"status\"></div>";
        html << "<div class=\"note\">" << downloadHint << "</div>";
    }
    html << "<div class=\"note\">" << tokenNote << "</div>";
    html << "<div class=\"back\"><a href=\"/\">← " << backLink << "</a></div>";
    html << "</section>";

    if (hasScanners) {
        html << "<script>"
             << "(function(){"
             << "var btn=document.getElementById('scan-btn');"
             << "var st=document.getElementById('status');"
             << "btn.addEventListener('click',function(){"
             << "var dev=document.getElementById('scanner').value;"
             << "var dpi=document.getElementById('dpi').value;"
             << "var color=document.getElementById('color').value;"
             << "var dup=document.getElementById('duplex').checked?'1':'0';"
             << "btn.disabled=true;st.className='status';st.textContent=\"" << scanningText << "\";"
             << "var url='/api/scan?device='+encodeURIComponent(dev)+'&dpi='+dpi+'&color='+color+'&duplex='+dup;"
             << "fetch(url,{method:'POST'}).then(function(r){"
             << "if(!r.ok){return r.text().then(function(t){throw new Error(t);});}"
             << "var ct=r.headers.get('Content-Type')||'image/jpeg';"
             << "return r.blob().then(function(b){return {b:b,ct:ct};});"
             << "}).then(function(o){"
             << "var a=document.createElement('a');a.href=URL.createObjectURL(o.b);"
             << "a.download=(o.ct.indexOf('pdf')>=0)?'scan.pdf':'scan.jpg';document.body.appendChild(a);a.click();a.remove();"
             << "st.textContent=\"" << downloadHint << "\";btn.disabled=false;"
             << "}).catch(function(e){"
             << "st.className='status err';st.textContent=\"" << errorPrefix << ": \"+e.message;btn.disabled=false;"
             << "});"
             << "});"
             << "})();"
             << "</script>";
    }

    html << "</main></body></html>";
    return html.str();
}

std::string PrinterServer::RenderUpdatePage() const {
    const AppConfig config = GetConfigCopy();
    LocalizationManager localizer;
    localizer.Initialize(config.language);
    const bool traditionalChinese = (localizer.GetCurrentLanguage() == L"tw");
    const bool simplifiedChinese = (localizer.GetCurrentLanguage() == L"zh-cn");
    const std::string htmlLang = traditionalChinese ? "zh-Hant" : (simplifiedChinese ? "zh-Hans" : "en");

    // Hard-coded trilingual strings, same approach as the scan page.
    const auto T = [&](const char* en, const wchar_t* zh) -> std::string {
        if (simplifiedChinese || traditionalChinese) return WideToUtf8(zh);
        return en;
    };
    const std::string title = T("Update", L"更新");
    const std::string heading = T("Software Update", L"软件更新");
    const std::string eyebrow = T("PrtEasyServer", L"PrtEasyServer");
    const std::string intro = T(
        "Check GitHub Releases for a newer version of PrtEasyServer.",
        L"检查 GitHub Releases 上是否有更新版本的 PrtEasyServer。");
    const std::string currentLabel = T("Current version", L"当前版本");
    const std::string latestLabel = T("Latest release", L"最新版本");
    const std::string checkBtn = T("Check for updates", L"检查更新");
    const std::string checkingText = T("Checking…", L"检查中…");
    const std::string applyBtn = T("Download and install (restarts the app)", L"下载并安装（完成后自动重启）");
    const std::string installingText = T("Update downloaded. The server will exit and restart automatically…",
                                         L"更新包已下载，服务即将退出并自动重启…");
    const std::string upToDate = T("Already the latest version.", L"已是最新版本。");
    const std::string checkFailedPrefix = T("Check failed", L"检查失败");
    const std::string applyFailedPrefix = T("Update failed", L"更新失败");
    const std::string backLink = T("Back to printers", L"返回打印机列表");

    std::ostringstream html;
    html << "<!DOCTYPE html><html lang=\"" << htmlLang << "\"><head><meta charset=\"utf-8\">"
         << "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
         << "<title>" << title << "</title><style>"
            "body{margin:0;font-family:'Segoe UI',Arial,sans-serif;color:#173127;background:linear-gradient(150deg,#eff7ea,#f7fbff);}"
            ".page{max-width:640px;margin:0 auto;padding:16px 0 28px;}"
            ".hero,.card{background:rgba(255,255,255,.94);border:1px solid #d7e1d4;border-radius:24px;box-shadow:0 16px 40px rgba(21,54,39,.12);}"
            ".hero{padding:28px 30px 26px;margin-bottom:22px;}"
            ".hero h1{margin:16px 0 12px;font-size:42px;line-height:1.1;}"
            ".hero p{margin:0;color:#527060;line-height:1.8;font-size:16px;}"
            ".card{padding:22px 24px;}"
            ".verline{display:flex;justify-content:space-between;gap:12px;font-size:16px;padding:10px 0;border-bottom:1px solid #e4ece5;}"
            ".verline:last-of-type{border-bottom:none;}"
            ".verline .k{color:#527060;}"
            ".verline .v{font-weight:700;color:#14533d;}"
            ".button-link{display:flex;justify-content:center;align-items:center;text-decoration:none;font-weight:700;padding:14px 16px;border-radius:14px;background:#267848;color:#fff;box-sizing:border-box;border:none;width:100%;font-size:16px;cursor:pointer;margin-top:20px;}"
            ".button-link.secondary{background:#3f7d5e;}"
            ".button-link:disabled{opacity:.5;cursor:not-allowed;}"
            ".status{margin-top:14px;font-size:15px;color:#527060;min-height:22px;line-height:1.7;}"
            ".status.err{color:#b32d2d;}"
            ".back{margin-top:18px;}"
            "a{color:#0f6c8b;}"
            "@media (max-width:720px){.page{padding:12px;}.hero h1{font-size:34px;}}"
            "</style></head><body><main class=\"page\">";

    html << "<section class=\"hero\"><div class=\"badge\" style=\"display:inline-flex;padding:6px 14px;border-radius:999px;background:rgba(45,133,89,.10);border:1px solid #cfe0d2;color:#14533d;font-weight:700;\">"
         << eyebrow << "</div><h1>" << heading << "</h1><p>" << intro << "</p></section>";

    html << "<section class=\"card\">";
    html << "<div class=\"verline\"><span class=\"k\">" << currentLabel << "</span><span class=\"v\" id=\"cur\">"
         << HtmlEscape(WideToUtf8(kAppVersion)) << "</span></div>";
    html << "<div class=\"verline\"><span class=\"k\">" << latestLabel << "</span><span class=\"v\" id=\"latest\">-</span></div>";
    html << "<button class=\"button-link\" id=\"check-btn\">" << checkBtn << "</button>";
    html << "<button class=\"button-link secondary\" id=\"apply-btn\" style=\"display:none;\">" << applyBtn << "</button>";
    html << "<div class=\"status\" id=\"status\"></div>";
    html << "<div class=\"back\"><a href=\"/\">← " << backLink << "</a></div>";
    html << "</section>";

    html << "<script>"
         << "(function(){"
         << "var checkBtn=document.getElementById('check-btn');"
         << "var applyBtn=document.getElementById('apply-btn');"
         << "var st=document.getElementById('status');"
         << "var latest=document.getElementById('latest');"
         << "function doCheck(){"
         << "checkBtn.disabled=true;st.className='status';st.textContent=\"" << checkingText << "\";"
         << "fetch('/api/update/check').then(function(r){return r.json();}).then(function(j){"
         << "checkBtn.disabled=false;latest.textContent=j.latest||'-';"
         << "if(!j.ok){st.className='status err';st.textContent=\"" << checkFailedPrefix << ": \"+(j.error||'');return;}"
         << "if(j.updateAvailable){applyBtn.style.display='flex';st.textContent='';}"
         << "else{applyBtn.style.display='none';st.textContent=\"" << upToDate << "\";}"
         << "}).catch(function(e){checkBtn.disabled=false;st.className='status err';"
         << "st.textContent=\"" << checkFailedPrefix << ": \"+e.message;});"
         << "}"
         << "checkBtn.addEventListener('click',doCheck);"
         << "applyBtn.addEventListener('click',function(){"
         << "applyBtn.disabled=true;st.className='status';st.textContent=\"" << installingText << "\";"
         << "fetch('/api/update/apply',{method:'POST'}).then(function(r){"
         << "if(!r.ok){return r.text().then(function(t){throw new Error(t);});}"
         << "st.textContent=\"" << installingText << "\";"
         << "}).catch(function(e){applyBtn.disabled=false;st.className='status err';"
         << "st.textContent=\"" << applyFailedPrefix << ": \"+e.message;});"
         << "});"
         << "})();"
         << "</script>";

    html << "</main></body></html>";
    return html.str();
}

bool PrinterServer::TestConnection(const std::wstring& host, int port, const std::string* payload, std::wstring* resultLog) {
    addrinfoW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    addrinfoW* results = nullptr;
    const std::wstring portText = std::to_wstring(port);
    if (::GetAddrInfoW(host.c_str(), portText.c_str(), &hints, &results) != 0) {
        if (resultLog) {
            *resultLog = L"DNS or address resolution failed.";
        }
        return false;
    }

    SOCKET client = INVALID_SOCKET;
    bool connected = false;
    for (addrinfoW* item = results; item != nullptr; item = item->ai_next) {
        client = ::socket(item->ai_family, item->ai_socktype, item->ai_protocol);
        if (client == INVALID_SOCKET) {
            continue;
        }
        if (::connect(client, item->ai_addr, static_cast<int>(item->ai_addrlen)) == 0) {
            connected = true;
            break;
        }
        ::closesocket(client);
        client = INVALID_SOCKET;
    }
    ::FreeAddrInfoW(results);

    if (!connected || client == INVALID_SOCKET) {
        if (resultLog) {
            *resultLog = L"Connection failed.";
        }
        return false;
    }

    if (payload != nullptr && !payload->empty()) {
        if (!SendAll(client, payload->data(), payload->size())) {
            ::closesocket(client);
            if (resultLog) {
                *resultLog = L"Connected, but sending data failed.";
            }
            return false;
        }
        if (resultLog) {
            *resultLog = FormatString(L"Connected and sent %u bytes.", static_cast<unsigned int>(payload->size()));
        }
    } else if (resultLog) {
        *resultLog = L"TCP connection successful.";
    }

    ::closesocket(client);
    return true;
}

bool PrinterServer::AddToStartup(std::wstring* message) const {
    HKEY keyHandle = nullptr;
    const LONG status = ::RegOpenKeyExW(HKEY_CURRENT_USER,
                                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                                        0,
                                        KEY_SET_VALUE,
                                        &keyHandle);
    if (status != ERROR_SUCCESS) {
        if (message) {
            *message = L"Unable to open the Run registry key.";
        }
        return false;
    }

    const std::wstring command = L"\"" + GetExecutablePath() + L"\" --autostart";
    for (const std::wstring& valueName : GetStartupValueNames()) {
        if (valueName != kStartupValueName) {
            ::RegDeleteValueW(keyHandle, valueName.c_str());
        }
    }

    const LONG writeStatus = ::RegSetValueExW(keyHandle,
                                              kStartupValueName,
                                              0,
                                              REG_SZ,
                                              reinterpret_cast<const BYTE*>(command.c_str()),
                                              static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
    ::RegCloseKey(keyHandle);

    if (writeStatus == ERROR_SUCCESS) {
        if (message) {
            *message = L"Startup entry added.";
        }
        return true;
    }

    if (message) {
        *message = L"Failed to save the startup entry.";
    }
    return false;
}

bool PrinterServer::RemoveFromStartup(std::wstring* message) const {
    HKEY keyHandle = nullptr;
    const LONG status = ::RegOpenKeyExW(HKEY_CURRENT_USER,
                                        L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                                        0,
                                        KEY_SET_VALUE,
                                        &keyHandle);
    if (status != ERROR_SUCCESS) {
        if (message) {
            *message = L"Unable to open the Run registry key.";
        }
        return false;
    }

    LONG deleteStatus = ERROR_FILE_NOT_FOUND;
    for (const std::wstring& valueName : GetStartupValueNames()) {
        const LONG result = ::RegDeleteValueW(keyHandle, valueName.c_str());
        if (result == ERROR_SUCCESS) {
            deleteStatus = ERROR_SUCCESS;
        } else if (deleteStatus == ERROR_FILE_NOT_FOUND) {
            deleteStatus = result;
        }
    }
    ::RegCloseKey(keyHandle);

    if (deleteStatus == ERROR_SUCCESS || deleteStatus == ERROR_FILE_NOT_FOUND) {
        if (message) {
            *message = L"Startup entry removed.";
        }
        return true;
    }

    if (message) {
        *message = L"Failed to remove the startup entry.";
    }
    return false;
}

bool PrinterServer::IsStartupEnabled(std::wstring* commandLine) const {
    for (const std::wstring& valueName : GetStartupValueNames()) {
        const std::wstring value = GetRegistryStringValue(HKEY_CURRENT_USER,
                                                          L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                                                          valueName);
        if (!Trim(value).empty()) {
            if (commandLine) {
                *commandLine = value;
            }
            return true;
        }
    }
    if (commandLine) {
        commandLine->clear();
    }
    return false;
}
