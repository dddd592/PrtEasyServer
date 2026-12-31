#pragma once

#include <string>

// GitHub-Releases based auto-update. The update payload is a bare
// PrtEasyServer-Custom.exe asset attached to the latest release; the running
// EXE probes github.com's /releases/latest 302 for the newest tag, downloads
// the asset next to itself and lets a small PowerShell helper swap it after
// this process exits.

struct UpdateInfo {
    std::wstring currentVersion;
    std::wstring latestVersion;
    std::wstring downloadUrl;
    // Plain-text changelog fetched from the release-notes.txt asset of the
    // new release (empty when the release has none or the fetch failed).
    std::wstring releaseNotes;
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
    std::wstring latestVersion;
    std::wstring releaseNotes;
    std::wstring errorText;
};

// Probes https://github.com/dddd592/PrtEasyServer/releases/latest (302) for
// the newest tag and compares it against the running version (kAppVersion).
// When an update exists, release-notes.txt of that release is fetched on a
// best-effort basis for the changelog.
bool CheckForUpdate(UpdateInfo* info, std::wstring* errorText);

// Downloads `url` (a GitHub release asset) to destPath via WinHTTP.
bool DownloadUpdate(const std::wstring& url, const std::wstring& destPath,
                    std::wstring* errorText);

// Arms the PowerShell replacement helper: it waits for this process to exit,
// moves newExePath over the running EXE (a .old.exe backup is kept) and
// restarts the application. Call right before quitting.
bool ScheduleUpdateReplacement(const std::wstring& newExePath, std::wstring* errorText);
