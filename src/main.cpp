#include "main_window.h"
#include "app_constants.h"
#include "config.h"
#include "localization.h"
#include "scanner.h"

#pragma comment(linker, \
    "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' " \
    "processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

// Printer driver installation and queue management require administrator
// rights. Returns true when the current process token is elevated.
bool IsProcessElevated() {
    BOOL elevated = FALSE;
    HANDLE token = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        DWORD value = 0;
        DWORD returned = 0;
        if (::GetTokenInformation(token, TokenElevation, &value, sizeof(value), &returned)) {
            elevated = value != 0;
        }
        ::CloseHandle(token);
    }
    return elevated != FALSE;
}

// Headless scan for the WIA hardware scan-button event: WIA launches this
// EXE with "--scan-button <deviceId>" when someone presses the scanner's
// physical scan button. The capture lands in the ScanResults directory and
// becomes downloadable from the /scan-results web page. No UI, no single-
// instance mutex - the main application keeps running meanwhile.
int RunScanButtonMode(const std::wstring& args) {
    // WIA appends the device ID of the pressed scanner as the last argument.
    std::wstring deviceId;
    const std::size_t lastSpace = args.find_last_of(L' ');
    if (lastSpace != std::wstring::npos) {
        std::wstring candidate = args.substr(lastSpace + 1);
        if (!candidate.empty() && candidate.front() == L'{') {
            deviceId = candidate;
        }
    }
    std::wstring errorText;
    const std::wstring saved = RunScanButtonCapture(deviceId, &errorText);
    if (saved.empty()) {
        // RunScanButtonCapture already logs the failure into scan_button.log;
        // exit quietly - nobody is watching a window here.
        return 1;
    }
    return 0;
}

}  // namespace

int APIENTRY wWinMain(HINSTANCE instance, HINSTANCE, LPWSTR commandLine, int showCommand) {
    const std::wstring args = commandLine ? commandLine : L"";
    const bool autoStart = args.find(L"--autostart") != std::wstring::npos;

    // Hardware scan-button event handler: scan, save, exit. Must come before
    // the elevation prompt and the single-instance guard.
    if (args.find(L"--scan-button") != std::wstring::npos) {
        return RunScanButtonMode(args);
    }

    // Elevation prompt: installing printer drivers and creating printer ports
    // need administrator rights, so offer to relaunch elevated on startup.
    // Skipped when an instance is already running (the mutex guard below will
    // handle that) and for unattended --autostart launches, which must not
    // block on dialogs or the UAC prompt.
    if (!autoStart &&
        ::FindWindowW(L"PrtEasyServerMainWindow", nullptr) == nullptr &&
        !IsProcessElevated()) {
        LocalizationManager localizer;
        localizer.Initialize(ConfigStore().Load().language);
        const std::wstring title = localizer.Get(L"elevation_prompt_title");
        const std::wstring text = localizer.Get(L"elevation_prompt_text");
        if (::MessageBoxW(nullptr, text.c_str(), title.c_str(), MB_YESNO | MB_ICONQUESTION) == IDYES) {
            wchar_t exePath[MAX_PATH]{};
            ::GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            const HINSTANCE result = ::ShellExecuteW(nullptr, L"runas", exePath,
                                                     args.c_str(), nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<INT_PTR>(result) > 32) {
                // The elevated copy is starting; exit this instance quietly.
                // The single-instance mutex is intentionally not taken yet, so
                // the elevated copy cannot race against a still-running copy.
                return 0;
            }
            // UAC declined or failed: fall through and keep running unprivileged.
        }
    }

    // Single-instance guard: a second copy would only fail later with a
    // confusing "bind RAW port failed" error because the first instance
    // already owns the ports (SO_EXCLUSIVEADDRUSE). Fail fast instead.
    HANDLE instanceGuard = ::CreateMutexW(nullptr, TRUE, L"Global\\PrtEasyServer-Custom.SingleInstance");
    if (instanceGuard != nullptr && ::GetLastError() == ERROR_ALREADY_EXISTS) {
        ::MessageBoxW(nullptr,
                      L"PrtEasyServer 已经在运行，请使用任务栏托盘图标操作。\n"
                      L"PrtEasyServer is already running. Use the tray icon instead.",
                      kAppName, MB_ICONWARNING | MB_OK);
        ::CloseHandle(instanceGuard);
        return 0;
    }

    INITCOMMONCONTROLSEX controls{};
    controls.dwSize = sizeof(controls);
    controls.dwICC = ICC_WIN95_CLASSES | ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_LINK_CLASS;
    ::InitCommonControlsEx(&controls);

    MainWindow window(instance, autoStart);
    if (!window.Create()) {
        ::MessageBoxW(nullptr, L"Failed to create the main window.", kAppName, MB_ICONERROR | MB_OK);
        return 1;
    }

    window.Show(showCommand);

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    return static_cast<int>(msg.wParam);
}
