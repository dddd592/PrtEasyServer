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
