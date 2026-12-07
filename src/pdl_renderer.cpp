#include "pdl_renderer.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>

namespace {

// Details of the most recent rasterisation on this thread, surfaced through
// GetLastPdlDiagnostics() so the caller can log what the engine actually did
// (engine path, exit code, elapsed time, page counts).
thread_local std::wstring g_lastDiagnostics;

void AppendDiag(const std::wstring& text) {
    if (!g_lastDiagnostics.empty()) g_lastDiagnostics += L"; ";
    g_lastDiagnostics += text;
}

// ---------------------------------------------------------------------------
// Engine discovery
// ---------------------------------------------------------------------------

struct EngineCandidate {
    std::wstring exePath;
    bool handlesPcl = false;
    bool handlesPostScript = false;
    int priority = 100;  // lower = preferred
};

void ConsiderFile(const std::wstring& fullPath, const std::wstring& lowerName,
                  std::vector<EngineCandidate>* found) {
    if (lowerName.size() < 5) return;
    if (lowerName.compare(lowerName.size() - 4, 4, L".exe") != 0) return;

    EngineCandidate candidate;
    candidate.exePath = fullPath;
    if (lowerName.rfind(L"gpdl", 0) == 0) {
        // The multi-language interpreter handles every language we care about.
        candidate.handlesPcl = true;
        candidate.handlesPostScript = true;
        candidate.priority = 0;
    } else if (lowerName.rfind(L"gswin64c", 0) == 0 ||
               lowerName.rfind(L"gswin32c", 0) == 0) {
        // Ghostscript console build: PostScript and PDF only.
        candidate.handlesPcl = false;
        candidate.handlesPostScript = true;
        candidate.priority = 10;
    } else if (lowerName.rfind(L"gpcl6", 0) == 0) {
        // GhostPCL: PCL5 and PCL-XL only.
        candidate.handlesPcl = true;
        candidate.handlesPostScript = false;
        candidate.priority = 10;
    } else {
        return;
    }
    found->push_back(candidate);
}

void ScanDirectory(const std::wstring& directory, int depth,
                   std::vector<EngineCandidate>* found) {
    if (depth > 3) return;
    WIN32_FIND_DATAW data{};
    const std::wstring pattern = directory + L"\\*";
    HANDLE find = ::FindFirstFileW(pattern.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring name = data.cFileName;
        if (name == L"." || name == L"..") continue;
        const std::wstring fullPath = directory + L"\\" + name;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            ScanDirectory(fullPath, depth + 1, found);
        } else {
            ConsiderFile(fullPath, ToLowerCopy(name), found);
        }
    } while (::FindNextFileW(find, &data) != FALSE);
    ::FindClose(find);
}

std::wstring GetExeDirectory() {
    wchar_t exePath[MAX_PATH] = {};
    const DWORD len = ::GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return L".";
    std::wstring directory(exePath, len);
    const std::size_t slash = directory.find_last_of(L'\\');
    if (slash == std::wstring::npos) return L".";
    return directory.substr(0, slash);
}

void CollectCandidates(std::vector<EngineCandidate>* found) {
    // The engine directory sits either next to the EXE (portable layout) or
    // one level up (build layout: build\PrtEasyServer.exe inside a project
    // root that also holds third_party\).
    const std::wstring exeDir = GetExeDirectory();
    ScanDirectory(exeDir + L"\\third_party\\ghostpdl", 0, found);
    wchar_t canonical[MAX_PATH] = {};
    const std::wstring parentRoot = exeDir + L"\\..\\third_party\\ghostpdl";
    if (::GetFullPathNameW(parentRoot.c_str(), MAX_PATH, canonical, nullptr) != 0) {
        ScanDirectory(canonical, 0, found);
    }

    // Also honour tools installed system-wide and reachable through PATH.
    static const wchar_t* kPathNames[] = {
        L"gpdl.exe", L"gpdl-win64.exe", L"gswin64c.exe", L"gpcl6win64.exe", L"gpcl6.exe",
    };
    for (const wchar_t* name : kPathNames) {
        wchar_t hit[MAX_PATH] = {};
        wchar_t* filePart = nullptr;
        const DWORD len = ::SearchPathW(nullptr, name, nullptr, MAX_PATH, hit, &filePart);
        if (len == 0 || len >= MAX_PATH) continue;
        ConsiderFile(std::wstring(hit, len), ToLowerCopy(name), found);
    }

    std::sort(found->begin(), found->end(),
              [](const EngineCandidate& a, const EngineCandidate& b) {
                  return a.priority < b.priority;
              });
    // The same engine can be reachable through several roots (EXE-side,
    // project root, PATH); drop the duplicate paths so logs stay clean.
    found->erase(std::unique(found->begin(), found->end(),
                             [](const EngineCandidate& a, const EngineCandidate& b) {
                                 return _wcsicmp(a.exePath.c_str(), b.exePath.c_str()) == 0;
                             }),
                 found->end());
}

// Microsoft PS class drivers wrap PostScript in a PJL universal header
// (ESC%-12345X@PJL ...). Sniffing only the leading ESC byte would send such
// jobs to the PCL engine, which rasterises the PostScript source as literal
// text instead of the document. Look inside the wrapper: the wrapped language
// is announced either by "@PJL ENTER LANGUAGE = xxx" or by a "%!PS" marker
// that follows the PJL prologue.
bool PjlWrapperHoldsPostScript(const std::vector<unsigned char>& data) {
    static constexpr size_t kProbeBytes = 4096;
    const size_t limit = std::min(data.size(), kProbeBytes);
    std::string head(reinterpret_cast<const char*>(data.data()), limit);
    std::transform(head.begin(), head.end(), head.begin(),
                   [](unsigned char c) { return static_cast<char>(::toupper(c)); });

    if (head.find("@PJL") == std::string::npos) {
        return false;  // not PJL-wrapped
    }
    const size_t enter = head.find("ENTER LANGUAGE");
    if (enter != std::string::npos) {
        const size_t value = head.find('=', enter);
        if (value != std::string::npos) {
            const std::string lang = head.substr(value + 1, 12);
            if (lang.find("POSTSCRIPT") != std::string::npos ||
                lang.find("PDF") != std::string::npos) {
                return true;
            }
            if (lang.find("PCL") != std::string::npos ||
                lang.find("RESOLUTION") != std::string::npos ||
                lang.find("RPC") != std::string::npos) {
                return false;
            }
        }
    }
    // No explicit ENTER LANGUAGE announcement: fall back to a PostScript
    // header token anywhere in the PJL prologue.
    return head.find("%!PS") != std::string::npos ||
           head.find("%!ADOBE") != std::string::npos;
}

bool PayloadNeedsPcl(const std::vector<unsigned char>& data) {
    // Mirrors the PCL branch of LooksLikeNativePrintLanguage: the first byte
    // is ESC followed by a PCL/PJL command introducer. PostScript wrapped in
    // a PJL header must be excluded — see PjlWrapperHoldsPostScript.
    return data.size() >= 2 && data[0] == 0x1B && !PjlWrapperHoldsPostScript(data);
}

bool PayloadNeedsPostScript(const std::vector<unsigned char>& data) {
    // "%!PS" / "%!Adobe" PostScript header, possibly inside a PJL wrapper.
    if (data.size() >= 3 && data[0] == '%' && data[1] == '!' &&
        (data[2] == 'P' || data[2] == 'A')) {
        return true;
    }
    return data.size() >= 2 && data[0] == 0x1B && PjlWrapperHoldsPostScript(data);
}

bool PickEngine(const std::vector<unsigned char>& data, EngineCandidate* chosen,
                std::wstring* errorText) {
    std::vector<EngineCandidate> found;
    CollectCandidates(&found);

    const bool needPcl = PayloadNeedsPcl(data);
    const bool needPs = PayloadNeedsPostScript(data);

    for (const EngineCandidate& candidate : found) {
        const bool pclOk = !needPcl || candidate.handlesPcl;
        const bool psOk = !needPs || candidate.handlesPostScript;
        if (pclOk && psOk) {
            *chosen = candidate;
            return true;
        }
    }

    if (errorText) {
        *errorText = L"No GhostPDL/Ghostscript engine found for this payload"
                     + (needPcl ? std::wstring(L" (needs PCL)") : std::wstring())
                     + (needPs ? std::wstring(L" (needs PostScript)") : std::wstring())
                     + L". Install gpdl.exe, gpcl6win64.exe or gswin64c.exe into "
                       L"third_party\\ghostpdl\\ or onto PATH.";
        if (!found.empty()) {
            std::wstring foundList = L" Engines found:";
            for (const EngineCandidate& candidate : found) {
                foundList += L" " + candidate.exePath;
                if (candidate.handlesPcl) foundList += L" [PCL]";
                if (candidate.handlesPostScript) foundList += L" [PS]";
            }
            *errorText += foundList;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Process execution
// ---------------------------------------------------------------------------

bool ReadTextHead(const std::wstring& path, std::size_t maxBytes,
                  std::wstring* text) {
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    char buffer[2048] = {};
    DWORD read = 0;
    ::ReadFile(file, buffer, static_cast<DWORD>(std::min<std::size_t>(maxBytes, sizeof(buffer))),
               &read, nullptr);
    ::CloseHandle(file);
    *text = Utf8ToWide(std::string(buffer, read));
    return true;
}

bool RunEngine(const std::wstring& exePath, const std::wstring& arguments,
               const std::wstring& workingDirectory, DWORD timeoutMs,
               DWORD* exitCode, std::wstring* logText, std::wstring* errorText) {
    const std::wstring logPath = workingDirectory + L"\\engine.log";
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE logFile = ::CreateFileW(logPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                                   &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

    std::wstring command = L"\"" + exePath + L"\"" + arguments;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW | STARTF_USESTDHANDLES;
    startup.wShowWindow = SW_HIDE;
    startup.hStdOutput = logFile;
    startup.hStdError = logFile;

    PROCESS_INFORMATION process{};
    const BOOL created = ::CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                                          CREATE_NO_WINDOW, nullptr,
                                          workingDirectory.c_str(), &startup, &process);
    if (logFile != INVALID_HANDLE_VALUE) ::CloseHandle(logFile);
    if (!created) {
        if (errorText) {
            *errorText = L"Could not launch " + exePath + L": " + FormatLastErrorMessage();
        }
        return false;
    }

    const DWORD wait = ::WaitForSingleObject(process.hProcess, timeoutMs);
    if (wait == WAIT_TIMEOUT) {
        ::TerminateProcess(process.hProcess, static_cast<UINT>(-1));
        ::CloseHandle(process.hThread);
        ::CloseHandle(process.hProcess);
        if (errorText) *errorText = L"The GhostPDL engine timed out and was terminated.";
        return false;
    }
    DWORD code = 0;
    ::GetExitCodeProcess(process.hProcess, &code);
    ::CloseHandle(process.hThread);
    ::CloseHandle(process.hProcess);
    if (exitCode) *exitCode = code;

    if (code != 0) {
        std::wstring log;
        ReadTextHead(logPath, 1500, &log);
        if (errorText) {
            *errorText = L"The GhostPDL engine exited with code " +
                         std::to_wstring(code) + L". " + log;
        }
        return false;
    }
    ReadTextHead(logPath, 1500, logText);
    return true;
}

// ---------------------------------------------------------------------------
// BMP page parsing (bmp16m output: 24bpp BI_RGB, bottom-up rows)
// ---------------------------------------------------------------------------

bool ParseBmp24File(const std::wstring& path, RenderPage* page,
                    std::wstring* errorText) {
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (errorText) {
            *errorText = L"Could not open raster page " + path + L": " +
                         FormatLastErrorMessage();
        }
        return false;
    }
    LARGE_INTEGER size{};
    ::GetFileSizeEx(file, &size);
    std::vector<unsigned char> bytes;
    if (size.QuadPart > 0 && size.QuadPart < 1024LL * 1024LL * 1024LL) {
        bytes.resize(static_cast<std::size_t>(size.QuadPart));
        DWORD read = 0;
        ::ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr);
        bytes.resize(read);
    }
    ::CloseHandle(file);

    if (bytes.size() < 54 || bytes[0] != 'B' || bytes[1] != 'M') {
        if (errorText) *errorText = L"Raster page is not a BMP file: " + path;
        return false;
    }
    const uint32_t offset = bytes[10] | (bytes[11] << 8) | (bytes[12] << 16) | (bytes[13] << 24);
    const int32_t width = static_cast<int32_t>(bytes[18] | (bytes[19] << 8) |
                                               (bytes[20] << 16) | (bytes[21] << 24));
    const int32_t storedHeight = static_cast<int32_t>(bytes[22] | (bytes[23] << 8) |
                                                      (bytes[24] << 16) | (bytes[25] << 24));
    const uint16_t planes = bytes[26] | (bytes[27] << 8);
    const uint16_t bitCount = bytes[28] | (bytes[29] << 8);
    const uint32_t compression = bytes[30] | (bytes[31] << 8) | (bytes[32] << 16) | (bytes[33] << 24);

    if (bitCount != 24 || compression != 0 || planes != 1 || width <= 0 || storedHeight == 0) {
        if (errorText) {
            *errorText = L"Raster page has an unsupported BMP format "
                         L"(expect 24bpp uncompressed): " + path;
        }
        return false;
    }
    if (bytes.size() < static_cast<std::size_t>(offset)) {
        if (errorText) *errorText = L"Raster page BMP is truncated: " + path;
        return false;
    }

    const bool bottomUp = storedHeight > 0;
    const int height = bottomUp ? storedHeight : -storedHeight;
    const std::size_t sourceStride = (static_cast<std::size_t>(width) * 3 + 3) / 4 * 4;
    const std::size_t needed = static_cast<std::size_t>(offset) +
                               sourceStride * static_cast<std::size_t>(height);
    if (bytes.size() < needed) {
        if (errorText) *errorText = L"Raster page BMP is truncated: " + path;
        return false;
    }

    page->isImage = true;
    page->hasRawPixels = true;
    page->pixelWidth = width;
    page->pixelHeight = height;
    page->rawPixels.resize(static_cast<std::size_t>(width) * 4 * static_cast<std::size_t>(height));

    const unsigned char* base = bytes.data() + offset;
    for (int y = 0; y < height; ++y) {
        // bmp16m stores rows bottom-up; the render pipeline wants top-down.
        const int sourceRow = bottomUp ? (height - 1 - y) : y;
        const unsigned char* src = base + static_cast<std::size_t>(sourceRow) * sourceStride;
        unsigned char* dst = page->rawPixels.data() +
                             static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4;
        for (int x = 0; x < width; ++x) {
            // BGR -> BGRA with a full alpha byte.
            dst[x * 4 + 0] = src[x * 3 + 0];
            dst[x * 4 + 1] = src[x * 3 + 1];
            dst[x * 4 + 2] = src[x * 3 + 2];
            dst[x * 4 + 3] = 255;
        }
    }
    return true;
}

// True when the page carries no meaningful content. PCL streams frequently
// end with a trailing form feed plus a reset (ESC E), which makes the
// interpreters emit trailing sheets that are either fully white or carry
// only a stray speck (a handful of anti-aliased pixels); they would only
// waste paper. A real page has a far denser ink coverage, so a sampled
// count threshold separates the two reliably.
bool PageLooksBlank(const RenderPage& page) {
    const std::size_t total = static_cast<std::size_t>(page.pixelWidth) *
                              static_cast<std::size_t>(page.pixelHeight);
    if (page.rawPixels.size() < total * 4) return false;
    const unsigned char* px = page.rawPixels.data();
    std::size_t nonWhite = 0;
    for (std::size_t i = 0; i < total; i += 16) {  // every 16th pixel
        if (px[i * 4 + 0] < 250 || px[i * 4 + 1] < 250 || px[i * 4 + 2] < 250) {
            ++nonWhite;
        }
    }
    // Blank when the estimated ink coverage is below ~0.05%. The ratio form
    // scales with the page: a fixed sample count used to misjudge small
    // pages (a fully black receipt-sized page never reached the threshold).
    // nonWhite counts 1-in-16 samples, so coverage ≈ nonWhite*16/total.
    const unsigned long long coverageSamples =
        static_cast<unsigned long long>(nonWhite) * 32000ULL;  // 16 / 0.0005
    return coverageSamples < static_cast<unsigned long long>(total);
}

}  // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

bool IsPdlToolAvailable() {
    std::vector<EngineCandidate> found;
    CollectCandidates(&found);
    return !found.empty();
}

std::wstring GetPdlToolStatus() {
    std::vector<EngineCandidate> found;
    CollectCandidates(&found);
    if (found.empty()) {
        return L"GhostPDL/Ghostscript engine not found; PCL/PostScript jobs stay on the RAW path. "
               L"Install gpdl.exe / gpcl6win64.exe / gswin64c.exe into third_party\\ghostpdl\\.";
    }
    std::wstring text = L"GhostPDL engines found:";
    for (const EngineCandidate& candidate : found) {
        text += L" " + candidate.exePath;
        if (candidate.handlesPcl) text += L" [PCL]";
        if (candidate.handlesPostScript) text += L" [PS]";
    }
    return text;
}

bool RasterizePdlPages(const std::vector<unsigned char>& data,
                       int dpi,
                       std::vector<RenderPage>* pages,
                       std::wstring* errorText) {
    if (pages == nullptr || data.empty()) {
        if (errorText) *errorText = L"The payload is empty.";
        return false;
    }

    EngineCandidate engine;
    g_lastDiagnostics.clear();
    if (!PickEngine(data, &engine, errorText)) {
        AppendDiag(L"no usable engine for this payload");
        return false;
    }
    AppendDiag(L"engine=" + engine.exePath);
    const ULONGLONG startedAt = ::GetTickCount64();

    // Per-job scratch directory under %TEMP%.
    wchar_t tempRoot[MAX_PATH] = {};
    DWORD tempLen = ::GetTempPathW(MAX_PATH, tempRoot);
    if (tempLen == 0 || tempLen >= MAX_PATH) {
        if (errorText) *errorText = L"Could not resolve the temporary directory.";
        return false;
    }
    const std::wstring jobDir = std::wstring(tempRoot, tempLen) + L"PrtEasyServer_pdl_" +
                                std::to_wstring(::GetTickCount64()) + L"_" +
                                std::to_wstring(::GetCurrentThreadId());
    if (!::CreateDirectoryW(jobDir.c_str(), nullptr)) {
        if (errorText) {
            *errorText = L"Could not create the job directory " + jobDir + L": " +
                         FormatLastErrorMessage();
        }
        return false;
    }

    const bool isPcl = PayloadNeedsPcl(data);
    const std::wstring inputPath = jobDir + (isPcl ? L"\\job.pcl" : L"\\job.ps");
    HANDLE input = ::CreateFileW(inputPath.c_str(), GENERIC_WRITE, 0, nullptr,
                                 CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (input == INVALID_HANDLE_VALUE) {
        if (errorText) {
            *errorText = L"Could not write the job file: " + FormatLastErrorMessage();
        }
        ::RemoveDirectoryW(jobDir.c_str());
        return false;
    }
    DWORD written = 0;
    ::WriteFile(input, data.data(), static_cast<DWORD>(data.size()), &written, nullptr);
    ::CloseHandle(input);

    const std::wstring outputPattern = jobDir + L"\\page%06d.bmp";
    const std::wstring arguments =
        L" -dBATCH -dNOPAUSE -sDEVICE=bmp16m -r" + std::to_wstring(dpi > 0 ? dpi : 300) +
        L" -sOutputFile=\"" + outputPattern + L"\" \"" + inputPath + L"\"";

    DWORD exitCode = 0;
    std::wstring logText;
    std::wstring runError;
    const bool ranOk = RunEngine(engine.exePath, arguments, jobDir, 5 * 60 * 1000,
                                 &exitCode, &logText, &runError);
    AppendDiag(L"exit=" + std::to_wstring(ranOk ? static_cast<long long>(exitCode) : -1) +
               L", elapsedMs=" + std::to_wstring(::GetTickCount64() - startedAt));

    // Collect the rendered pages even after a non-zero exit: some jobs render
    // complete pages before tripping over trailing garbage.
    std::vector<std::wstring> pageFiles;
    {
        WIN32_FIND_DATAW data2{};
        HANDLE find = ::FindFirstFileW((jobDir + L"\\page*.bmp").c_str(), &data2);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                pageFiles.push_back(jobDir + L"\\" + data2.cFileName);
            } while (::FindNextFileW(find, &data2) != FALSE);
            ::FindClose(find);
        }
    }
    std::sort(pageFiles.begin(), pageFiles.end());
    AppendDiag(L"bmpFiles=" + std::to_wstring(pageFiles.size()));

    bool ok = ranOk && !pageFiles.empty();
    if (ok) {
        pages->clear();
        std::vector<RenderPage> parsed;
        parsed.reserve(pageFiles.size());
        int blankCount = 0;
        bool allBlank = true;
        for (const std::wstring& file : pageFiles) {
            RenderPage page;
            std::wstring parseError;
            if (!ParseBmp24File(file, &page, &parseError)) {
                ok = false;
                if (errorText) *errorText = parseError;
                break;
            }
            const bool blank = PageLooksBlank(page);
            if (!blank) allBlank = false;
            parsed.push_back(std::move(page));
            if (blank) ++blankCount;
        }
        if (ok) {
            // Drop trailing blank sheets unless the engine produced nothing
            // but blanks (then something is wrong with the invocation).
            if (!allBlank) {
                std::vector<RenderPage> keep;
                keep.reserve(parsed.size());
                for (RenderPage& page : parsed) {
                    if (!PageLooksBlank(page)) keep.push_back(std::move(page));
                }
                parsed = std::move(keep);
            }
            *pages = std::move(parsed);
            AppendDiag(L"pages=" + std::to_wstring(pages->size()) +
                       L", blankSkipped=" + std::to_wstring(allBlank ? 0 : blankCount));
            if (pages->empty()) {
                ok = false;
                if (errorText) {
                    *errorText = L"The GhostPDL engine produced only blank pages "
                                 L"(" + std::to_wstring(blankCount) + L"). " + logText;
                }
            }
        }
    } else if (!ranOk) {
        if (errorText) *errorText = runError;
    } else {
        if (errorText) {
            *errorText = L"The GhostPDL engine exited normally but produced no pages. " + logText;
        }
    }

    // Best-effort cleanup of the scratch directory.
    for (const std::wstring& file : pageFiles) ::DeleteFileW(file.c_str());
    ::DeleteFileW(inputPath.c_str());
    ::DeleteFileW((jobDir + L"\\engine.log").c_str());
    ::RemoveDirectoryW(jobDir.c_str());

    return ok;
}

std::wstring GetLastPdlDiagnostics() {
    return g_lastDiagnostics;
}
