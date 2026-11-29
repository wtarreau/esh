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
# the flash mode and size of the bootloader's header, which the flashing
# options must match ("-fm", "-fs")
modes = {0: "qio", 1: "qout", 2: "dio", 3: "dout"}
sizes = {0: "512KB", 1: "256KB", 2: "1MB", 3: "2MB", 4: "4MB"}
if len(img) > 3 and img[0] == 0xe9:
    print("%s: -fm %s -fs %s" % (os.path.basename(out), modes.get(img[2], "?"),
                                 sizes.get(img[3] >> 4, "?")))
