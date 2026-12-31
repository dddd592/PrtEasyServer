#pragma once

#include "common.h"

// Local-scanner bridge. The server machine owns the USB scanner (HP M1213nf
// MFP and friends expose a WIA device once the vendor driver is installed);
// other computers on the LAN reach it through the web page / scan API.
//
// Windows has no native way to share a USB scanner, so this module drives the
// WIA (Windows Image Acquisition) COM interface to enumerate devices and pull
// images, then encodes them to JPEG/PDF for download.

// One WIA scanner device as shown to the web UI.
struct ScannerDevice {
    std::wstring id;      // WIA device ID (opaque; passed back to StartScan)
    std::wstring name;    // human-readable name, e.g. "HP LaserJet M1213nf MFP"
};

// Enumerates local WIA scanner devices. Returns an empty vector when no
// scanner is present or WIA is unavailable (errorText explains why).
std::vector<ScannerDevice> EnumerateScanners(std::wstring* errorText);

// Scan options sent from the web page. DPI and colour choices are mapped to
// the scanner's property set; unsupported values fall back to the device
// default rather than failing the scan.
struct ScanOptions {
    std::wstring deviceId;
    int dpi = 300;                 // 150 / 300 / 600
    int colorMode = 0;             // 0 = color, 1 = grayscale, 2 = black&white
    bool duplex = false;           // only meaningful for ADF scans
};

// One scanned page as a JPEG file (bytes already encoded).
struct ScannedPage {
    std::vector<unsigned char> jpeg;
};

// Performs a scan and returns the pages as JPEG. The source (flatbed vs ADF)
// is auto-selected by the device; with an ADF and multiple pages, every sheet
// is scanned in one pass. Returns false and fills errorText on failure.
bool PerformScan(const ScanOptions& options, std::vector<ScannedPage>* pages, std::wstring* errorText);

// Wraps one or more JPEG pages into a single multi-page PDF (each page is a
// lossless-embedded JPEG image, so no re-encoding or quality loss).
std::vector<unsigned char> BuildPdfFromJpegs(const std::vector<std::vector<unsigned char>>& jpegPages);

// ---------------------------------------------------------------------------
// Hardware scan-button bridge ("press the button on the printer, fetch the
// result from the web"): the WIA device events WIA_EVENT_SCAN_IMAGE1..4 are
// registered as program callbacks pointing back at this EXE with
// "--scan-button". When someone presses the physical scan button, Windows
// launches the EXE headlessly, the scan runs and lands in the ScanResults
// directory next to the server EXE; the /scan-results web page lists them.
// ---------------------------------------------------------------------------

// Directory where scan-button captures are stored (next to the EXE; created
// on demand).
std::wstring GetScanResultsDirectory();

// Registers (or re-registers) the scan-button program callbacks for every
// local WIA scanner. Safe to call repeatedly - each call replaces the
// previous registration. logText receives a human-readable summary.
bool RegisterScanButtonEvents(std::wstring* logText);

// Headless scan used by the "--scan-button" launch: scans deviceId (or the
// first scanner when empty) and writes scan_<timestamp>.jpg into the
// ScanResults directory. Returns the saved path, empty on failure.
std::wstring RunScanButtonCapture(const std::wstring& deviceId, std::wstring* errorText);

// One file in the ScanResults directory, newest first from ListScanResults.
struct ScanResultFile {
    std::wstring name;
    unsigned long long size = 0;       // bytes
    FILETIME written = {};             // last write time (UTC)
};

// Lists the scan result files, newest first.
std::vector<ScanResultFile> ListScanResults();
