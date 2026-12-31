#include "scanner.h"

#include <wia.h>
#include <wincodec.h>

#include <algorithm>
#include <cstring>
#include <cstdio>
#include <cwchar>
#include <cwctype>

#pragma comment(lib, "Ole32.lib")
#pragma comment(lib, "Oleaut32.lib")
#pragma comment(lib, "Windowscodecs.lib")

namespace {

// WIA_DIP_DEV_TYPE is the STI device type: 1 = scanner, 2 = camera, 3 = video.
constexpr LONG kStiDeviceTypeScanner = 1;

// WIA property IDs (from WiaDef.h; WIA_DIP_DEV_TYPE is 5, NOT 2 — 2 is
// WIA_DIP_DEV_ID, a BSTR, which silently failed the type filter before).
constexpr PROPID kWiaDipDevType = WIA_DIP_DEV_TYPE;
constexpr PROPID kWiaDipDevId = WIA_DIP_DEV_ID;
constexpr PROPID kWiaDpsDocumentHandlingSelect = 3088;
constexpr PROPID kWiaIpsCurrentIntent = 6146;
constexpr PROPID kWiaIpsXRes = 6147;
constexpr PROPID kWiaIpsYRes = 6148;
constexpr PROPID kWiaIpaItemCategory = 4125;

// WIA_IPS_CUR_INTENT values.
constexpr LONG kIntentUnspecified = 0;
constexpr LONG kIntentColor = 1;
constexpr LONG kIntentGrayscale = 2;
constexpr LONG kIntentText = 4;

// WIA_DPS_DOCUMENT_HANDLING_SELECT values.
constexpr LONG kFeeder = 0x0001;
constexpr LONG kFlatbed = 0x0002;

// WIA item category GUIDs (WiaDef.h).
// {FB607B1F-43F3-488B-855B-FB703EC342A6}
constexpr GUID kWiaCategoryFlatbed = {0xfb607b1f, 0x43f3, 0x488b, {0x85, 0x5b, 0xfb, 0x70, 0x3e, 0xc3, 0x42, 0xa6}};
// {FE131934-F84C-42AD-8DA4-6129CDDD7288}
constexpr GUID kWiaCategoryFeeder = {0xfe131934, 0xf84c, 0x42ad, {0x8d, 0xa4, 0x61, 0x29, 0xcd, 0xdd, 0x72, 0x88}};

// COM RAII guard.
class ComGuard {
public:
    ComGuard() {
        const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        // RPC_E_CHANGED_MODE means the thread is already bound to a different
        // apartment (e.g. STA). COM is still usable there - we just must not
        // change the mode, so treat it as initialised without uninitialising.
        initialized_ = SUCCEEDED(hr);
        needsUninit_ = (hr == S_OK || hr == S_FALSE);
    }
    ~ComGuard() { if (needsUninit_) ::CoUninitialize(); }
    bool ok() const { return initialized_; }
private:
    bool initialized_ = false;
    bool needsUninit_ = false;
};

template <typename T>
class ComPtr {
public:
    ComPtr() : p_(nullptr) {}
    explicit ComPtr(T* p) : p_(p) {}
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& other) noexcept : p_(other.p_) { other.p_ = nullptr; }
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (p_ != other.p_) { Reset(); p_ = other.p_; other.p_ = nullptr; }
        return *this;
    }
    ~ComPtr() { Reset(); }
    void Reset() { if (p_) { p_->Release(); p_ = nullptr; } }
    T** operator&() { Reset(); return &p_; }
    T* Get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
private:
    T* p_;
};

bool ReadLongProperty(IWiaPropertyStorage* storage, PROPID id, LONG* out) {
    PROPSPEC spec{};
    spec.ulKind = PRSPEC_PROPID;
    spec.propid = id;
    PROPVARIANT var{};
    PropVariantInit(&var);
    if (FAILED(storage->ReadMultiple(1, &spec, &var)) || var.vt == VT_EMPTY) {
        PropVariantClear(&var);
        return false;
    }
    LONG value = 0;
    if (var.vt == VT_I4) value = var.lVal;
    else if (var.vt == VT_I2) value = var.iVal;
    else if (var.vt == VT_UI4) value = static_cast<LONG>(var.ulVal);
    else { PropVariantClear(&var); return false; }
    PropVariantClear(&var);
    *out = value;
    return true;
}

void WriteLongProperty(IWiaPropertyStorage* storage, PROPID id, LONG value) {
    PROPSPEC spec{};
    spec.ulKind = PRSPEC_PROPID;
    spec.propid = id;
    PROPVARIANT var{};
    PropVariantInit(&var);
    var.vt = VT_I4;
    var.lVal = value;
    storage->WriteMultiple(1, &spec, &var, 2);
    PropVariantClear(&var);
}

void WriteGuidProperty(IWiaPropertyStorage* storage, PROPID id, const GUID& guid) {
    PROPSPEC spec{};
    spec.ulKind = PRSPEC_PROPID;
    spec.propid = id;
    PROPVARIANT var{};
    PropVariantInit(&var);
    var.vt = VT_CLSID;
    var.puuid = static_cast<CLSID*>(::CoTaskMemAlloc(sizeof(CLSID)));
    if (var.puuid != nullptr) {
        *var.puuid = guid;
        storage->WriteMultiple(1, &spec, &var, 3);
    }
    PropVariantClear(&var);
}

std::wstring ReadStringProperty(IWiaPropertyStorage* storage, PROPID id) {
    PROPSPEC spec{};
    spec.ulKind = PRSPEC_PROPID;
    spec.propid = id;
    PROPVARIANT var{};
    PropVariantInit(&var);
    if (FAILED(storage->ReadMultiple(1, &spec, &var))) {
        PropVariantClear(&var);
        return std::wstring();
    }
    std::wstring result;
    if (var.vt == VT_BSTR) result = var.bstrVal;
    PropVariantClear(&var);
    return result;
}

// Creates an in-memory IStream over a heap buffer (the stream takes ownership
// of the allocated HGlobal).
HRESULT CreateMemoryStream(const BYTE* data, std::size_t size, IStream** out) {
    HGLOBAL mem = ::GlobalAlloc(GMEM_MOVEABLE, size);
    if (mem == nullptr) return E_OUTOFMEMORY;
    void* locked = ::GlobalLock(mem);
    if (locked == nullptr) { ::GlobalFree(mem); return E_FAIL; }
    std::memcpy(locked, data, size);
    ::GlobalUnlock(mem);
    return ::CreateStreamOnHGlobal(mem, TRUE, out);
}

// Decodes any WIC-supported image (BMP/PNG/..., any bit depth incl. 1/8bpp
// palettised, top-down DIBs, BITFIELDS masks) to 24bpp and encodes it as JPEG.
// JPEG input is handed through verbatim. Returns an empty vector on failure.
std::vector<unsigned char> EncodeImageBytesToJpeg(const BYTE* data, std::size_t size) {
    if (data == nullptr || size < 2) return {};
    // Already JPEG: hand the bytes straight through.
    if (data[0] == 0xFF && data[1] == 0xD8) {
        return std::vector<unsigned char>(data, data + size);
    }

    ComGuard com;
    IWICImagingFactory* factoryRaw = nullptr;
    HRESULT hr = ::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_IWICImagingFactory, reinterpret_cast<void**>(&factoryRaw));
    if (FAILED(hr)) return {};
    ComPtr<IWICImagingFactory> factory(factoryRaw);

    ComPtr<IStream> stream;
    hr = CreateMemoryStream(data, size, &stream);
    if (FAILED(hr) || !stream) return {};

    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr) || !decoder) return {};

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame) return {};

    ComPtr<IWICFormatConverter> converter;
    hr = factory->CreateFormatConverter(&converter);
    if (FAILED(hr) || !converter) return {};
    hr = converter->Initialize(frame.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone,
                               nullptr, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) return {};

    ComPtr<IStream> outStream;
    hr = ::CreateStreamOnHGlobal(nullptr, TRUE, &outStream);
    if (FAILED(hr)) return {};

    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &encoder);
    if (FAILED(hr)) return {};
    encoder->Initialize(outStream.Get(), WICBitmapEncoderNoCache);

    ComPtr<IWICBitmapFrameEncode> frameEnc;
    ComPtr<IPropertyBag2> props;
    encoder->CreateNewFrame(&frameEnc, &props);
    frameEnc->Initialize(props.Get());
    UINT width = 0, height = 0;
    frame->GetSize(&width, &height);
    frameEnc->SetSize(width, height);
    frameEnc->WriteSource(converter.Get(), nullptr);
    if (FAILED(frameEnc->Commit()) || FAILED(encoder->Commit())) return {};

    STATSTG stat{};
    outStream->Stat(&stat, STATFLAG_NONAME);
    std::vector<unsigned char> jpeg(static_cast<std::size_t>(stat.cbSize.QuadPart));
    LARGE_INTEGER zero{};
    zero.QuadPart = 0;
    outStream->Seek(zero, STREAM_SEEK_SET, nullptr);
    ULONG read = 0;
    outStream->Read(jpeg.data(), static_cast<ULONG>(jpeg.size()), &read);
    jpeg.resize(read);
    return jpeg;
}

// Encodes a raw DIB (BITMAPINFOHEADER + optional palette + pixels, no file
// header - the layout WIA hands over in a TYMED_HGLOBAL transfer) by wrapping
// it in a minimal BMP file container and letting the WIC decoder handle it.
// This covers every bit depth the previous hand-rolled 24/32bpp path missed.
std::vector<unsigned char> EncodeDibToJpeg(const BYTE* dib, std::size_t dibSize) {
    if (dib == nullptr || dibSize < sizeof(BITMAPINFOHEADER)) return {};
    const BITMAPINFOHEADER* bih = reinterpret_cast<const BITMAPINFOHEADER*>(dib);
    if (bih->biWidth <= 0 || bih->biHeight == 0) return {};
    if (bih->biCompression != BI_RGB && bih->biCompression != BI_BITFIELDS) return {};

    std::size_t pixelOffset = bih->biSize;
    if (bih->biCompression == BI_BITFIELDS) pixelOffset += 3 * sizeof(DWORD);
    if (bih->biBitCount <= 8) {
        const std::size_t entries = bih->biClrUsed != 0
            ? static_cast<std::size_t>(bih->biClrUsed)
            : (static_cast<std::size_t>(1) << bih->biBitCount);
        pixelOffset += entries * sizeof(RGBQUAD);
    }
    if (dibSize < pixelOffset) return {};

    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4D42;  // "BM"
    fh.bfSize = static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + dibSize);
    fh.bfOffBits = static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + pixelOffset);

    std::vector<unsigned char> bmp;
    bmp.reserve(sizeof(BITMAPFILEHEADER) + dibSize);
    const BYTE* fhBytes = reinterpret_cast<const BYTE*>(&fh);
    bmp.insert(bmp.end(), fhBytes, fhBytes + sizeof(BITMAPFILEHEADER));
    bmp.insert(bmp.end(), dib, dib + dibSize);
    return EncodeImageBytesToJpeg(bmp.data(), bmp.size());
}

// Sniffs a transfer buffer's header and converts it to JPEG. Drivers do not
// always honour the requested WIA_IPA_FORMAT - HP's simplified driver may
// deliver BMP DIB data, JPEG or PNG despite the format being set to BMP.
std::vector<unsigned char> EncodeScanBufferToJpeg(const BYTE* data, std::size_t size) {
    if (data == nullptr || size < 2) return {};
    const bool isJpeg = data[0] == 0xFF && data[1] == 0xD8;
    const bool isBmp = data[0] == 'B' && data[1] == 'M';
    const bool isPng = size >= 8 && data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G';
    if (!isJpeg && !isBmp && !isPng) return EncodeDibToJpeg(data, size);
    return EncodeImageBytesToJpeg(data, size);
}

// Reads a BMP file written by a TYMED_FILE WIA transfer (BITMAPFILEHEADER +
// DIB) and encodes its pixels to JPEG.
std::vector<unsigned char> EncodeBmpFileToJpeg(const wchar_t* path, std::wstring* errorText) {
    FILE* file = nullptr;
    if (_wfopen_s(&file, path, L"rb") != 0 || file == nullptr) {
        if (errorText) *errorText = L"Scanned BMP file could not be opened.";
        return {};
    }
    std::vector<unsigned char> fileData;
    if (::fseek(file, 0, SEEK_END) == 0) {
        const long size = ::ftell(file);
        if (size > 0) {
            ::fseek(file, 0, SEEK_SET);
            fileData.resize(static_cast<std::size_t>(size));
            const std::size_t read = ::fread(fileData.data(), 1, fileData.size(), file);
            fileData.resize(read);
        }
    }
    ::fclose(file);
    if (fileData.size() < sizeof(BITMAPFILEHEADER)) {
        if (errorText) *errorText = L"Scanned BMP file is truncated.";
        return {};
    }
    BITMAPFILEHEADER header{};
    std::memcpy(&header, fileData.data(), sizeof(header));
    if (header.bfType != 0x4D42) {  // "BM"
        if (errorText) *errorText = L"Scanned file is not a BMP image.";
        return {};
    }
    // BITMAPFILEHEADER is packed to 14 bytes; the DIB follows immediately.
    return EncodeImageBytesToJpeg(fileData.data(), fileData.size());
}

}  // namespace

std::vector<ScannerDevice> EnumerateScanners(std::wstring* errorText) {
    std::vector<ScannerDevice> devices;
    ComGuard com;
    if (!com.ok()) {
        if (errorText) *errorText = L"COM initialisation failed.";
        return devices;
    }

    ComPtr<IWiaDevMgr> devMgr;
    HRESULT hr = ::CoCreateInstance(CLSID_WiaDevMgr, nullptr, CLSCTX_LOCAL_SERVER,
                                    IID_IWiaDevMgr, reinterpret_cast<void**>(&devMgr));
    if (FAILED(hr)) {
        if (errorText) *errorText = FormatString(L"WIA is unavailable (0x%08X).", hr);
        return devices;
    }

    ComPtr<IEnumWIA_DEV_INFO> enumerator;
    hr = devMgr->EnumDeviceInfo(WIA_DEVINFO_ENUM_LOCAL, &enumerator);
    if (FAILED(hr) || !enumerator) {
        if (errorText) *errorText = L"No WIA devices could be enumerated.";
        return devices;
    }

    IWiaPropertyStorage* rawStorage = nullptr;
    ULONG fetched = 0;
    int totalSeen = 0;
    std::vector<std::wstring> skipped;
    while (SUCCEEDED(enumerator->Next(1, &rawStorage, &fetched)) && fetched == 1) {
        ComPtr<IWiaPropertyStorage> storage(rawStorage);
        ++totalSeen;
        LONG deviceType = 0;
        const bool typeKnown = ReadLongProperty(storage.Get(), kWiaDipDevType, &deviceType);
        // WIA_DIP_DEV_TYPE is a composite: HIWORD = StiDeviceType (1 = scanner),
        // LOWORD = device-specific subtype/flags (e.g. 0x00010002 on HP MFPs).
        const LONG stiType = typeKnown ? ((deviceType >> 16) & 0xFFFF) : kStiDeviceTypeScanner;
        // Include the device when it is a scanner, or when the type property
        // could not be read at all (better to expose a device than to hide it).
        if (!typeKnown || stiType == kStiDeviceTypeScanner) {
            ScannerDevice device;
            device.id = ReadStringProperty(storage.Get(), kWiaDipDevId);
            device.name = ReadStringProperty(storage.Get(), WIA_DIP_DEV_NAME);
            if (device.name.empty()) device.name = device.id;
            if (!device.id.empty()) devices.push_back(device);
        } else {
            std::wstring id = ReadStringProperty(storage.Get(), kWiaDipDevId);
            if (id.size() > 80) id = id.substr(0, 80) + L"...";
            skipped.push_back(FormatString(L"raw=0x%08X id=%s", deviceType, id.c_str()));
        }
        fetched = 0;
    }
    if (devices.empty()) {
        if (errorText) {
            if (!skipped.empty()) {
                std::wstring joined;
                for (const std::wstring& s : skipped) {
                    if (!joined.empty()) joined += L"; ";
                    joined += s;
                }
                *errorText = FormatString(L"%d WIA device(s) seen but all filtered out: %s",
                                          totalSeen, joined.c_str());
            } else {
                *errorText = FormatString(L"WIA service enumerated 0 local devices (%d checked).", totalSeen);
            }
        }
    }
    return devices;
}

bool PerformScan(const ScanOptions& options, std::vector<ScannedPage>* pages, std::wstring* errorText) {
    pages->clear();
    ComGuard com;
    if (!com.ok()) {
        if (errorText) *errorText = L"COM initialisation failed.";
        return false;
    }

    ComPtr<IWiaDevMgr> devMgr;
    HRESULT hr = ::CoCreateInstance(CLSID_WiaDevMgr, nullptr, CLSCTX_LOCAL_SERVER,
                                    IID_IWiaDevMgr, reinterpret_cast<void**>(&devMgr));
    if (FAILED(hr)) {
        if (errorText) *errorText = FormatString(L"WIA unavailable (0x%08X).", hr);
        return false;
    }

    ComPtr<IWiaItem> root;
    {
        BSTR bstrId = ::SysAllocString(options.deviceId.c_str());
        hr = devMgr->CreateDevice(bstrId, &root);
        ::SysFreeString(bstrId);
    }
    if (FAILED(hr) || !root) {
        if (errorText) *errorText = L"Scanner not found or unavailable (is it powered on and idle?).";
        return false;
    }

    // Configure resolution and colour intent on the root item.
    {
        ComPtr<IWiaPropertyStorage> props;
        if (SUCCEEDED(root->QueryInterface(IID_IWiaPropertyStorage, reinterpret_cast<void**>(&props)))) {
            WriteLongProperty(props.Get(), kWiaIpsCurrentIntent,
                              options.colorMode == 0 ? kIntentColor
                                                     : (options.colorMode == 1 ? kIntentGrayscale : kIntentText));
            WriteLongProperty(props.Get(), kWiaIpsXRes, static_cast<LONG>(options.dpi));
            WriteLongProperty(props.Get(), kWiaIpsYRes, static_cast<LONG>(options.dpi));
        }
    }

    // Find the scan source child (flatbed or feeder).
    ComPtr<IEnumWiaItem> itemEnum;
    hr = root->EnumChildItems(&itemEnum);
    if (FAILED(hr) || !itemEnum) {
        if (errorText) *errorText = L"Scanner has no transferable source.";
        return false;
    }

    ComPtr<IWiaItem> source;
    IWiaItem* firstTransferableRaw = nullptr;
    IWiaItem* rawChild = nullptr;
    ULONG childFetched = 0;
    while (SUCCEEDED(itemEnum->Next(1, &rawChild, &childFetched)) && childFetched == 1) {
        ComPtr<IWiaItem> child(rawChild);
        ComPtr<IWiaPropertyStorage> cprops;
        if (SUCCEEDED(child->QueryInterface(IID_IWiaPropertyStorage, reinterpret_cast<void**>(&cprops)))) {
            PROPSPEC spec{};
            spec.ulKind = PRSPEC_PROPID;
            spec.propid = kWiaIpaItemCategory;
            PROPVARIANT var{};
            PropVariantInit(&var);
            if (SUCCEEDED(cprops->ReadMultiple(1, &spec, &var)) && var.vt == VT_CLSID) {
                const GUID category = *var.puuid;
                if (category == kWiaCategoryFlatbed || category == kWiaCategoryFeeder) {
                    source = std::move(child);
                    PropVariantClear(&var);
                    break;
                }
            }
            PropVariantClear(&var);
        }
        // Remember the first transferable child (image/file, not a folder):
        // drivers without category properties still mark the real source.
        LONG itemType = 0;
        if (firstTransferableRaw == nullptr &&
            SUCCEEDED(child->GetItemType(&itemType)) &&
            (itemType & (WiaItemTypeImage | WiaItemTypeFile)) != 0 &&
            (itemType & WiaItemTypeFolder) == 0) {
            firstTransferableRaw = rawChild;
            firstTransferableRaw->AddRef();
        }
        childFetched = 0;
    }
    if (!source && firstTransferableRaw != nullptr) {
        source.Reset();
        source = ComPtr<IWiaItem>(firstTransferableRaw);
        firstTransferableRaw = nullptr;
    }
    if (firstTransferableRaw != nullptr) {
        firstTransferableRaw->Release();
        firstTransferableRaw = nullptr;
    }
    if (!source) {
        // Many drivers (e.g. HP's simplified scan drivers) expose the scan
        // source directly on the root device item, or without category
        // properties on children. The root item is always transferable, so
        // fall back to it instead of failing - a genuine transfer problem
        // will surface later with a concrete HRESULT from idtGetData.
        source = std::move(root);
    }

    // Select flatbed vs feeder on the source item, and set the transfer
    // properties explicitly: BMP format (same GUID as the WIC BMP container),
    // memory (HGLOBAL) transfer first.
    {
        ComPtr<IWiaPropertyStorage> sprops;
        if (SUCCEEDED(source->QueryInterface(IID_IWiaPropertyStorage, reinterpret_cast<void**>(&sprops)))) {
            WriteLongProperty(sprops.Get(), kWiaDpsDocumentHandlingSelect, options.duplex ? kFeeder : kFlatbed);
            WriteGuidProperty(sprops.Get(), WIA_IPA_FORMAT, GUID_ContainerFormatBmp);
            WriteLongProperty(sprops.Get(), WIA_IPA_TYMED, TYMED_HGLOBAL);
        }
    }

    // Transfer as an in-memory DIB (TYMED_HGLOBAL), then encode to JPEG.
    ComPtr<IWiaDataTransfer> transfer;
    hr = source->QueryInterface(IID_IWiaDataTransfer, reinterpret_cast<void**>(&transfer));
    if (FAILED(hr) || !transfer) {
        if (errorText) *errorText = L"Scanner does not support data transfer.";
        return false;
    }

    std::vector<unsigned char> jpeg;
    const HRESULT memHr = [&]() {
        STGMEDIUM medium{};
        medium.tymed = TYMED_HGLOBAL;
        const HRESULT hrTransfer = transfer->idtGetData(&medium, nullptr);
        if (SUCCEEDED(hrTransfer) && medium.hGlobal != nullptr) {
            void* locked = ::GlobalLock(medium.hGlobal);
            const std::size_t size = ::GlobalSize(medium.hGlobal);
            if (locked != nullptr) {
                jpeg = EncodeScanBufferToJpeg(reinterpret_cast<const BYTE*>(locked), size);
                ::GlobalUnlock(medium.hGlobal);
            }
        }
        if (medium.hGlobal != nullptr || medium.pUnkForRelease != nullptr) {
            ::ReleaseStgMedium(&medium);
        }
        return hrTransfer;
    }();

    if (jpeg.empty()) {
        // File-transfer fallback: plenty of drivers (HP simplified drivers
        // among them) only deliver via TYMED_FILE and fail memory transfer
        // with E_FAIL.
        wchar_t tempDir[MAX_PATH] = {};
        wchar_t tempFile[MAX_PATH] = {};
        if (::GetTempPathW(MAX_PATH, tempDir) > 0 && ::GetTempFileNameW(tempDir, L"prt", 0, tempFile) > 0) {
            ComPtr<IWiaPropertyStorage> sprops;
            if (SUCCEEDED(source->QueryInterface(IID_IWiaPropertyStorage, reinterpret_cast<void**>(&sprops)))) {
                WriteLongProperty(sprops.Get(), WIA_IPA_TYMED, TYMED_FILE);
            }
            STGMEDIUM fileMedium{};
            fileMedium.tymed = TYMED_FILE;
            const std::size_t pathBytes = (std::wcslen(tempFile) + 1) * sizeof(wchar_t);
            fileMedium.lpszFileName = static_cast<LPWSTR>(::CoTaskMemAlloc(pathBytes));
            if (fileMedium.lpszFileName != nullptr) {
                std::memcpy(fileMedium.lpszFileName, tempFile, pathBytes);
                const HRESULT fileHr = transfer->idtGetData(&fileMedium, nullptr);
                ::ReleaseStgMedium(&fileMedium);
                if (SUCCEEDED(fileHr)) {
                    jpeg = EncodeBmpFileToJpeg(tempFile, errorText);
                }
                ::DeleteFileW(tempFile);
                if (jpeg.empty()) {
                    if (errorText) {
                        *errorText = FormatString(
                            L"Scan transfer failed (memory 0x%08X, file 0x%08X).",
                            memHr, fileHr);
                    }
                    return false;
                }
            }
        }
        if (jpeg.empty()) {
            if (errorText) *errorText = FormatString(L"Scan transfer failed (0x%08X).", memHr);
            return false;
        }
    }

    ScannedPage page;
    page.jpeg = std::move(jpeg);
    pages->push_back(std::move(page));
    return true;
}

std::vector<unsigned char> BuildPdfFromJpegs(const std::vector<std::vector<unsigned char>>& jpegPages) {
    std::vector<unsigned char> pdf;
    if (jpegPages.empty()) return pdf;

    // Parse each JPEG's dimensions (SOF0/1/2/3 marker) so the PDF can set the
    // page size correctly without re-decoding.
    struct PageInfo { std::size_t offset; std::size_t length; int width; int height; };
    std::vector<PageInfo> pages;
    pages.reserve(jpegPages.size());
    std::vector<unsigned char> objects;
    std::size_t nextObject = 1;

    for (const auto& jpeg : jpegPages) {
        if (jpeg.size() < 4) continue;
        int width = 0, height = 0;
        std::size_t pos = 2;
        bool found = false;
        while (pos + 4 <= jpeg.size() && !found) {
            if (jpeg[pos] != 0xFF) { ++pos; continue; }
            const BYTE marker = jpeg[pos + 1];
            if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD9)) {
                pos += 2;
                continue;
            }
            if (pos + 4 > jpeg.size()) break;
            const unsigned short segLen = (jpeg[pos + 2] << 8) | jpeg[pos + 3];
            if ((marker >= 0xC0 && marker <= 0xC3) || (marker >= 0xC5 && marker <= 0xC7) ||
                (marker >= 0xC9 && marker <= 0xCB) || (marker >= 0xCD && marker <= 0xCF)) {
                if (pos + 9 <= jpeg.size()) {
                    height = (jpeg[pos + 5] << 8) | jpeg[pos + 6];
                    width = (jpeg[pos + 7] << 8) | jpeg[pos + 8];
                    found = true;
                }
            }
            pos += 2 + segLen;
        }
        if (!found) continue;
        PageInfo info;
        info.offset = objects.size();
        info.length = jpeg.size();
        info.width = width;
        info.height = height;
        pages.push_back(info);
        objects.insert(objects.end(), jpeg.begin(), jpeg.end());
        ++nextObject;  // each image is its own object
    }
    if (pages.empty()) return pdf;

    // Build object offsets table. Object N's stream data starts right after
    // object N-1's stream; we store absolute offsets into `objects` per page,
    // but for the xref we need the final byte offset in the PDF. We'll
    // assemble content and headers first to compute offsets.

    // Assemble the body: for each page, an image object + a page object.
    std::string body;
    body.reserve(objects.size() + pages.size() * 256);

    // Image object IDs: 1,2,... ; page object IDs: (n+1)..(2n); pages tree = 2n+1;
    // catalog = 2n+2. Offsets recorded as we append.
    const std::size_t n = pages.size();
    std::vector<std::size_t> imageObjId(n), pageObjId(n);
    for (std::size_t i = 0; i < n; ++i) { imageObjId[i] = i + 1; pageObjId[i] = n + i + 1; }
    const std::size_t pagesTreeId = 2 * n + 1;
    const std::size_t catalogId = 2 * n + 2;

    std::vector<std::size_t> xrefOffset;
    auto appendObj = [&](std::size_t id, const std::string& content) {
        xrefOffset.push_back(body.size());
        body += std::to_string(id) + " 0 obj\n" + content + "\nendobj\n";
    };

    std::size_t imageStreamOffset = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const PageInfo& p = pages[i];
        std::string obj = std::to_string(imageObjId[i]) + " 0 obj\n<< /Type /XObject /Subtype /Image /Width " +
            std::to_string(p.width) + " /Height " + std::to_string(p.height) +
            " /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length " +
            std::to_string(p.length) + " >>\nstream\n";
        xrefOffset.push_back(body.size());
        body += obj;
        body.append(reinterpret_cast<const char*>(objects.data() + p.offset), p.length);
        body += "\nendstream\nendobj\n";
    }

    const double kPtPerInch = 72.0;
    // Assume 96 DPI source for page sizing (display-accurate); scans embed
    // their real DPI in the JPEG, but 96 DPI keeps text legible at 1:1.
    const double kAssumedDpi = 96.0;
    for (std::size_t i = 0; i < n; ++i) {
        const PageInfo& p = pages[i];
        const double wPt = p.width / kAssumedDpi * kPtPerInch;
        const double hPt = p.height / kAssumedDpi * kPtPerInch;
        char buf[512];
        std::snprintf(buf, sizeof(buf),
            "%zu 0 obj\n<< /Type /Page /Parent %zu 0 R /MediaBox [0 0 %.2f %.2f] "
            "/Resources << /XObject << /Im%zu %zu 0 R >> >> /Contents %zu 0 R >>\nendobj\n",
            pageObjId[i], pagesTreeId, wPt, hPt, i + 1, imageObjId[i], 2 * n + 3 + i);
        appendObj(pageObjId[i], buf);
    }

    // Content streams: one per page (draw the image full-page).
    std::vector<std::size_t> contentObjId(n);
    for (std::size_t i = 0; i < n; ++i) {
        contentObjId[i] = 2 * n + 3 + i;
        const PageInfo& p = pages[i];
        const double wPt = p.width / kAssumedDpi * kPtPerInch;
        const double hPt = p.height / kAssumedDpi * kPtPerInch;
        char buf[256];
        std::snprintf(buf, sizeof(buf), "q %.2f 0 0 %.2f 0 0 cm /Im%zu Do Q", wPt, hPt, i + 1);
        std::string content = std::to_string(contentObjId[i]) + " 0 obj\n<< /Length " +
            std::to_string(std::strlen(buf)) + " >>\nstream\n" + buf + "\nendstream\nendobj\n";
        appendObj(contentObjId[i], content);
    }

    // Pages tree object.
    {
        std::string kids;
        for (std::size_t i = 0; i < n; ++i) {
            kids += std::to_string(pageObjId[i]) + " 0 R ";
        }
        std::string obj = std::to_string(pagesTreeId) + " 0 obj\n<< /Type /Pages /Kids [" +
            kids + "] /Count " + std::to_string(n) + " >>\nendobj\n";
        appendObj(pagesTreeId, obj);
    }
    // Catalog object.
    {
        std::string obj = std::to_string(catalogId) + " 0 obj\n<< /Type /Catalog /Pages " +
            std::to_string(pagesTreeId) + " 0 R >>\nendobj\n";
        appendObj(catalogId, obj);
    }

    // Assemble PDF: header + body + xref + trailer.
    std::string out;
    out += "%PDF-1.4\n";
    const std::size_t bodyStart = out.size();
    out += body;
    const std::size_t xrefStart = out.size();
    out += "xref\n0 " + std::to_string(catalogId + 1) + "\n";
    out += "0000000000 65535 f \n";
    for (std::size_t off : xrefOffset) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%010zu 00000 n \n", bodyStart + off);
        out += buf;
    }
    out += "trailer\n<< /Size " + std::to_string(catalogId + 1) + " /Root " +
        std::to_string(catalogId) + " 0 R >>\nstartxref\n" +
        std::to_string(xrefStart) + "\n%%EOF\n";

    pdf.assign(out.begin(), out.end());
    return pdf;
}

// ---------------------------------------------------------------------------
// Hardware scan-button bridge
// ---------------------------------------------------------------------------

namespace {

// Append-only diagnostic log for scan-button captures, kept next to the
// results so it travels with the same folder the web page reads.
void AppendScanButtonLog(const std::wstring& line) {
    FILE* file = nullptr;
    if (_wfopen_s(&file, (GetScanResultsDirectory() + L"\\scan_button.log").c_str(), L"a, ccs=UTF-8") != 0 || file == nullptr) {
        return;
    }
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    wchar_t stamp[64] = {};
    std::swprintf(stamp, 64, L"[%04u-%02u-%02u %02u:%02u:%02u] ",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::fwprintf(file, L"%s%s\n", stamp, line.c_str());
    ::fclose(file);
}

// Deletes scan results older than 7 days whenever a new capture lands.
void PurgeOldScanResults() {
    WIN32_FIND_DATAW data{};
    HANDLE find = ::FindFirstFileW((GetScanResultsDirectory() + L"\\*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) return;
    ULARGE_INTEGER cutoff;
    {
        FILETIME now = {};
        ::GetSystemTimeAsFileTime(&now);
        cutoff.LowPart = now.dwLowDateTime;
        cutoff.HighPart = now.dwHighDateTime;
        // 7 days in 100-ns intervals.
        cutoff.QuadPart -= 7ULL * 24ULL * 60ULL * 60ULL * 10000000ULL;
    }
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        ULARGE_INTEGER written;
        written.LowPart = data.ftLastWriteTime.dwLowDateTime;
        written.HighPart = data.ftLastWriteTime.dwHighDateTime;
        if (written.QuadPart < cutoff.QuadPart) {
            ::DeleteFileW((GetScanResultsDirectory() + L"\\" + data.cFileName).c_str());
        }
    } while (::FindNextFileW(find, &data));
    ::FindClose(find);
}

}  // namespace

std::wstring GetScanResultsDirectory() {
    wchar_t path[32768] = {};
    const DWORD len = ::GetModuleFileNameW(nullptr, path, 32768);
    std::wstring dir;
    if (len > 0 && len < 32768) {
        dir = path;
        const std::size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) dir.resize(slash);
        dir += L"\\ScanResults";
    }
    ::CreateDirectoryW(dir.c_str(), nullptr);  // no-op when it exists
    return dir;
}

bool RegisterScanButtonEvents(std::wstring* logText) {
    ComGuard com;
    if (!com.ok()) {
        if (logText) *logText = L"COM initialisation failed.";
        return false;
    }
    ComPtr<IWiaDevMgr> devMgr;
    HRESULT hr = ::CoCreateInstance(CLSID_WiaDevMgr, nullptr, CLSCTX_LOCAL_SERVER,
                                    IID_IWiaDevMgr, reinterpret_cast<void**>(&devMgr));
    if (FAILED(hr) || !devMgr) {
        if (logText) *logText = FormatString(L"WIA unavailable (0x%08X).", hr);
        return false;
    }

    // Callback command line: this EXE with the headless scan flag. WIA
    // appends the triggered device ID as the final argument.
    wchar_t exePath[32768] = {};
    const DWORD len = ::GetModuleFileNameW(nullptr, exePath, 32768);
    if (len == 0 || len >= 32768) {
        if (logText) *logText = L"Cannot determine the EXE path.";
        return false;
    }
    const std::wstring command = L"\"" + std::wstring(exePath) + L"\" --scan-button";
    BSTR bstrCommand = ::SysAllocString(command.c_str());

    // Hardware scan buttons report as one of the generic scan events; more
    // than one exists (different buttons / vendor quirks), register them all.
    const GUID eventGuids[] = {
        WIA_EVENT_SCAN_IMAGE,
        WIA_EVENT_SCAN_IMAGE2,
        WIA_EVENT_SCAN_IMAGE3,
        WIA_EVENT_SCAN_IMAGE4,
    };

    const std::vector<ScannerDevice> devices = EnumerateScanners(nullptr);
    int registered = 0;
    std::wstring failures;
    for (const ScannerDevice& device : devices) {
        BSTR bstrId = ::SysAllocString(device.id.c_str());
        bool deviceOk = true;
        for (const GUID& guid : eventGuids) {
            // Unregister first so a driver swap or moved device never leaves a
            // stale callback behind, then register fresh.
            devMgr->RegisterEventCallbackProgram(WIA_UNREGISTER_EVENT_CALLBACK, bstrId,
                                                 const_cast<GUID*>(&guid), nullptr, nullptr,
                                                 nullptr, nullptr);
            hr = devMgr->RegisterEventCallbackProgram(WIA_REGISTER_EVENT_CALLBACK, bstrId,
                                                      const_cast<GUID*>(&guid), nullptr,
                                                      bstrCommand, nullptr, nullptr);
            if (FAILED(hr)) deviceOk = false;
        }
        ::SysFreeString(bstrId);
        if (deviceOk) {
            ++registered;
        } else {
            if (!failures.empty()) failures += L"; ";
            failures += device.name;
        }
    }
    if (bstrCommand != nullptr) ::SysFreeString(bstrCommand);

    if (logText) {
        std::wstring names;
        for (const ScannerDevice& device : devices) {
            if (!names.empty()) names += L", ";
            names += device.name;
        }
        *logText = FormatString(L"%d scanner(s) [%s]%s", registered,
                                names.empty() ? L"-" : names.c_str(),
                                failures.empty() ? std::wstring() : L", failed: " + failures);
    }
    return registered > 0;
}

std::wstring RunScanButtonCapture(const std::wstring& deviceId, std::wstring* errorText) {
    // Pick the requested device, or the first scanner when the event handler
    // did not get one appended.
    std::wstring id = deviceId;
    if (id.empty()) {
        const std::vector<ScannerDevice> devices = EnumerateScanners(errorText);
        if (devices.empty()) {
            if (errorText && errorText->empty()) *errorText = L"No scanner found.";
            return std::wstring();
        }
        id = devices.front().id;
    }

    ScanOptions options;
    options.deviceId = id;
    options.dpi = 300;
    options.colorMode = 0;
    options.duplex = false;  // flatbed single page; ADF multi-page is a known gap

    std::vector<ScannedPage> pages;
    if (!PerformScan(options, &pages, errorText) || pages.empty()) {
        AppendScanButtonLog(L"scan FAILED: " + (errorText && !errorText->empty() ? *errorText : std::wstring(L"(no detail)")));
        return std::wstring();
    }

    // scan_YYYYMMDD_HHMMSS_mmm.jpg
    SYSTEMTIME st{};
    ::GetLocalTime(&st);
    wchar_t name[64] = {};
    std::swprintf(name, 64, L"scan_%04u%02u%02u_%02u%02u%02u_%03u.jpg",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    const std::wstring path = GetScanResultsDirectory() + L"\\" + name;
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (errorText) *errorText = FormatString(L"Cannot write %s (0x%08X).", path.c_str(), ::GetLastError());
        AppendScanButtonLog(L"scan FAILED: " + *errorText);
        return std::wstring();
    }
    DWORD written = 0;
    const BOOL ok = ::WriteFile(file, pages.front().jpeg.data(),
                                static_cast<DWORD>(pages.front().jpeg.size()), &written, nullptr);
    ::CloseHandle(file);
    if (!ok) {
        if (errorText) *errorText = FormatString(L"Write failed for %s.", path.c_str());
        AppendScanButtonLog(L"scan FAILED: " + *errorText);
        return std::wstring();
    }

    PurgeOldScanResults();
    AppendScanButtonLog(FormatString(L"scan OK: %s (%u bytes)", path.c_str(),
                                     static_cast<unsigned>(pages.front().jpeg.size())));
    return path;
}

std::vector<ScanResultFile> ListScanResults() {
    std::vector<ScanResultFile> results;
    WIN32_FIND_DATAW data{};
    HANDLE find = ::FindFirstFileW((GetScanResultsDirectory() + L"\\*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) return results;
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        const std::wstring name = data.cFileName;
        const std::wstring lower = [&]() {
            std::wstring copy = name;
            for (wchar_t& c : copy) c = static_cast<wchar_t>(::towlower(c));
            return copy;
        }();
        if (lower.size() > 4 && (lower.compare(lower.size() - 4, 4, L".jpg") == 0 ||
                                 lower.compare(lower.size() - 4, 4, L".pdf") == 0) &&
            lower.compare(lower.size() - 5, 5, L".jpeg") != 0) {
            ScanResultFile entry;
            entry.name = name;
            entry.size = (static_cast<unsigned long long>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
            entry.written = data.ftLastWriteTime;
            results.push_back(entry);
        }
    } while (::FindNextFileW(find, &data));
    ::FindClose(find);
    std::sort(results.begin(), results.end(), [](const ScanResultFile& a, const ScanResultFile& b) {
        const ULARGE_INTEGER ta{{a.written.dwLowDateTime, a.written.dwHighDateTime}};
        const ULARGE_INTEGER tb{{b.written.dwLowDateTime, b.written.dwHighDateTime}};
        return ta.QuadPart > tb.QuadPart;
    });
    return results;
}
