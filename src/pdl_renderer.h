#pragma once

#include "common.h"
#include "render_engine.h"

#include <vector>

// GhostPDL / Ghostscript based rasteriser for native printer languages.
//
// PCL5, PCL-XL and PostScript payloads arrive as opaque binary that only the
// target printer's firmware understands. When the Windows queue's driver is
// host-based (HP M125-M126 PCLmS, GDI inkjets, ...) forwarding such a stream
// verbatim prints nothing. This module closes that gap by driving the
// Artifex command-line engines to rasterise the stream into full-page
// bitmaps, which then flow through the regular GDI render channel.
//
// The engines are optional external tools, searched in this order:
//   1. <exe dir>\third_party\ghostpdl\  (recursively, depth 3)
//   2. the directories listed in PATH
// Recognised executables:
//   gpdl*.exe       - GhostPDL: PCL5, PCL-XL, PostScript, PDF, XPS
//   gswin64c.exe    - Ghostscript: PostScript and PDF
//   gpcl6*.exe      - GhostPCL: PCL5 and PCL-XL
// When no engine is found the caller keeps the classic RAW forwarding, so
// the server degrades gracefully on machines without the tool.

// True when at least one engine executable can be located.
bool IsPdlToolAvailable();

// Human readable status line for the log ("found: <path>" / "not found").
std::wstring GetPdlToolStatus();

// Rasterises a PCL5/PCL-XL/PostScript payload into image pages at the given
// resolution. Every page becomes a RenderPage with raw 32bpp BGRA pixels in
// top-down order, ready for RenderPagesToPrinter.
bool RasterizePdlPages(const std::vector<unsigned char>& data,
                       int dpi,
                       std::vector<RenderPage>* pages,
                       std::wstring* errorText);

// Details about the most recent RasterizePdlPages call on this thread
// (engine path, exit code, elapsed time, page counts) for log output.
std::wstring GetLastPdlDiagnostics();
