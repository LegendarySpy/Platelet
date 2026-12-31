"""Packs PNG files into a Windows icon: ico.py out.ico 16.png 32.png ..."""
import struct
import sys

out, *files = sys.argv[1:]
images = [open(f, "rb").read() for f in files]
at = 6 + 16 * len(images)
head = struct.pack("<HHH", 0, 1, len(images))
for png in images:
    w, h = struct.unpack(">II", png[16:24])
    head += struct.pack("<BBBBHHII", w % 256, h % 256, 0, 0, 1, 32, len(png), at)
    at += len(png)
open(out, "wb").write(head + b"".join(images))
