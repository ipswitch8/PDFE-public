# -*- coding: utf-8 -*-
"""Generate ghost_drag.pdf: page content beneath and around two images, for
the drag-ghost tests (tests/test_image_drag_ghost.cpp).

Run from the repo root:  python tests/fixtures/gen_ghost_drag.py

One page (612 x 792). Drawn in this order:

  a blue (0,0,255) vector stripe  x 50..550, y 490..510 (PDF user space)
  a 50%-opacity green (0,255,0) square x 466..476, y 461..471: inside
          ImTilt's axis-aligned bounding box, outside its turned square
          (drawn a second time over the tile it would darken, so it shows
          whether the drag overlay stays clipped to the turned square)
  ImRed   DeviceRGB red (255,0,0) 4x4, opaque, at x 200..300, y 450..550:
          it covers the stripe where they cross
  ImHalf  DeviceRGB red 4x4 with a /SMask whose left half is 0, at
          x 350..450, y 450..550: the stripe shows through its left half
  ImTilt  DeviceRGB red 4x4, opaque, 60 x 60 pt turned 30 degrees
          counter-clockwise about its centre (505, 500): a placement that is
          already rotated, over the stripe

In the rendered (Y-down) frame the stripe is y 282..302, ImRed is
x 200..300, y 242..342, ImHalf x 350..450, y 242..342, and ImTilt is
centred on (505, 292); the translucent square is x 466..476, y 321..331.

Hand-written, uncompressed, no third-party library.
"""

import io
import os
import sys

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "ghost_drag.pdf")


def stream(dict_body: bytes, data: bytes) -> bytes:
    return b"<< " + dict_body + b" /Length %d >>\nstream\n" % len(data) + data + b"\nendstream"


def build() -> bytes:
    half = bytes([0, 0, 255, 255]) * 4
    objs = {}
    objs[1] = b"<< /Type /Catalog /Pages 2 0 R >>"
    objs[2] = b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>"
    objs[3] = (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
               b"/Resources << /XObject << /ImRed 10 0 R /ImHalf 11 0 R /ImTilt 13 0 R >> "
               b"/ExtGState << /Half << /ca 0.5 >> >> >> /Contents 4 0 R >>")
    content = (b"0 0 1 rg 50 490 500 20 re f\n"
               b"q /Half gs 0 1 0 rg 466 461 10 10 re f Q\n"
               b"q 100 0 0 100 200 450 cm /ImRed Do Q\n"
               b"q 100 0 0 100 350 450 cm /ImHalf Do Q\n"
               b"q 51.9615 30 -30 51.9615 494.0192 459.0192 cm /ImTilt Do Q\n")
    objs[4] = stream(b"", content)
    img = b"/Type /XObject /Subtype /Image /Width 4 /Height 4 /BitsPerComponent 8 "
    objs[10] = stream(img + b"/ColorSpace /DeviceRGB", bytes([255, 0, 0]) * 16)
    objs[11] = stream(img + b"/ColorSpace /DeviceRGB /SMask 12 0 R", bytes([255, 0, 0]) * 16)
    objs[12] = stream(img + b"/ColorSpace /DeviceGray", half)
    objs[13] = stream(img + b"/ColorSpace /DeviceRGB", bytes([255, 0, 0]) * 16)

    out = io.BytesIO()
    out.write(b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n")
    offsets = {}
    for num in sorted(objs):
        offsets[num] = out.tell()
        out.write(b"%d 0 obj\n" % num + objs[num] + b"\nendobj\n")
    size = max(objs) + 1
    xref = out.tell()
    out.write(b"xref\n0 %d\n" % size)
    out.write(b"0000000000 65535 f \n")
    for num in range(1, size):
        if num in offsets:
            out.write(b"%010d 00000 n \n" % offsets[num])
        else:
            out.write(b"0000000000 65535 f \n")
    out.write(b"trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n" % (size, xref))
    return out.getvalue()


def main() -> int:
    data = build()
    with open(OUT, "wb") as f:
        f.write(data)
    print("wrote %s (%d bytes)" % (OUT, len(data)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
