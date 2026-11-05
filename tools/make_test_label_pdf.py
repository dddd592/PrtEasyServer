# -*- coding: utf-8 -*-
"""Generate a label-sized test PDF (100 x 50 mm) with text, a black bar,
and barcode-like stripes. Pure hand-written PDF, no dependencies.

    python tools/make_test_label_pdf.py C:\\PrtEasyServer_test\\label_test.pdf
"""
import sys

# 100 mm x 50 mm in PDF points (1 mm = 72/25.4 pt)
W = round(100 * 72 / 25.4, 2)   # 283.46
H = round(50 * 72 / 25.4, 2)    # 141.73

def build_pdf():
    # Content stream: black frame, filled bar, text, barcode stripes
    stripes = []
    x = 20.0
    widths = [3.0, 1.5, 2.0, 4.0, 1.5, 2.5, 1.5, 3.5, 2.0, 1.5, 3.0, 2.5]
    for i, w in enumerate(widths):
        if i % 2 == 0:
            stripes.append("%.2f 20 %.2f 28 re f" % (x, w))
        x += w + 1.5
    content = "\n".join([
        "0.6 w 2 2 %.2f %.2f re S" % (W - 4, H - 4),      # frame
        "4 %.2f %.2f 10 re f" % (H - 22, W - 8),           # top black bar
        "BT /F1 16 Tf 12 %.2f Td (PrtEasy Label Test) Tj ET" % (H - 40),
        "BT /F1 10 Tf 12 %.2f Td (ZPL / ESC-POS 8 dots/mm) Tj ET" % (H - 56),
        "BT /F1 10 Tf 12 %.2f Td (100mm x 50mm label) Tj ET" % (H - 70),
    ] + stripes + [
        "BT /F1 8 Tf 12 10 Td (NO.20261105-001) Tj ET",
    ]) + "\n"

    stream = content.encode("latin-1")
    objs = []
    objs.append(b"<< /Type /Catalog /Pages 2 0 R >>")
    objs.append(b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>")
    objs.append(("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %.2f %.2f] "
                 "/Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>"
                 % (W, H)).encode("latin-1"))
    objs.append(b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>")
    objs.append(b"<< /Length %d >>\nstream\n" % len(stream) + stream + b"endstream")

    out = bytearray(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    offsets = []
    for i, body in enumerate(objs, start=1):
        offsets.append(len(out))
        out += ("%d 0 obj\n" % i).encode() + body + b"\nendobj\n"
    xref = len(out)
    out += ("xref\n0 %d\n" % (len(objs) + 1)).encode()
    out += b"0000000000 65535 f \n"
    for off in offsets:
        out += ("%010d 00000 n \n" % off).encode()
    out += ("trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n"
            % (len(objs) + 1, xref)).encode()
    return bytes(out)

if __name__ == "__main__":
    path = sys.argv[1] if len(sys.argv) > 1 else r"C:\PrtEasyServer_test\label_test.pdf"
    with open(path, "wb") as f:
        f.write(build_pdf())
    print("wrote %s (%.1f x %.1f pt = 100x50mm)" % (path, W, H))
