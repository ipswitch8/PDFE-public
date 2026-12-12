# -*- coding: utf-8 -*-
"""Generate sig_field_external.pdf: unsigned signature fields authored
outside PDFE, for the Select-tool signing tests.

Run from the repo root:  python tests/fixtures/gen_sig_field_external.py

Page 0 (612 x 792) carries, in this /Annots order:
  0. a text field "Name"                              (widget 0)
  1. signature field "ClientSignature", /TU tooltip   (widget 1, signature 0)
     "Sign here" -- so its label and its name differ
  2. signature field "approvals.manager": terminal    (widget 2, signature 1)
     field "manager" whose /Parent is a non-terminal
     field "approvals" -- a fully-qualified name
  3. signature field "Witness", /Ff 1 (ReadOnly)      (widget 3, signature 2)
  4. signature field "StackA"                         (widget 4, signature 3)
  5. signature field "StackB", SAME rect as StackA    (widget 5, signature 4)
     -- only the widget ORDER tells these two apart, so a click resolved
     by rect alone would sign StackA when StackB was clicked

Rects (PDF user space, origin bottom-left):
  Name            [ 72 700 300 724]
  ClientSignature [ 72 560 300 620]
  manager         [ 72 440 300 500]
  Witness         [ 72 320 300 380]
  StackA, StackB  [320 560 540 620]

Written by hand, with no third-party library, so the bytes do not depend on
any PDF toolkit PDFE itself uses.
"""

import io
import os
import sys

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "sig_field_external.pdf")


def build() -> bytes:
    objs = {}

    objs[1] = b"<< /Type /Catalog /Pages 2 0 R /AcroForm 4 0 R >>"
    objs[2] = b"<< /Type /Pages /Kids [3 0 R] /Count 1 >>"
    objs[3] = (b"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
               b"/Resources << /Font << /Helv 11 0 R >> >> "
               b"/Contents 12 0 R /Annots [5 0 R 6 0 R 8 0 R 9 0 R 13 0 R 14 0 R] >>")
    objs[4] = (b"<< /Fields [5 0 R 6 0 R 7 0 R 9 0 R 13 0 R 14 0 R] /SigFlags 0 "
               b"/DA (/Helv 0 Tf 0 g) /DR << /Font << /Helv 11 0 R >> >> >>")
    # Text field (widget 0)
    objs[5] = (b"<< /Type /Annot /Subtype /Widget /FT /Tx /T (Name) "
               b"/Rect [72 700 300 724] /F 4 /P 3 0 R /DA (/Helv 12 Tf 0 g) /V () >>")
    # Signature with a tooltip that differs from its name
    objs[6] = (b"<< /Type /Annot /Subtype /Widget /FT /Sig /T (ClientSignature) "
               b"/TU (Sign here) /Rect [72 560 300 620] /F 4 /P 3 0 R >>")
    # Non-terminal parent "approvals"
    objs[7] = b"<< /T (approvals) /FT /Sig /Kids [8 0 R] >>"
    # Terminal kid "manager" -> approvals.manager
    objs[8] = (b"<< /Type /Annot /Subtype /Widget /Parent 7 0 R /T (manager) "
               b"/Rect [72 440 300 500] /F 4 /P 3 0 R >>")
    # Read-only signature
    objs[9] = (b"<< /Type /Annot /Subtype /Widget /FT /Sig /T (Witness) /Ff 1 "
               b"/Rect [72 320 300 380] /F 4 /P 3 0 R >>")
    # Two signature fields stacked at one rect
    objs[13] = (b"<< /Type /Annot /Subtype /Widget /FT /Sig /T (StackA) "
                b"/Rect [320 560 540 620] /F 4 /P 3 0 R >>")
    objs[14] = (b"<< /Type /Annot /Subtype /Widget /FT /Sig /T (StackB) "
                b"/Rect [320 560 540 620] /F 4 /P 3 0 R >>")
    objs[11] = b"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"
    content = (b"BT /Helv 11 Tf 72 740 Td (Externally authored signature fields) Tj ET\n"
               b"BT /Helv 9 Tf 72 625 Td (ClientSignature) Tj ET\n"
               b"BT /Helv 9 Tf 72 505 Td (approvals.manager) Tj ET\n"
               b"BT /Helv 9 Tf 72 385 Td (Witness, read-only) Tj ET\n")
    objs[12] = b"<< /Length %d >>\nstream\n" % len(content) + content + b"endstream"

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
