#include "driver_probe.h"

#include <windows.h>
#include <winspool.h>

#include "common.h"

#include <algorithm>
#include <cwchar>

namespace {

bool ContainsCaseInsensitive(const std::wstring& haystack, const wchar_t* needle) {
    if (needle == nullptr) return false;
    const std::wstring h = ToLowerCopy(haystack);
    const std::wstring n = ToLowerCopy(needle);
    return h.find(n) != std::wstring::npos;
}

// Collects every string of a double-NUL-terminated MULTI_SZ block.
std::vector<std::wstring> WalkMultiSz(const wchar_t* multiString) {
    std::vector<std::wstring> values;
    if (multiString == nullptr) return values;
    const wchar_t* cursor = multiString;
    while (*cursor != L'\0') {
        values.push_back(cursor);
        cursor += std::wcslen(cursor) + 1;
    }
    return values;
}

// Canon CAPT-class printers (LBP2900/LBP3000/...) reject standard TCP/IP RAW
// ports on client machines ("The port this printer is connected to is not
// supported"), so packaging them for clients is useless — clients must use an
// inbox PostScript/PCL class driver instead while the server rasterises.
//
// Real-world CAPT drivers hide behind innocuous names ("Canon LBP2900") and
// expose no literal "CAPT" in their spooler metadata. The stable tells are:
//   * .XPD / .UPD data files — file formats used exclusively by Canon CAPT
//     drivers (the CAPT printer description and its profile companion);
//   * a language monitor named "CN??* Monitor" (Canon ships CNAB4/CNCA*/CNL*
//     monitors with every CAPT generation).
bool EndsWithCaptDataExtension(const std::wstring& path) {
    const std::wstring lower = ToLowerCopy(path);
    return lower.size() >= 4 &&
           (lower.compare(lower.size() - 4, 4, L".xpd") == 0 ||
            lower.compare(lower.size() - 4, 4, L".upd") == 0);
}

bool IsCanonCaptMonitorName(const std::wstring& name) {
    const std::wstring lower = ToLowerCopy(name);
    return lower.size() >= 9 && lower.rfind(L"cn", 0) == 0 &&
           lower.rfind(L"monitor") == lower.size() - 7;
}

bool LooksLikeCaptDriver(DRIVER_INFO_6W* driver) {
    if (driver == nullptr) return false;
    const wchar_t* fields[] = {
        driver->pName, driver->pMonitorName, driver->pConfigFile,
        driver->pDataFile, driver->pDriverPath, driver->pHelpFile,
        driver->pszProvider, driver->pszMfgName, driver->pszHardwareID,
    };
    for (std::size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        if (fields[i] != nullptr && ContainsCaseInsensitive(fields[i], L"capt")) {
            return true;
        }
    }
    if (driver->pDataFile != nullptr && EndsWithCaptDataExtension(driver->pDataFile)) {
        return true;
    }
    if (driver->pMonitorName != nullptr && IsCanonCaptMonitorName(driver->pMonitorName)) {
        return true;
    }
    for (const std::wstring& dependent : WalkMultiSz(driver->pDependentFiles)) {
        if (ContainsCaseInsensitive(dependent, L"capt") ||
            EndsWithCaptDataExtension(dependent)) {
            return true;
        }
    }
    for (const std::wstring& previous : WalkMultiSz(driver->pszzPreviousNames)) {
        if (ContainsCaseInsensitive(previous, L"capt")) {
            return true;
        }
    }
    return false;
}

}  // namespace

namespace driver_probe {

bool ProbeDriverProfile(const std::wstring& printerName, DriverProfile* out, std::wstring* errorText) {
    if (out) *out = DriverProfile{};

    HANDLE printerHandle = nullptr;
    if (!::OpenPrinterW(const_cast<LPWSTR>(printerName.c_str()), &printerHandle, nullptr)) {
        if (errorText) *errorText = L"OpenPrinter failed for " + printerName;
        return false;
    }

    DriverProfile profile;
    profile.driverInstalled = false;

    // Driver model name via GetPrinterDriver level 6 (DRIVER_INFO_6W::pName).
    DWORD needed = 0;
    ::GetPrinterDriverW(printerHandle, nullptr, 6, nullptr, 0, &needed);
    if (needed > 0) {
        std::vector<unsigned char> buffer(needed);
        if (::GetPrinterDriverW(printerHandle, nullptr, 6, buffer.data(), needed, &needed)) {
            DRIVER_INFO_6W* driver = reinterpret_cast<DRIVER_INFO_6W*>(buffer.data());
            if (driver->pName) {
                profile.driverName = driver->pName;
                profile.driverInstalled = true;
            }
            profile.isCaptClass = LooksLikeCaptDriver(driver);
        }
    }

    // Port name via GetPrinter level 2 (PRINTER_INFO_2W::pPortName) so that
    // DeviceCapabilities has a valid port to query against.
    std::wstring portName;
    DWORD portNeeded = 0;
    ::GetPrinterW(printerHandle, 2, nullptr, 0, &portNeeded);
    if (portNeeded > 0) {
        std::vector<unsigned char> portBuffer(portNeeded);
        if (::GetPrinterW(printerHandle, 2, portBuffer.data(), portNeeded, &portNeeded)) {
            PRINTER_INFO_2W* info = reinterpret_cast<PRINTER_INFO_2W*>(portBuffer.data());
            if (info->pPortName) {
                portName = info->pPortName;
            }
        }
    }

    // EMF compliance: DC_EMF_COMPLIANT == 1 means the driver is EMF-aware
    // (typically a PCL/PostScript class driver); 0 means host-based GDI.
    // Returns -1 on failure, which we treat as "unknown".
    const int emf = ::DeviceCapabilitiesW(printerName.c_str(),
                                         portName.empty() ? nullptr : portName.c_str(),
                                         DC_EMF_COMPLIANT, nullptr, nullptr);
    profile.emfCompliant = (emf == -1) ? -1 : emf;

    if (profile.driverInstalled) {
        const std::wstring name = profile.driverName;
        profile.isPostScript = ContainsCaseInsensitive(name, L"postscript");
        // "PCLm/PCLmS" in a driver name denotes a host-based raster driver
        // (PCLm is an image format, not the PCL5/PCL6 page language), so it
        // must not mark the queue as PCL-capable.
        const bool pclmRasterDriver = ContainsCaseInsensitive(name, L"pclm");
        profile.isPcl = ContainsCaseInsensitive(name, L"pcl") && !pclmRasterDriver;
        profile.isXpsCapable = ContainsCaseInsensitive(name, L"xps") ||
                               ContainsCaseInsensitive(name, L"class driver");
        // Host-based: driver present but exposes no page-description language.
        // CAPT drivers are host-based by definition (private raster stream);
        // many report an unknown EMF capability (-1), so the name heuristic
        // alone would misclassify them as Generic and route client PCL/PS
        // payloads verbatim to a driver that cannot interpret them.
        profile.isHostBased = profile.isCaptClass ||
                              ((profile.emfCompliant == 0 || pclmRasterDriver) &&
                               !profile.isPostScript && !profile.isPcl && !profile.isXpsCapable);
    }

    ::ClosePrinter(printerHandle);

    if (out) *out = profile;
    return true;
}

std::wstring DescribeProfile(const DriverProfile& p) {
    if (!p.driverInstalled) return L"No driver installed";
    if (p.driverName.empty() && p.emfCompliant == -1) return L"Unknown (probe failed)";

    std::wstring summary;
    if (p.isCaptClass) summary += L"CAPT-class";
    else if (p.isPostScript) summary += L"PostScript";
    else if (p.isPcl) summary += L"PCL";
    else if (p.isXpsCapable) summary += L"XPS";
    else if (p.isHostBased) summary += L"Host-based (GDI)";
    else summary += L"Generic";

    if (p.emfCompliant == 1) summary += L" + EMF-compatible";
    else if (p.emfCompliant == 0) summary += L" (EMF-incompatible)";

    if (!p.driverName.empty()) summary += L" [" + p.driverName + L"]";
    return summary;
}

}  // namespace driver_probe
