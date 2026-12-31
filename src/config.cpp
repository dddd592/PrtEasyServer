#include "config.h"

#include "localization.h"

ConfigStore::ConfigStore()
    : configPath_(JoinPath(GetModuleDirectory(), L"config.json")) {
}

const std::wstring& ConfigStore::GetConfigPath() const {
    return configPath_;
}

std::wstring ConfigStore::EscapeRegex(const std::wstring& input) {
    std::wstring output;
    output.reserve(input.size() * 2);
    for (wchar_t ch : input) {
        switch (ch) {
            case L'.':
            case L'^':
            case L'$':
            case L'|':
            case L'(':
            case L')':
            case L'[':
            case L']':
            case L'{':
            case L'}':
            case L'*':
            case L'+':
            case L'?':
            case L'\\':
                output.push_back(L'\\');
                output.push_back(ch);
                break;
            default:
                output.push_back(ch);
                break;
        }
    }
    return output;
}

std::wstring NormalizePrintMode(const std::wstring& mode) {
    const std::wstring normalized = ToLowerCopy(Trim(mode));
    if (normalized == L"raw") return L"raw";
    if (normalized == L"xps") return L"xps";
    if (normalized == L"render") return L"render";
    // Empty, missing or unrecognised values fall back to AUTO, the default
    // print mode of this fork.
    return L"auto";
}

std::wstring PrintModeDisplayName(const std::wstring& mode) {
    const std::wstring normalized = NormalizePrintMode(mode);
    if (normalized == L"auto") return L"AUTO";
    if (normalized == L"xps") return L"XPS";
    if (normalized == L"render") return L"RENDER";
    return L"RAW";
}

std::wstring NormalizeAddrMode(const std::wstring& mode) {
    const std::wstring normalized = ToLowerCopy(Trim(mode));
    if (normalized == L"ip") return L"ip";
    if (normalized == L"name") return L"name";
    // Empty, missing or unrecognised values fall back to AUTO: probe the
    // server name first, then the address (the historical behaviour).
    return L"auto";
}

std::wstring AddrModeDisplayName(const std::wstring& mode) {
    const std::wstring normalized = NormalizeAddrMode(mode);
    if (normalized == L"ip") return L"IP";
    if (normalized == L"name") return L"NAME";
    return L"AUTO";
}

// "concise" shows only outcomes and errors, "normal" additionally shows the
// standard startup detail, "verbose" shows developer traces as well. The log
// file always keeps every line; this only affects the on-screen list.
std::wstring NormalizeLogLevel(const std::wstring& level) {
    const std::wstring normalized = ToLowerCopy(Trim(level));
    if (normalized == L"normal") return L"normal";
    if (normalized == L"verbose") return L"verbose";
    // Empty, missing or unrecognised values fall back to concise so freshly
    // upgraded deployments get the quieter UI without any manual step.
    return L"concise";
}

std::wstring LogLevelDisplayName(const std::wstring& level) {
    const std::wstring normalized = NormalizeLogLevel(level);
    if (normalized == L"normal") return L"NORMAL";
    if (normalized == L"verbose") return L"VERBOSE";
    return L"CONCISE";
}

int ConfigStore::ParseIntValue(const std::wstring& json, const std::wstring& key, int defaultValue) {
    const std::wregex pattern(L"\"" + EscapeRegex(key) + L"\"\\s*:\\s*(-?\\d+)", std::regex::icase);
    std::wsmatch match;
    if (std::regex_search(json, match, pattern) && match.size() > 1) {
        return _wtoi(match[1].str().c_str());
    }
    return defaultValue;
}

bool ConfigStore::ParseBoolValue(const std::wstring& json, const std::wstring& key, bool defaultValue) {
    const std::wregex pattern(L"\"" + EscapeRegex(key) + L"\"\\s*:\\s*(true|false|1|0)", std::regex::icase);
    std::wsmatch match;
    if (std::regex_search(json, match, pattern) && match.size() > 1) {
        const std::wstring value = ToLowerCopy(Trim(match[1].str()));
        return value == L"true" || value == L"1";
    }
    return defaultValue;
}

std::wstring ConfigStore::ParseStringValue(const std::wstring& json, const std::wstring& key, const std::wstring& defaultValue) {
    const std::wregex pattern(L"\"" + EscapeRegex(key) + L"\"\\s*:\\s*\"((?:\\\\.|[^\"])*)\"", std::regex::icase);
    std::wsmatch match;
    if (std::regex_search(json, match, pattern) && match.size() > 1) {
        std::wstring value = match[1].str();
        value = ReplaceAll(value, L"\\r", L"\r");
        value = ReplaceAll(value, L"\\n", L"\n");
        value = ReplaceAll(value, L"\\t", L"\t");
        value = ReplaceAll(value, L"\\\"", L"\"");
        value = ReplaceAll(value, L"\\\\", L"\\");
        return value;
    }
    return defaultValue;
}

AppConfig ConfigStore::Load() const {
    AppConfig config;
    config.language = LocalizationManager::DetectDefaultLanguage();

    if (!FileExists(configPath_)) {
        return config;
    }

    const std::wstring json = ReadUtf8File(configPath_);
    if (json.empty()) {
        return config;
    }

    config.webPort = ParseIntValue(json, L"web_port", 80);
    if (config.webPort <= 0 || config.webPort > 65535) {
        config.webPort = 80;
    }

    config.language = LocalizationManager::NormalizeLanguageCode(
        ParseStringValue(json, L"language", config.language));
    if (Trim(config.language).empty()) {
        config.language = LocalizationManager::DetectDefaultLanguage();
    }
    config.logLevel = NormalizeLogLevel(
        ParseStringValue(json, L"log_level", config.logLevel));
    config.minimizeToTray = ParseBoolValue(json, L"minimize_to_tray", true);
    config.enableLpd = ParseBoolValue(json, L"enable_lpd", false);
    config.lpdPort = ParseIntValue(json, L"lpd_port", 515);
    config.enableMdns = ParseBoolValue(json, L"enable_mdns", true);
    config.enableUpdateCheck = ParseBoolValue(json, L"enable_update_check", true);
    config.printApiToken = ParseStringValue(json, L"print_api_token", L"");
    if (config.lpdPort <= 0 || config.lpdPort > 65535) {
        config.lpdPort = 515;
    }

    std::vector<PrinterConfigEntry> printers;
    const std::wregex printerPattern(
        LR"PRINTER(\{[^{}]*"printer_name"\s*:\s*"((?:\\.|[^"])*)"\s*,\s*"port"\s*:\s*(\d+)(?:\s*,\s*"mode"\s*:\s*"([^"]*)")?(?:\s*,\s*"addr"\s*:\s*"([^"]*)")?[^{}]*\})PRINTER",
        std::regex::icase);
    auto begin = std::wsregex_iterator(json.begin(), json.end(), printerPattern);
    auto end = std::wsregex_iterator();
    for (auto it = begin; it != end; ++it) {
        PrinterConfigEntry entry;
        entry.printerName = (*it)[1].str();
        entry.printerName = ReplaceAll(entry.printerName, L"\\\"", L"\"");
        entry.printerName = ReplaceAll(entry.printerName, L"\\\\", L"\\");
        entry.port = _wtoi((*it)[2].str().c_str());
        if (entry.port <= 0) {
            entry.port = 9100;
        }
        entry.mode = NormalizePrintMode(it->size() > 3 ? (*it)[3].str() : std::wstring());
        entry.addrMode = NormalizeAddrMode((*it)[4].matched ? (*it)[4].str() : std::wstring());
        printers.push_back(entry);
    }

    if (printers.empty()) {
        PrinterConfigEntry legacy;
        legacy.printerName = ParseStringValue(json, L"printer_name", L"");
        legacy.port = ParseIntValue(json, L"port", 9100);
        if (legacy.port <= 0) {
            legacy.port = 9100;
        }
        if (!Trim(legacy.printerName).empty()) {
            printers.push_back(legacy);
        }
    }

    config.printers = printers;
    return config;
}

bool ConfigStore::Save(const AppConfig& config) const {
    std::wostringstream output;
    output << L"{\n";
    output << L"  \"printers\": [\n";
    for (std::size_t i = 0; i < config.printers.size(); ++i) {
        const PrinterConfigEntry& entry = config.printers[i];
        output << L"    {\n";
        output << L"      \"printer_name\": \"" << JsonEscape(entry.printerName) << L"\",\n";
        output << L"      \"port\": " << entry.port << L",\n";
        output << L"      \"mode\": \"" << NormalizePrintMode(entry.mode) << L"\",\n";
        output << L"      \"addr\": \"" << NormalizeAddrMode(entry.addrMode) << L"\"\n";
        output << L"    }";
        if (i + 1 < config.printers.size()) {
            output << L",";
        }
        output << L"\n";
    }
    output << L"  ],\n";

    const PrinterConfigEntry first = config.printers.empty() ? PrinterConfigEntry() : config.printers.front();
    output << L"  \"printer_name\": \"" << JsonEscape(first.printerName) << L"\",\n";
    output << L"  \"port\": " << first.port << L",\n";
    output << L"  \"web_port\": " << config.webPort << L",\n";
    output << L"  \"language\": \"" << JsonEscape(LocalizationManager::NormalizeLanguageCode(config.language)) << L"\",\n";
    output << L"  \"log_level\": \"" << NormalizeLogLevel(config.logLevel) << L"\",\n";
    output << L"  \"minimize_to_tray\": " << (config.minimizeToTray ? L"true" : L"false") << L",\n";
    output << L"  \"enable_lpd\": " << (config.enableLpd ? L"true" : L"false") << L",\n";
    output << L"  \"lpd_port\": " << config.lpdPort << L",\n";
    output << L"  \"enable_mdns\": " << (config.enableMdns ? L"true" : L"false") << L",\n";
    output << L"  \"enable_update_check\": " << (config.enableUpdateCheck ? L"true" : L"false") << L",\n";
    output << L"  \"print_api_token\": \"" << JsonEscape(config.printApiToken) << L"\"\n";
    output << L"}\n";

    return WriteUtf8File(configPath_, WideToUtf8(output.str()), false);
}
