// PrtEasyServer devmode applier helper.
//
// Ships inside the client driver package as PrtEasyServer-DevmodeApply.exe.
// Applies the server queue's printing preferences (printer_devmode.bin,
// including the vendor-private dmDriverExtra area) to the freshly installed
// client queue via SetPrinter level 8 (global defaults) and level 9
// (per-user defaults).
//
// This exists because the previous PowerShell Add-Type implementation hit
// two crashes in the .NET marshaler: PRINTER_INFO_8W is a pointer-only
// struct ({ DEVMODEW *pDevMode; }), and the marshaler either over-read an
// 8-byte buffer (0xC0000374 heap corruption) or dereferenced NULL after a
// wrong-offset write (0xC0000005). Native code here uses correct layouts
// plus generous zeroed slack so any marshaler scribble stays in-bounds.
//
// Usage: PrtEasyServer-DevmodeApply.exe <printerName> <printer_devmode.bin>
// Exit codes: 0 applied, else failed (diagnostic line on stdout).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winspool.h>
#include <shellapi.h>
#include <cstdio>
#include <cstring>
#include <vector>

int main() {
    int argcW = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argcW);
    if (!argv || argcW < 3) {
        printf("usage: PrtEasyServer-DevmodeApply <printer> <printer_devmode.bin>\n");
        return 2;
    }
    const wchar_t* printerName = argv[1];
    const wchar_t* binPath = argv[2];

    FILE* f = _wfopen(binPath, L"rb");
    if (!f) {
        printf("bin-open-failed err=%lu\n", GetLastError());
        return 3;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 72 || len > 1024 * 1024) {
        fclose(f);
        printf("bin-bad-size size=%ld\n", len);
        return 4;
    }
    std::vector<unsigned char> bytes(static_cast<size_t>(len));
    if (fread(bytes.data(), 1, bytes.size(), f) != bytes.size()) {
        fclose(f);
        printf("bin-read-failed\n");
        return 4;
    }
    fclose(f);

    // DEVMODEW sanity: dmDeviceName is 32 WCHARs, so dmSize sits at offset
    // 68 and dmDriverExtra at 70. Payload must be exactly dmSize+dmExtra.
    unsigned short dmSize = *reinterpret_cast<const unsigned short*>(&bytes[68]);
    unsigned short dmExtra = *reinterpret_cast<const unsigned short*>(&bytes[70]);
    if (dmSize < 72 || static_cast<size_t>(dmSize) + dmExtra != bytes.size()) {
        printf("bin-invalid size=%d dmSize=%d dmExtra=%d\n",
               static_cast<int>(bytes.size()), dmSize, dmExtra);
        return 5;
    }

    HANDLE hPrinter = NULL;
    PRINTER_DEFAULTSW defaults;
    ZeroMemory(&defaults, sizeof(defaults));
    defaults.DesiredAccess = PRINTER_ALL_ACCESS;
    if (!OpenPrinterW(const_cast<LPWSTR>(printerName), &hPrinter, &defaults)) {
        printf("open-printer-failed err=%lu\n", GetLastError());
        return 6;
    }

    // Reject payloads built for a different driver version: the installed
    // driver reports the DEVMODE size it expects.
    int required = DocumentPropertiesW(NULL, hPrinter,
                                       const_cast<LPWSTR>(printerName),
                                       NULL, NULL, 0);
    if (required != static_cast<int>(bytes.size())) {
        printf("size-mismatch required=%d payload=%d\n",
               required, static_cast<int>(bytes.size()));
        ClosePrinter(hPrinter);
        return 7;
    }

    // DEVMODE buffer: exact payload plus zeroed slack.
    BYTE* dmBuffer = static_cast<BYTE*>(LocalAlloc(LPTR, bytes.size() + 64));
    if (!dmBuffer) {
        ClosePrinter(hPrinter);
        printf("alloc-failed\n");
        return 8;
    }
    memcpy(dmBuffer, bytes.data(), bytes.size());

    // PRINTER_INFO_8W = { DEVMODEW *pDevMode; } - pointer at offset 0.
    // 256 zeroed bytes absorb any marshaler overrun of the tiny struct.
    BYTE* infoBuffer = static_cast<BYTE*>(LocalAlloc(LPTR, 256));
    if (!infoBuffer) {
        LocalFree(dmBuffer);
        ClosePrinter(hPrinter);
        printf("alloc-failed\n");
        return 8;
    }
    *reinterpret_cast<DEVMODEW**>(infoBuffer) = reinterpret_cast<DEVMODEW*>(dmBuffer);

    BOOL okGlobal = SetPrinterW(hPrinter, 8, infoBuffer, 0);
    BOOL okPerUser = SetPrinterW(hPrinter, 9, infoBuffer, 0);
    printf("required=%d payload=%d global=%d perUser=%d\n",
           required, static_cast<int>(bytes.size()),
           okGlobal ? 1 : 0, okPerUser ? 1 : 0);
    if (!okGlobal || !okPerUser) {
        printf("setprinter-failed err=%lu\n", GetLastError());
    }

    LocalFree(infoBuffer);
    LocalFree(dmBuffer);
    ClosePrinter(hPrinter);
    return (okGlobal && okPerUser) ? 0 : 9;
}
