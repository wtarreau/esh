#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# Joins the parts a build flashes (bootloader, partition table,
# application, and a file system image if any) into one file to write at
# 0x0, the gaps filled with 0xff, from the offsets the SDK put in
# <build>/flasher_args.json. Run by the build; by hand:
#     tools/merge_image.py build build/NAME-full.bin
import json, os, sys

build, out = sys.argv[1], sys.argv[2]
files = json.load(open(os.path.join(build, "flasher_args.json")))["flash_files"]
img = bytearray()
for off, name in sorted((int(o, 16), f) for o, f in files.items()):
    data = open(os.path.join(build, name), "rb").read()
    if len(img) > off:
        sys.exit("merge_image: %s at 0x%x overlaps the previous part" % (name, off))
    img += b"\xff" * (off - len(img)) + data
open(out, "wb").write(img)
