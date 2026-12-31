#pragma once

#include <string>

// GitHub-Releases based auto-update. The update payload is a bare
// PrtEasyServer-Custom.exe asset attached to the latest release; the running
// EXE checks api.github.com, downloads the asset next to itself and lets a
// small PowerShell helper swap it after this process exits.

struct UpdateInfo {
    std::wstring currentVersion;
    std::wstring latestVersion;
    std::wstring downloadUrl;
    bool updateAvailable = false;
};

// Heap-passed between the background check thread and the UI thread.
struct UpdateCheckResult {
    bool ok = false;
    UpdateInfo info;
    std::wstring errorText;
};

// Heap-passed between the background download thread and the UI thread.
struct UpdateDownloadResult {
    bool ok = false;
    std::wstring filePath;
    std::wstring errorText;
};

// Queries https://api.github.com/repos/dddd592/PrtEasyServer/releases/latest
// and compares tag_name against the running version (kAppVersion).
bool CheckForUpdate(UpdateInfo* info, std::wstring* errorText);

// Downloads `url` (a GitHub release asset) to destPath via WinHTTP.
bool DownloadUpdate(const std::wstring& url, const std::wstring& destPath,
                    std::wstring* errorText);

// Arms the PowerShell replacement helper: it waits for this process to exit,
// moves newExePath over the running EXE (a .old.exe backup is kept) and
// restarts the application. Call right before quitting.
bool ScheduleUpdateReplacement(const std::wstring& newExePath, std::wstring* errorText);

// One-shot flow used by the web /api/update/apply endpoint: check, download
// next to the current EXE and schedule the replacement. Returns true when the
// caller should exit shortly (the helper restarts the app).
bool PerformWebUpdate(std::wstring* errorText);
