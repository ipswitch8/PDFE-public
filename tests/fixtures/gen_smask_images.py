# -*- coding: utf-8 -*-
"""Generate smask_images.pdf: image XObjects with and without a soft mask,
for the image-preview transparency tests.

Run from the repo root:  python tests/fixtures/gen_smask_images.py

One page (612 x 792). Five 4 x 4 images, drawn in this order (so
ImageManager enumerates them as 0..4), each 100 x 100 pt:

  ImRed   DeviceRGB  red (255,0,0)     /SMask 4x4: columns 0-1 = 0 (transparent),
                                        columns 2-3 = 255 (opaque)
  ImGreen DeviceRGB  green (0,255,0)   /SMask 2x2: column 0 = 0, column 1 = 255
                                        (smaller than the image: must be scaled)
  ImGray  DeviceGray 128               /SMask 4x4, the same as ImRed's
  ImBlue  DeviceRGB  blue (0,0,255)    no mask (opaque control)
  ImStencil DeviceRGB cyan (0,255,255) /Mask: a 1-bit /ImageMask stencil 4x4,
                                        sample 1 in columns 0-1, 0 in 2-3.
                                        The test reads which half the PAGE
                                        draws and checks the preview agrees,
                                        so the polarity is not assumed here.

The colour stored under the transparent half is the image's own colour;
only the mask makes it transparent. A preview that ignores the mask shows
that colour there at full opacity (a PNG that stores black under its
transparent pixels shows black, the reported symptom). The transparent
pixels must come out with alpha 0.

Hand-written, uncompressed, no third-party library.
"""

import io
import os
import sys

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "smask_images.pdf")


def stream(dict_body: bytes, data: bytes) -> bytes:
    return b"<< " + dict_body + b" /Length %d >>\nstream\n" % len(data) + data + b"\nendstream"


def build() -> bytes:
    half = bytes([0, 0, 255, 255]) * 4               # 4x4: left half 0, right half 255
    small = bytes([0, 255]) * 2                       # 2x2: left col 0, right col 255
    objs = {}
    objs[1] = b"<< /Type /Catalog /Pages 2 0 R >>"
    objs[2] = b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>"
    objs[3] = (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
               b"/Resources << /XObject << /ImRed 10 0 R /ImGreen 12 0 R "
               b"/ImGray 14 0 R /ImBlue 16 0 R /ImStencil 17 0 R >> >> /Contents 4 0 R >>")
    content = (b"q 100 0 0 100 72 600 cm /ImRed Do Q\n"
               b"q 100 0 0 100 222 600 cm /ImGreen Do Q\n"
               b"q 100 0 0 100 372 600 cm /ImGray Do Q\n"
               b"q 100 0 0 100 72 450 cm /ImBlue Do Q\n"
               b"q 100 0 0 100 222 450 cm /ImStencil Do Q\n")
    objs[4] = stream(b"", content)
    img = b"/Type /XObject /Subtype /Image /Width 4 /Height 4 /BitsPerComponent 8 "
    objs[10] = stream(img + b"/ColorSpace /DeviceRGB /SMask 11 0 R", bytes([255, 0, 0]) * 16)
    objs[11] = stream(img + b"/ColorSpace /DeviceGray", half)
    objs[12] = stream(img + b"/ColorSpace /DeviceRGB /SMask 13 0 R", bytes([0, 255, 0]) * 16)
    objs[13] = stream(b"/Type /XObject /Subtype /Image /Width 2 /Height 2 /BitsPerComponent 8 "
                      b"/ColorSpace /DeviceGray", small)
    objs[14] = stream(img + b"/ColorSpace /DeviceGray /SMask 15 0 R", bytes([128]) * 16)
    objs[15] = stream(img + b"/ColorSpace /DeviceGray", half)
    objs[16] = stream(img + b"/ColorSpace /DeviceRGB", bytes([0, 0, 255]) * 16)
    objs[17] = stream(img + b"/ColorSpace /DeviceRGB /Mask 18 0 R", bytes([0, 255, 255]) * 16)
    objs[18] = stream(b"/Type /XObject /Subtype /Image /Width 4 /Height 4 "
                      b"/ImageMask true /BitsPerComponent 1", bytes([0xC0]) * 4)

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
