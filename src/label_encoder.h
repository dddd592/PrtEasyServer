#pragma once

#include "common.h"
#include "render_engine.h"

// Label / receipt printer command encoders.
//
// LPrint (Apache-2.0, github.com/michaelrsweet/lprint) ships compact single
// file raster encoders for the two dominant label languages. This module
// ports the ideas of those encoders: a monochrome page bitmap goes in and
// printer commands come out, so the server can print PDF/image content on a
// label printer without any driver on the client side. Payloads that already
// speak ESC/POS or ZPL keep flowing through RAW verbatim.

enum class LabelLanguage {
    None,
    EscPos,  // receipt / ticket printers (Epson TM family and compatibles)
    Zpl,     // Zebra and ZPL-emulating label printers
};

// Classifies a queue as a label printer from its printer/driver names.
LabelLanguage DetectLabelLanguage(const std::wstring& printerName,
                                  const std::wstring& driverName);

// Best-effort ESC/POS print head width in dots from the queue/driver names:
// 384 for the 58 mm class, 576 (the 80 mm default) otherwise.
int InferEscPosHeadWidthDots(const std::wstring& printerName,
                             const std::wstring& driverName);

// Payload sniffing for accurate log labels and RAW routing decisions.
bool LooksLikeZplPayload(const std::vector<unsigned char>& data);
bool LooksLikeEscPosPayload(const std::vector<unsigned char>& data);

// Encodes one rendered page into printer commands.
//
// The page must carry raster content: hasRawPixels (rasterised PDF pages,
// 32bpp BGRA top-down at kPdfRasterDpi) or imageBytes (an encoded picture
// file). Plain text pages are rejected so the caller can fall back to the
// GDI path.
//
// dotsPerMm is the print head resolution: 8 (203 dpi) for the vast majority
// of thermal printers, 12 (300 dpi) for high resolution heads.
// escPosMaxWidthDots clamps the raster to the head width for ESC/POS queues
// (use InferEscPosHeadWidthDots); pass 0 for ZPL, whose ^PW sizes itself.
bool EncodeLabelPage(LabelLanguage language,
                     const RenderPage& page,
                     int dotsPerMm,
                     int escPosMaxWidthDots,
                     std::vector<unsigned char>* out,
                     std::wstring* errorText);
