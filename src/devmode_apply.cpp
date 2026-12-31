// PrtEasyServer devmode applier helper.
//
// Ships inside the client driver package as PrtEasyServer-DevmodeApply.exe.
// Applies the server queue's printing preferences (printer_devmode.bin,
// including the vendor-private dmDriverExtra area) to the freshly installed
// client queue via SetPrinter level 8 (global defaults) and level 9
// (per-user defaults). When the payload was produced by a different driver
// than the one installed on the client (CAPT server queue + inbox class
// driver), it falls back to mapping the standard public DEVMODE fields
// (paper size, orientation, copies, form name, ...) onto the client
// driver's own defaults instead of applying the raw binary.
//
// This exists because the previous PowerShell Add-Type implementation hit
// two crashes in the .NET marshaler: PRINTER_INFO_8W is a pointer-only
// struct ({ DEVMODEW *pDevMode; }), and the marshaler either over-read an
// 8-byte buffer (0xC0000374 heap corruption) or dereferenced NULL after a
// wrong-offset write (0xC0000005). Native code here uses correct layouts
// plus generous zeroed slack so any marshaler scribble stays in-bounds.
//
// Usage: PrtEasyServer-DevmodeApply.exe <printerName> <printer_devmode.bin>
//        [printer_forms.bin] [printer_driverdata.bin]
// Forms sync semantics: forms in the payload are added; user-created forms
// already on this machine that are NOT in the payload are deleted, so the
// client ends up matching the server. Built-in paper sizes and driver-
// referenced forms (forms-registry refcount != 0) are never deleted, and a
// payload with zero forms disables deletion entirely (packages for queues
// that distribute no forms must not wipe other queues' forms).
// Exit codes: 0 applied, else failed (diagnostic line on stdout).

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winspool.h>
#include <shellapi.h>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <string>
#include <vector>

int main() {
    int argcW = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argcW);
    if (!argv || argcW < 3) {
        printf("usage: PrtEasyServer-DevmodeApply <printer> <printer_devmode.bin> [forms] [driverdata]\n");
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

    // Optional third argument: printer_forms.bin with the server's
    // user-defined paper forms (e.g. Epson custom paper sizes, which live in
    // the machine-global forms database instead of the DEVMODE). Recreate
    // them first so the DEVMODE's form reference resolves on this machine.
    int added = 0;
    int existed = 0;
    int formsFailed = 0;
    int deletedForms = 0;
    int deleteFailed = 0;
    if (argcW >= 4) {
        FILE* ff = _wfopen(argv[3], L"rb");
        if (!ff) {
            printf("forms-open-failed\n");
        } else {
            fseek(ff, 0, SEEK_END);
            long flen = ftell(ff);
            fseek(ff, 0, SEEK_SET);
            std::vector<unsigned char> fbytes(static_cast<size_t>(flen));
            if (flen >= 4 && fread(fbytes.data(), 1, fbytes.size(), ff) == fbytes.size()) {
                fclose(ff);
                size_t pos = 0;
                DWORD count = 0;
                memcpy(&count, &fbytes[pos], sizeof(count));
                pos += sizeof(count);
                auto toLower = [](std::wstring s) {
                    for (wchar_t& ch : s) {
                        ch = static_cast<wchar_t>(::towlower(ch));
                    }
                    return s;
                };
                std::vector<std::wstring> keepForms;
                for (DWORD i = 0; i < count && pos + 4 <= fbytes.size(); ++i) {
                    DWORD nameChars = 0;
                    memcpy(&nameChars, &fbytes[pos], sizeof(nameChars));
                    pos += sizeof(nameChars);
                    if (pos + nameChars * sizeof(wchar_t) + 6 * sizeof(long) > fbytes.size()) {
                        break;
                    }
                    wchar_t nameBuf[256] = {0};
                    if (nameChars >= 256) {
                        formsFailed++;
                        pos += nameChars * sizeof(wchar_t) + 6 * sizeof(long);
                        continue;
                    }
                    memcpy(nameBuf, &fbytes[pos], nameChars * sizeof(wchar_t));
                    keepForms.push_back(toLower(nameBuf));
                    pos += nameChars * sizeof(wchar_t);
                    FORM_INFO_1W form;
                    ZeroMemory(&form, sizeof(form));
                    form.pName = nameBuf;
                    memcpy(&form.Size.cx, &fbytes[pos], sizeof(long));      pos += sizeof(long);
                    memcpy(&form.Size.cy, &fbytes[pos], sizeof(long));      pos += sizeof(long);
                    memcpy(&form.ImageableArea.left, &fbytes[pos], sizeof(long));   pos += sizeof(long);
                    memcpy(&form.ImageableArea.top, &fbytes[pos], sizeof(long));    pos += sizeof(long);
                    memcpy(&form.ImageableArea.right, &fbytes[pos], sizeof(long));  pos += sizeof(long);
                    memcpy(&form.ImageableArea.bottom, &fbytes[pos], sizeof(long)); pos += sizeof(long);
                    if (AddFormW(hPrinter, 1, reinterpret_cast<LPBYTE>(&form))) {
                        added++;
                    } else {
                        const DWORD err = GetLastError();
                        // Existing forms may surface as ERROR_FILE_EXISTS (80)
                        // or ERROR_ALREADY_EXISTS (183) depending on version.
                        if (err == ERROR_FILE_EXISTS || err == ERROR_ALREADY_EXISTS) {
                            existed++;
                        } else {
                            formsFailed++;
                            printf("forms-add-failed err=%lu\n", err);
                        }
                    }
                }

                // Sync deletion: remove user-created forms this machine still
                // has but the server package no longer distributes, so the
                // client matches the server. Guards:
                //  - only when the payload actually carries forms (count > 0);
                //  - FORM_BUILTIN forms are never touched;
                //  - forms referenced by a driver (forms-registry refcount
                //    dword at offset 28 != 0) are never touched;
                //  - forms absent from the local registry (unknown
                //    provenance) are left alone.
                if (count > 0) {
                    const wchar_t* kFormsKeyPath =
                        L"SYSTEM\\CurrentControlSet\\Control\\Print\\Forms";
                    DWORD enumNeeded = 0;
                    DWORD enumReturned = 0;
                    EnumFormsW(hPrinter, 1, NULL, 0, &enumNeeded, &enumReturned);
                    if (enumNeeded > 0) {
                        std::vector<unsigned char> enumBuf(
                            static_cast<size_t>(enumNeeded) + 128, 0);
                        if (EnumFormsW(hPrinter, 1, enumBuf.data(),
                                       static_cast<DWORD>(enumBuf.size()),
                                       &enumNeeded, &enumReturned)) {
                            const FORM_INFO_1W* forms =
                                reinterpret_cast<const FORM_INFO_1W*>(enumBuf.data());
                            for (DWORD i = 0; i < enumReturned; ++i) {
                                if (!forms[i].pName || !forms[i].pName[0]) {
                                    continue;
                                }
                                if (forms[i].Flags & FORM_BUILTIN) {
                                    continue;
                                }
                                const std::wstring lowerName = toLower(forms[i].pName);
                                bool kept = false;
                                for (const std::wstring& keep : keepForms) {
                                    if (keep == lowerName) {
                                        kept = true;
                                        break;
                                    }
                                }
                                if (kept) {
                                    continue;
                                }
                                unsigned char refBlob[96] = {0};
                                DWORD refSize = sizeof(refBlob);
                                DWORD refType = 0;
                                if (::RegGetValueW(HKEY_LOCAL_MACHINE, kFormsKeyPath,
                                                   forms[i].pName, RRF_RT_REG_BINARY,
                                                   &refType, refBlob, &refSize) != ERROR_SUCCESS ||
                                    refSize < 32) {
                                    continue;
                                }
                                LONG refCount = 0;
                                memcpy(&refCount, refBlob + 28, sizeof(refCount));
                                if (refCount != 0) {
                                    continue;
                                }
                                if (DeleteFormW(hPrinter, forms[i].pName)) {
                                    deletedForms++;
                                } else {
                                    deleteFailed++;
                                    printf("forms-delete-failed err=%lu name=%ls\n",
                                           GetLastError(), forms[i].pName);
                                }
                            }
                        }
                    }
                }
                printf("forms-added=%d forms-exist=%d forms-failed=%d "
                       "forms-deleted=%d forms-delete-failed=%d\n",
                       added, existed, formsFailed, deletedForms, deleteFailed);
            } else {
                fclose(ff);
                printf("forms-read-failed\n");
            }
        }
    }

    // Optional fourth argument: printer_driverdata.bin with the server
    // queue's driver-private registry data (Seagull/TSC named label stocks,
    // presets, cleaning/status options live under PrinterDriverData and are
    // not part of the DEVMODE). Values are merged in: existing ones are
    // overwritten, others are left untouched, nothing is deleted.
    if (argcW >= 5) {
        FILE* fd = _wfopen(argv[4], L"rb");
        if (!fd) {
            printf("driverdata-open-failed\n");
        } else {
            fseek(fd, 0, SEEK_END);
            long dlen = ftell(fd);
            fseek(fd, 0, SEEK_SET);
            std::vector<unsigned char> dbytes(static_cast<size_t>(dlen));
            bool dataOk = dlen >= 4 &&
                          fread(dbytes.data(), 1, dbytes.size(), fd) == dbytes.size();
            fclose(fd);
            if (!dataOk) {
                printf("driverdata-read-failed\n");
            } else {
                std::wstring baseSubKey =
                    std::wstring(L"SYSTEM\\CurrentControlSet\\Control\\Print\\Printers\\") +
                    printerName + L"\\PrinterDriverData";
                size_t dpos = 0;
                DWORD entryCount = 0;
                memcpy(&entryCount, &dbytes[dpos], sizeof(entryCount));
                dpos += sizeof(entryCount);
                int written = 0;
                int ddFailed = 0;
                auto readDword = [&](DWORD* out) {
                    if (dpos + sizeof(DWORD) > dbytes.size()) return false;
                    memcpy(out, &dbytes[dpos], sizeof(DWORD));
                    dpos += sizeof(DWORD);
                    return true;
                };
                auto readString = [&](std::wstring* out) {
                    DWORD chars = 0;
                    if (!readDword(&chars)) return false;
                    if (dpos + chars * sizeof(wchar_t) > dbytes.size()) return false;
                    out->assign(reinterpret_cast<const wchar_t*>(&dbytes[dpos]), chars);
                    dpos += chars * sizeof(wchar_t);
                    return true;
                };
                for (DWORD e = 0; e < entryCount && dpos < dbytes.size(); ++e) {
                    std::wstring subPath;
                    std::wstring valueName;
                    DWORD type = 0;
                    DWORD dataLen = 0;
                    if (!readString(&subPath) || !readString(&valueName) ||
                        !readDword(&type) || !readDword(&dataLen) ||
                        dpos + dataLen > dbytes.size()) {
                        ddFailed++;
                        break;
                    }
                    // Defensive: only write inside the two exported subtrees.
                    const bool allowed = (subPath.compare(0, 8, L"Settings") == 0) ||
                                         (subPath.compare(0, 7, L"Presets") == 0);
                    if (!allowed || valueName.empty() || dataLen > 16 * 1024 * 1024) {
                        dpos += dataLen;
                        ddFailed++;
                        continue;
                    }
                    HKEY key = nullptr;
                    const std::wstring fullPath = baseSubKey + L"\\" + subPath;
                    if (::RegCreateKeyExW(HKEY_LOCAL_MACHINE, fullPath.c_str(), 0,
                                          nullptr, REG_OPTION_NON_VOLATILE,
                                          KEY_SET_VALUE | KEY_WOW64_64KEY,
                                          nullptr, &key, nullptr) == ERROR_SUCCESS) {
                        const BOOL badType = (type != REG_SZ && type != REG_EXPAND_SZ &&
                                              type != REG_BINARY && type != REG_DWORD &&
                                              type != REG_QWORD);
                        if (!badType &&
                            ::RegSetValueExW(key, valueName.c_str(), 0, type,
                                             dbytes.data() + dpos, dataLen) == ERROR_SUCCESS) {
                            written++;
                        } else {
                            ddFailed++;
                        }
                        ::RegCloseKey(key);
                    } else {
                        ddFailed++;
                    }
                    dpos += dataLen;
                }
                printf("driverdata-written=%d driverdata-failed=%d\n", written, ddFailed);
            }
        }
    }

    // The installed driver reports the DEVMODE size it expects. When it
    // differs from the payload, the client is running a different driver
    // (e.g. the inbox Microsoft PS Class Driver for a CAPT server queue) and
    // a byte-exact apply is impossible — the vendor-private dmDriverExtra
    // area only makes sense to its own driver. The standard public DEVMODEW
    // fields (paper size, orientation, copies, ...) are driver-independent
    // though: map those onto the client driver's own default DEVMODE, let
    // the driver validate, then set as the queue defaults.
    int required = DocumentPropertiesW(NULL, hPrinter,
                                       const_cast<LPWSTR>(printerName),
                                       NULL, NULL, 0);
    if (required != static_cast<int>(bytes.size())) {
        const DEVMODEW* src = reinterpret_cast<const DEVMODEW*>(bytes.data());
        // Offsets of the standard public fields inside DEVMODEW (dmDeviceName
        // is 32 WCHARs: dmFields sits at 72, the paper union at 76).
        static const struct { DWORD flag; WORD offset; WORD size; } kMapFields[] = {
            {DM_ORIENTATION,    76, 2},
            {DM_PAPERSIZE,      78, 2},
            {DM_PAPERLENGTH,    80, 2},
            {DM_PAPERWIDTH,     82, 2},
            {DM_SCALE,          84, 2},
            {DM_COPIES,         86, 2},
            {DM_DEFAULTSOURCE,  88, 2},
            {DM_PRINTQUALITY,   90, 2},
            {DM_COLOR,          92, 2},
            {DM_DUPLEX,         94, 2},
            {DM_YRESOLUTION,    96, 2},
            {DM_TTOPTION,       98, 2},
            {DM_COLLATE,       100, 2},
        };
        DEVMODEW* dst = static_cast<DEVMODEW*>(LocalAlloc(LPTR, required + 64));
        if (!dst) {
            ClosePrinter(hPrinter);
            printf("alloc-failed\n");
            return 8;
        }
        if (!DocumentPropertiesW(NULL, hPrinter, const_cast<LPWSTR>(printerName),
                                 dst, NULL, DM_OUT_BUFFER)) {
            printf("mapping-default-failed err=%lu\n", GetLastError());
            LocalFree(dst);
            ClosePrinter(hPrinter);
            return 7;
        }
        // Copy a field only when the server payload carries it AND the local
        // driver actually supports it (its default DEVMODE declares support
        // via dmFields) — a driver that ignores duplex never gets duplex.
        // The payload's dmSize bounds the valid public area: a minimal/old
        // driver DEVMODE may end before the trailing union members, and the
        // bytes beyond dmSize belong to the vendor's private area.
        DWORD applied = 0;
        for (const auto& field : kMapFields) {
            if ((src->dmFields & field.flag) && (dst->dmFields & field.flag) &&
                dmSize >= field.offset + field.size) {
                memcpy(reinterpret_cast<BYTE*>(dst) + field.offset,
                       reinterpret_cast<const BYTE*>(src) + field.offset,
                       field.size);
                applied |= field.flag;
            }
        }
        if ((src->dmFields & DM_FORMNAME) && (dst->dmFields & DM_FORMNAME) &&
            dmSize >= 166 && src->dmFormName[0] != 0) {
            // Custom paper rides on the machine-global forms database, which
            // the forms step above already synced — so the server's form
            // name resolves on this machine regardless of driver.
            memcpy(dst->dmFormName, src->dmFormName, sizeof(dst->dmFormName));
            dst->dmFormName[31] = 0;
            applied |= DM_FORMNAME;
        }
        if (applied == 0) {
            printf("size-mismatch required=%d payload=%d no-mappable-fields\n",
                   required, static_cast<int>(bytes.size()));
            LocalFree(dst);
            ClosePrinter(hPrinter);
            return 7;
        }
        dst->dmFields |= applied;
        // Let the client driver validate/normalise the merged values (it
        // clamps paper IDs, resolves the form name to its local index, ...).
        DEVMODEW* validated = static_cast<DEVMODEW*>(LocalAlloc(LPTR, required + 64));
        DEVMODEW* useDm = dst;
        if (validated) {
            const LONG normalized = DocumentPropertiesW(
                NULL, hPrinter, const_cast<LPWSTR>(printerName),
                validated, dst, DM_IN_BUFFER | DM_OUT_BUFFER);
            if (normalized >= 0) {
                useDm = validated;
            } else {
                printf("mapping-validate-failed err=%lu (applying raw merge)\n",
                       GetLastError());
            }
        }
        BYTE* infoBuffer = static_cast<BYTE*>(LocalAlloc(LPTR, 256));
        if (!infoBuffer) {
            LocalFree(validated);
            LocalFree(dst);
            ClosePrinter(hPrinter);
            printf("alloc-failed\n");
            return 8;
        }
        *reinterpret_cast<DEVMODEW**>(infoBuffer) = useDm;
        const BOOL okGlobal = SetPrinterW(hPrinter, 8, infoBuffer, 0);
        const BOOL okPerUser = SetPrinterW(hPrinter, 9, infoBuffer, 0);
        printf("mapped-devmode required=%d payload=%d fields=0x%lx global=%d perUser=%d\n",
               required, static_cast<int>(bytes.size()),
               applied, okGlobal ? 1 : 0, okPerUser ? 1 : 0);
        if (!okGlobal || !okPerUser) {
            printf("setprinter-failed err=%lu\n", GetLastError());
        }
        LocalFree(infoBuffer);
        LocalFree(validated);
        LocalFree(dst);
        ClosePrinter(hPrinter);
        return (okGlobal && okPerUser) ? 0 : 9;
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
