#include "label_encoder.h"

#include "gdi_plus_flat.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <objidl.h>

namespace {

constexpr int kSourceDpi = 300;  // kPdfRasterDpi in render_engine.cpp

// Local RAII for GDI+ bitmap handles (render_engine's ScopedGdi is private).
struct GdiPlusBitmapGuard {
    void* bitmap = nullptr;
    ~GdiPlusBitmapGuard() {
        if (bitmap != nullptr) {
            GdiPlusFlat::GetApi().disposeImage(bitmap);
        }
    }
};

// Reference-counted GDI+ session. The label encoders run BEFORE the raster
// render pipeline in PrintRendered, so they cannot rely on that path's
// Startup/Shutdown pair: every entry point here keeps its own session alive
// for the duration of its GDI+ work.
struct GdiPlusSessionGuard {
    bool active = false;
    explicit GdiPlusSessionGuard(std::wstring* errorText) {
        active = GdiPlusFlat::EnsureStarted(errorText);
    }
    ~GdiPlusSessionGuard() {
        if (active) {
            GdiPlusFlat::ReleaseStarted();
        }
    }
    GdiPlusSessionGuard(const GdiPlusSessionGuard&) = delete;
    GdiPlusSessionGuard& operator=(const GdiPlusSessionGuard&) = delete;
};

bool ContainsNameToken(const std::wstring& haystack,
                       const std::vector<const wchar_t*>& tokens) {
    const std::wstring lowered = ToLowerCopy(haystack);
    for (const wchar_t* token : tokens) {
        if (lowered.find(token) != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

// Decodes imageBytes into a 32bpp BGRA top-down bitmap. When targetWidth/Height
// are given, GDI+ scales the picture while drawing onto a white background
// (so alpha-transparent areas print as unburned dots).
bool DecodeImageToPixels(const std::vector<unsigned char>& imageBytes,
                         int targetWidth,
                         int targetHeight,
                         std::vector<unsigned char>* pixels,
                         std::wstring* errorText) {
    GdiPlusSessionGuard session(errorText);
    if (!session.active) {
        return false;
    }
    HGLOBAL handle = ::GlobalAlloc(GMEM_MOVEABLE, imageBytes.size());
    if (handle == nullptr) {
        if (errorText) *errorText = L"Out of memory while decoding the picture.";
        return false;
    }
    void* locked = ::GlobalLock(handle);
    if (locked == nullptr) {
        ::GlobalFree(handle);
        if (errorText) *errorText = L"Out of memory while decoding the picture.";
        return false;
    }
    std::memcpy(locked, imageBytes.data(), imageBytes.size());
    ::GlobalUnlock(handle);

    IStream* stream = nullptr;
    if (::CreateStreamOnHGlobal(handle, TRUE, &stream) != S_OK) {
        ::GlobalFree(handle);
        if (errorText) *errorText = L"Could not open the picture stream.";
        return false;
    }
    // stream now owns handle (fRelease = TRUE).

    GdiPlusBitmapGuard source;
    {
        void* bitmap = nullptr;
        if (GdiPlusFlat::GetApi().createBitmapFromStream(stream, &bitmap) != GdiPlusFlat::kStatusOk ||
            bitmap == nullptr) {
            stream->Release();
            if (errorText) *errorText = L"The picture could not be decoded by GDI+.";
            return false;
        }
        source.bitmap = bitmap;
    }
    stream->Release();

    if (targetWidth <= 0 || targetHeight <= 0) {
        unsigned int w = 0;
        unsigned int h = 0;
        GdiPlusFlat::GetApi().getImageWidth(source.bitmap, &w);
        GdiPlusFlat::GetApi().getImageHeight(source.bitmap, &h);
        if (w == 0 || h == 0) {
            if (errorText) *errorText = L"The picture has invalid dimensions.";
            return false;
        }
        targetWidth = static_cast<int>(w);
        targetHeight = static_cast<int>(h);
    }

    const int stride = targetWidth * 4;
    pixels->assign(static_cast<std::size_t>(stride) * static_cast<std::size_t>(targetHeight), 0);
    unsigned char* buffer = pixels->data();
    for (std::size_t i = 0; i < pixels->size(); i += 4) {
        buffer[i + 0] = 255;
        buffer[i + 1] = 255;
        buffer[i + 2] = 255;
        buffer[i + 3] = 255;
    }

    // Wrap our own buffer; the bitmap only borrows it, so dispose before the
    // vector goes out of scope (the guard below disposes at return time while
    // pixels lives longer in the caller — safe because we finish drawing
    // before returning).
    GdiPlusBitmapGuard target;
    {
        void* bitmap = nullptr;
        if (GdiPlusFlat::GetApi().createBitmapFromScan0(targetWidth, targetHeight, stride,
                                               GdiPlusFlat::kPixelFormat32bppARGB,
                                               buffer, &bitmap) != GdiPlusFlat::kStatusOk ||
            bitmap == nullptr) {
            if (errorText) *errorText = L"Could not allocate the label bitmap.";
            return false;
        }
        target.bitmap = bitmap;
    }

    // The Graphics must wrap the TARGET bitmap so drawing lands in our
    // pixel buffer. A Graphics from CreateCompatibleDC would draw onto the
    // DC's stock 1x1 monochrome surface, silently discarding everything and
    // leaving the buffer white.
    void* graphics = nullptr;
    bool ok = false;
    if (GdiPlusFlat::GetApi().getImageGraphicsContext(target.bitmap, &graphics) == GdiPlusFlat::kStatusOk &&
        graphics != nullptr) {
        GdiPlusFlat::GetApi().setInterpolationMode(graphics, GdiPlusFlat::kInterpolationModeHighQualityBicubic);
        ok = GdiPlusFlat::GetApi().drawImageRectI(graphics, source.bitmap, 0, 0, targetWidth, targetHeight) ==
             GdiPlusFlat::kStatusOk;
        GdiPlusFlat::GetApi().flush(graphics, GdiPlusFlat::kFlushIntentionSync);
        GdiPlusFlat::GetApi().deleteGraphics(graphics);
    } else {
        if (errorText) *errorText = L"Could not create the drawing surface.";
    }
    if (!ok && errorText != nullptr && errorText->empty()) {
        *errorText = L"The picture could not be drawn onto the label bitmap.";
    }
    return ok;
}

// Physical page size of the raster in dots on the print head.
void ComputeTargetDots(int pixelWidth,
                       int pixelHeight,
                       int dotsPerMm,
                       int maxWidthDots,
                       int* outWidth,
                       int* outHeight) {
    // Raster to head resolution conversion, e.g. 300 dpi raster -> 203 dpi
    // (8 dots/mm) head. The width is clamped to the head so receipt printers
    // (58 mm / 384 dots) do not clip content silently.
    const double scale = static_cast<double>(dotsPerMm) * 25.4 / static_cast<double>(kSourceDpi);
    int width = static_cast<int>(std::lround(pixelWidth * scale));
    int height = static_cast<int>(std::lround(pixelHeight * scale));
    if (width < 1) width = 1;
    if (height < 1) height = 1;
    if (maxWidthDots > 0 && width > maxWidthDots) {
        const double shrink = static_cast<double>(maxWidthDots) / static_cast<double>(width);
        width = maxWidthDots;
        height = std::max(1, static_cast<int>(std::lround(height * shrink)));
    }
    *outWidth = width;
    *outHeight = height;
}

// Converts 32bpp BGRA top-down pixels into packed 1-bit rows (MSB first,
// 1 = black dot) at the requested size using area-averaged downsampling.
void RasterToMono(const std::vector<unsigned char>& pixels,
                  int sourceWidth,
                  int sourceHeight,
                  int targetWidth,
                  int targetHeight,
                  std::vector<unsigned char>* mono,
                  int* rowBytes) {
    const int bytes = (targetWidth + 7) / 8;
    *rowBytes = bytes;
    mono->assign(static_cast<std::size_t>(bytes) * static_cast<std::size_t>(targetHeight), 0);
    unsigned char* out = mono->data();

    for (int ty = 0; ty < targetHeight; ++ty) {
        const int sy0 = static_cast<int>(static_cast<long long>(ty) * sourceHeight / targetHeight);
        const int sy1 = std::max(sy0 + 1,
                                 static_cast<int>(static_cast<long long>(ty + 1) * sourceHeight / targetHeight));
        unsigned char* row = out + static_cast<std::size_t>(ty) * bytes;
        for (int tx = 0; tx < targetWidth; ++tx) {
            const int sx0 = static_cast<int>(static_cast<long long>(tx) * sourceWidth / targetWidth);
            const int sx1 = std::max(sx0 + 1,
                                     static_cast<int>(static_cast<long long>(tx + 1) * sourceWidth / targetWidth));
            // Area average of the source block covering this dot.
            long long sum = 0;
            long long count = 0;
            for (int sy = sy0; sy < sy1; ++sy) {
                const unsigned char* line = pixels.data() + static_cast<std::size_t>(sy) * sourceWidth * 4;
                for (int sx = sx0; sx < sx1; ++sx) {
                    const unsigned char b = line[sx * 4 + 0];
                    const unsigned char g = line[sx * 4 + 1];
                    const unsigned char r = line[sx * 4 + 2];
                    // Luminance; the alpha channel is ignored because both
                    // producers (PDFium and the GDI+ white background) keep
                    // it opaque.
                    sum += (r * 299 + g * 587 + b * 114) / 1000;
                    ++count;
                }
            }
            const long long average = count > 0 ? sum / count : 255;
            if (average < 128) {  // dark pixel = burn the dot
                row[tx / 8] |= static_cast<unsigned char>(0x80 >> (tx % 8));
            }
        }
    }
}

void AppendEscPosRaster(const std::vector<unsigned char>& mono,
                        int rowBytes,
                        int height,
                        std::vector<unsigned char>* out) {
    // GS v 0 (raster bit image, m = 0 normal). Printer firmware accepts at
    // most 1663 rows per command, so long pages are split into bands; the
    // print head continues from the current position, leaving no gap.
    constexpr int kMaxRowsPerCommand = 1024;
    int offsetRow = 0;
    while (offsetRow < height) {
        const int rows = std::min(kMaxRowsPerCommand, height - offsetRow);
        out->insert(out->end(), {0x1D, 'v', '0', 0x00});
        out->push_back(static_cast<unsigned char>(rowBytes & 0xFF));          // xL
        out->push_back(static_cast<unsigned char>((rowBytes >> 8) & 0xFF));   // xH
        out->push_back(static_cast<unsigned char>(rows & 0xFF));              // yL
        out->push_back(static_cast<unsigned char>((rows >> 8) & 0xFF));       // yH
        const std::size_t begin = static_cast<std::size_t>(offsetRow) * rowBytes;
        out->insert(out->end(), mono.begin() + begin, mono.begin() + begin + static_cast<std::size_t>(rows) * rowBytes);
        offsetRow += rows;
    }
}

}  // namespace

LabelLanguage DetectLabelLanguage(const std::wstring& printerName,
                                  const std::wstring& driverName) {
    static const std::vector<const wchar_t*> kZplTokens = {
        L"zpl", L"zebra", L"zdesigner", L"gk888", L"gk420", L"gt800", L"gt820",
        L"gx430", L"zd42", L"zd62", L"zq52", L"105sl", L"zm400",
    };
    static const std::vector<const wchar_t*> kEscPosTokens = {
        L"esc/pos", L"escpos", L"esc-pos", L"tm-t", L"tm-m", L"tm-u", L"tm-p",
        L"tm-l", L"tm-h", L"pos58", L"pos-58", L"pos80", L"pos-80", L"58mm",
        L"80mm", L"xprinter", L"gprinter", L"gp-5", L"gp-8", L"goojprt",
        L"hprt", L"rinter", L"npp-", L"mpt-", L"rongta", L"rp326", L"rp58",
        L"rp80", L"ocpp", L"csn-a", L"thermal printer",
    };
    // Chinese vendors; ToLowerCopy preserves CJK characters, so these match
    // on the lowered string as-is.
    static const std::vector<const wchar_t*> kCjkEscPosTokens = {
        L"佳博", L"芯烨", L"容大", L"汉印", L"快麦", L"得力",
    };

    if (ContainsNameToken(driverName, kZplTokens) ||
        ContainsNameToken(printerName, kZplTokens)) {
        return LabelLanguage::Zpl;
    }
    if (ContainsNameToken(driverName, kEscPosTokens) ||
        ContainsNameToken(printerName, kEscPosTokens) ||
        ContainsNameToken(driverName, kCjkEscPosTokens) ||
        ContainsNameToken(printerName, kCjkEscPosTokens)) {
        return LabelLanguage::EscPos;
    }
    return LabelLanguage::None;
}

int InferEscPosHeadWidthDots(const std::wstring& printerName,
                             const std::wstring& driverName) {
    // The 58 mm head class: any queue or driver whose name advertises it.
    static const std::vector<const wchar_t*> k58mmTokens = {
        L"58mm", L"pos58", L"pos-58", L"gp-58", L"rp58", L"mpt-58",
    };
    if (ContainsNameToken(printerName, k58mmTokens) ||
        ContainsNameToken(driverName, k58mmTokens)) {
        return 384;
    }
    return 576;  // 80 mm head, the ESC/POS default
}

bool LooksLikeZplPayload(const std::vector<unsigned char>& data) {
    // ^XA is the ZPL start-of-format command; a few producers prefix other
    // ^-commands, so also scan the first bytes.
    if (data.size() >= 3 && data[0] == '^' && data[1] == 'X' && data[2] == 'A') {
        return true;
    }
    const std::size_t probe = (std::min)(data.size(), static_cast<std::size_t>(64));
    if (probe < 3) return false;
    const std::string head(data.begin(), data.begin() + probe);
    return head.find("^XA") != std::string::npos;
}

bool LooksLikeEscPosPayload(const std::vector<unsigned char>& data) {
    if (data.size() < 3 || data[0] != 0x1B) {
        return false;
    }
    // Common ESC/POS openers: ESC @ (init) or GS (0x1D) command groups.
    if (data[1] == '@') return true;
    if (data[1] == 0x1D) return true;
    return false;
}

bool EncodeLabelPage(LabelLanguage language,
                     const RenderPage& page,
                     int dotsPerMm,
                     int escPosMaxWidthDots,
                     std::vector<unsigned char>* out,
                     std::wstring* errorText) {
    if (out == nullptr) return false;
    out->clear();
    if (language != LabelLanguage::EscPos && language != LabelLanguage::Zpl) {
        if (errorText) *errorText = L"No label language selected.";
        return false;
    }
    if (dotsPerMm != 8 && dotsPerMm != 12) {
        if (errorText) *errorText = L"Unsupported label head resolution.";
        return false;
    }
    if (!page.hasRawPixels && !page.isImage) {
        // Text pages: let the caller fall back to the GDI path.
        if (errorText) *errorText = L"The page carries no raster content.";
        return false;
    }

    // ZPL sizes itself via ^PW; ESC/POS clamps to the detected head width
    // (384 dots for the 58 mm class, 576 for the 80 mm default).
    const int maxWidthDots = (language == LabelLanguage::EscPos) ? escPosMaxWidthDots : 0;
    int targetWidth = 0;
    int targetHeight = 0;
    std::vector<unsigned char> pixels;
    int sourceWidth = 0;
    int sourceHeight = 0;

    if (page.hasRawPixels) {
        sourceWidth = page.pixelWidth;
        sourceHeight = page.pixelHeight;
        pixels = page.rawPixels;
        ComputeTargetDots(page.pixelWidth, page.pixelHeight, dotsPerMm, maxWidthDots,
                          &targetWidth, &targetHeight);
    } else {
        // Pictures: decode and scale to head resolution in one GDI+ pass.
        // The session must be alive before any Gdip* call: this branch runs
        // outside the render pipeline's Startup/Shutdown pair.
        GdiPlusSessionGuard session(errorText);
        if (!session.active) {
            return false;
        }
        if (page.imageBytes.empty()) {
            if (errorText) *errorText = L"The picture payload is empty.";
            return false;
        }
        // Probe the natural size first so page proportions map correctly.
        HGLOBAL handle = ::GlobalAlloc(GMEM_MOVEABLE, page.imageBytes.size());
        if (handle == nullptr) {
            if (errorText) *errorText = L"Out of memory while decoding the picture.";
            return false;
        }
        void* locked = ::GlobalLock(handle);
        if (locked == nullptr) {
            ::GlobalFree(handle);
            if (errorText) *errorText = L"Out of memory while decoding the picture.";
            return false;
        }
        std::memcpy(locked, page.imageBytes.data(), page.imageBytes.size());
        ::GlobalUnlock(handle);
        IStream* stream = nullptr;
        if (::CreateStreamOnHGlobal(handle, TRUE, &stream) != S_OK) {
            ::GlobalFree(handle);
            if (errorText) *errorText = L"Could not open the picture stream.";
            return false;
        }
        GdiPlusBitmapGuard probe;
        {
            void* bitmap = nullptr;
            if (GdiPlusFlat::GetApi().createBitmapFromStream(stream, &bitmap) != GdiPlusFlat::kStatusOk ||
                bitmap == nullptr) {
                stream->Release();
                if (errorText) *errorText = L"The picture could not be decoded by GDI+.";
                return false;
            }
            probe.bitmap = bitmap;
        }
        unsigned int w = 0;
        unsigned int h = 0;
        GdiPlusFlat::GetApi().getImageWidth(probe.bitmap, &w);
        GdiPlusFlat::GetApi().getImageHeight(probe.bitmap, &h);
        stream->Release();
        if (w == 0 || h == 0) {
            if (errorText) *errorText = L"The picture has invalid dimensions.";
            return false;
        }
        ComputeTargetDots(static_cast<int>(w), static_cast<int>(h), dotsPerMm, maxWidthDots,
                          &targetWidth, &targetHeight);
        if (!DecodeImageToPixels(page.imageBytes, targetWidth, targetHeight, &pixels, errorText)) {
            return false;
        }
        sourceWidth = targetWidth;
        sourceHeight = targetHeight;
    }

    if (sourceWidth <= 0 || sourceHeight <= 0 ||
        pixels.size() < static_cast<std::size_t>(sourceWidth) * static_cast<std::size_t>(sourceHeight) * 4) {
        if (errorText) *errorText = L"The raster content is truncated.";
        return false;
    }

    std::vector<unsigned char> mono;
    int rowBytes = 0;
    RasterToMono(pixels, sourceWidth, sourceHeight, targetWidth, targetHeight, &mono, &rowBytes);

    if (language == LabelLanguage::EscPos) {
        // ESC @ : initialize, then the page, then feed + partial cut. Printers
        // without a cutter ignore GS V.
        out->push_back(0x1B);
        out->push_back('@');
        AppendEscPosRaster(mono, rowBytes, targetHeight, out);
        const unsigned char feed[] = {0x1B, 'd', 3};       // print and feed 3 rows
        const unsigned char cut[] = {0x1D, 'V', 0x42, 0};  // GS V 66 0 partial cut
        out->insert(out->end(), feed, feed + sizeof(feed));
        out->insert(out->end(), cut, cut + sizeof(cut));
        return true;
    }

    // ZPL: full-page ^GFA (ASCII hex) between ^XA / ^XZ.
    std::string zpl = "^XA\n^CI28\n";
    zpl += "^PW" + std::to_string(targetWidth) + "\n";
    zpl += "^LL" + std::to_string(targetHeight) + "\n";
    zpl += "^LH0,0\n^FO0,0\n";
    const std::size_t total = mono.size();
    zpl += "^GFA," + std::to_string(total) + "," + std::to_string(total) + "," +
           std::to_string(rowBytes) + ",";
    out->insert(out->end(), zpl.begin(), zpl.end());
    static const char kHex[] = "0123456789ABCDEF";
    for (std::size_t i = 0; i < mono.size(); ++i) {
        out->push_back(static_cast<unsigned char>(kHex[mono[i] >> 4]));
        out->push_back(static_cast<unsigned char>(kHex[mono[i] & 0x0F]));
        if ((i % rowBytes) == rowBytes - 1) {
            out->push_back('\n');  // one line per raster row keeps the data readable
        }
    }
    const std::string tail = "\n^PQ1,0,0,Y\n^XZ\n";
    out->insert(out->end(), tail.begin(), tail.end());
    return true;
}
