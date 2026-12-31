#pragma once

#include "common.h"

struct PrinterConfigEntry {
    std::wstring printerName;
    int port = 9100;
    std::wstring mode = L"auto"; // "raw", "xps", "render" or "auto" (auto resolves per job); auto is the default
    // How the client installer targets the server when creating the printer
    // port: "ip" always uses the server's IPv4 address, "name" always uses
    // the server's computer name, "auto" probes the name first and falls
    // back to the address (the historical behaviour).
    std::wstring addrMode = L"auto";
};

// Maps a user supplied mode string onto one of the supported modes.
// Unknown values fall back to "raw" so older configurations keep working.
std::wstring NormalizePrintMode(const std::wstring& mode);

// Returns the display label for a mode value.
std::wstring PrintModeDisplayName(const std::wstring& mode);

// Same normalization/display helpers for the port address mode
// ("auto", "ip" or "name"; unknown values fall back to "auto").
std::wstring NormalizeAddrMode(const std::wstring& mode);
std::wstring AddrModeDisplayName(const std::wstring& mode);

// Same helpers for the UI log verbosity ("concise", "normal" or "verbose";
// unknown values fall back to "concise"). The file log is never filtered.
std::wstring NormalizeLogLevel(const std::wstring& level);
std::wstring LogLevelDisplayName(const std::wstring& level);

struct AppConfig {
    std::vector<PrinterConfigEntry> printers;
    int webPort = 80;
    std::wstring language = L"en";
    // Controls how much of the log the UI shows. The log file on disk always
    // keeps every line regardless of this setting, so diagnosis is never
    // limited by a quieter UI. "concise" (default) shows only outcomes and
    // errors, "normal" hides developer traces, "verbose" shows everything.
    std::wstring logLevel = L"concise";
    bool minimizeToTray = true;
    // LPD (RFC 1179) listener settings. A port of 0 disables the listener.
    bool enableLpd = false;
    int lpdPort = 515;
    // mDNS service advertisement so clients can auto-discover the printers.
    bool enableMdns = true;
    // GitHub-Releases update check at startup. When false the program never
    // probes github.com in the background; the About-page button keeps
    // working so a manual check is still possible.
    bool enableUpdateCheck = true;
    // Shared secret for POST /api/print. Empty (default) keeps the API open
    // on the LAN; when set, every print request must send the same value in
    // the X-Print-Token header or it is rejected with 401.
    std::wstring printApiToken;
};

class ConfigStore {
public:
    ConfigStore();

    const std::wstring& GetConfigPath() const;
    AppConfig Load() const;
    bool Save(const AppConfig& config) const;

private:
    std::wstring configPath_;

    static std::wstring EscapeRegex(const std::wstring& input);
    static int ParseIntValue(const std::wstring& json, const std::wstring& key, int defaultValue);
    static bool ParseBoolValue(const std::wstring& json, const std::wstring& key, bool defaultValue);
    static std::wstring ParseStringValue(const std::wstring& json, const std::wstring& key, const std::wstring& defaultValue);
};
