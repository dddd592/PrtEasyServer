# -*- coding: utf-8 -*-
"""Decode captured ZPL / ESC-POS payloads back into PNG images (pure Python).

    python tools/decode_label_prn.py C:\\PrtEasyServer_test\\zpl_out.prn zpl.png
    python tools/decode_label_prn.py C:\\PrtEasyServer_test\\escpos_out.prn escpos.png
"""
import re
import sys
import zlib
import struct

def write_png(path, width, height, rows):
    """rows: list of bytes, each 1-bit packed MSB-first row, dark=1."""
    # PNG 1-bit: 0=black, 1=white; payload convention: 1=dark dot. Invert.
    rows = [bytes(~b & 0xFF for b in r) for r in rows]
    raw = b"".join(b"\x00" + r for r in rows)  # filter 0 per scanline
    def chunk(tag, data):
        c = tag + data
        return struct.pack(">I", len(data)) + c + struct.pack(">I", zlib.crc32(c))
    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 1, 0, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(raw, 9))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)
    print("wrote %s (%dx%d)" % (path, width, height))

def decode_zpl(data):
    text = data.decode("latin-1")
    m = re.search(r"\^PW(\d+)", text)
    width = int(m.group(1)) if m else 0
    m = re.search(r"\^LL(\d+)", text)
    height = int(m.group(1)) if m else 0
    gm = re.search(r"\^GFA,(\d+),(\d+),(\d+),", text)
    if not gm or not width or not height:
        raise SystemExit("no ^GFA or ^PW/^LL found")
    total, _, row_bytes = int(gm.group(1)), int(gm.group(2)), int(gm.group(3))
    hexpart = text[gm.end():text.find("^PQ", gm.end()) if "^PQ" in text[gm.end():] else len(text)]
    hexdata = re.sub(r"[^0-9A-Fa-f]", "", hexpart)
    raw = bytes.fromhex(hexdata[: total * 2])
    assert len(raw) == total == row_bytes * height, \
        "length mismatch: raw=%d total=%d expected=%d" % (len(raw), total, row_bytes * height)
    rows = [raw[y * row_bytes:(y + 1) * row_bytes] for y in range(height)]
    print("ZPL: ^PW=%d ^LL=%d rowBytes=%d total=%d, %d ^GFA block(s), ^PQ found=%s"
          % (width, height, row_bytes, total, text.count("^GFA"), "^PQ1" in text))
    write_png(sys.argv[2], width, height, rows)

def decode_escpos(data):
    # Parse GS v 0 raster bands: 1D 76 30 00 xL xH yL yH <data>
    rows = []
    row_bytes = None
    i = 0
    bands = 0
    while i < len(data) - 7:
        if data[i] == 0x1D and data[i+1] == 0x76 and data[i+2] == 0x30 and data[i+3] == 0x00:
            xl, xh, yl, yh = data[i+4], data[i+5], data[i+6], data[i+7]
            rb = xl | (xh << 8)
            rws = yl | (yh << 8)
            start = i + 8
            chunk = data[start:start + rb * rws]
            if len(chunk) < rb * rws:
                break
            if row_bytes is None:
                row_bytes = rb
            assert rb == row_bytes, "rowBytes changed between bands: %d vs %d" % (rb, row_bytes)
            for y in range(rws):
                rows.append(chunk[y * rb:(y + 1) * rb])
            bands += 1
            i = start + rb * rws
        else:
            i += 1
    if not rows:
        raise SystemExit("no GS v 0 raster band found (first bytes: %s)" % data[:16].hex())
    print("ESC/POS: %d band(s), rowBytes=%d rows=%d, ESC@ found=%s, cut GS V 0 found=%s, feed ESC d found=%s"
          % (bands, row_bytes, len(rows), data[:2] == b"\x1b@", b"\x1dV\x00" in data, b"\x1bd\x03" in data))
    width = row_bytes * 8
    write_png(sys.argv[2], width, len(rows), rows)

def main():
    src, dst, = sys.argv[1], sys.argv[2]
    with open(src, "rb") as f:
        data = f.read()
    print("input: %s (%d bytes)" % (src, len(data)))
    if b"^XA" in data[:64] or data[:3] == b"^XA":
        decode_zpl(data)
    elif data[:1] == b"\x1b":
        decode_escpos(data)
    else:
        raise SystemExit("unrecognised payload: %s" % data[:24].hex())

if __name__ == "__main__":
    main()
