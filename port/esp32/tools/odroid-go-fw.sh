#!/bin/sh
# Packs esh as a .fw file for the ODROID-GO launcher, after "idf.py build"
# with the odroid-go preset. The launcher creates the partitions listed in
# the file, so it gets a "storage" partition for the files next to the
# application, and keeps its own "nvs" partition, used for Wi-Fi.
#
# usage: tools/odroid-go-fw.sh [mkfw]   (from port/esp32; the default is
#        tools/mkfw/mkfw, from odroid-go-firmware, built if needed)
# environment: APP_KB (default 2048) and FILES_KB (default 12288), the
#        sizes of both partitions, multiples of 64.
# output: build/esh.fw, to copy to the card's "odroid/firmware" directory.

set -e
MKFW=$1
APP_KB=${APP_KB:-2048}
FILES_KB=${FILES_KB:-12288}
BIN=build/esh.bin
OUT=build/fw

[ -f "$BIN" ] || { echo "$BIN: missing, run \"idf.py build\" first" >&2; exit 1; }
if [ $((APP_KB % 64)) -ne 0 ] || [ $((FILES_KB % 64)) -ne 0 ]; then
	echo "APP_KB and FILES_KB must be multiples of 64" >&2
	exit 1
fi
if [ "$(wc -c < "$BIN")" -gt $((APP_KB * 1024)) ]; then
	echo "$BIN does not fit in APP_KB=$APP_KB" >&2
	exit 1
fi
if [ -z "$MKFW" ]; then
	MKFW=tools/mkfw/mkfw
	[ -x "$MKFW" ] || make -s -C tools/mkfw >/dev/null
fi
command -v "$MKFW" >/dev/null || { echo "$MKFW: not found" >&2; exit 1; }
MKFW=$(command -v "$MKFW")
case "$MKFW" in /*) ;; *) MKFW=$PWD/$MKFW ;; esac

# the launcher shows the description: the version of this build
VERSION=$(sed -n 's/^#define ESH_VERSION "\(.*\)"$/\1/p' build/esp-idf/main/esh_version.h 2>/dev/null)
DESC="esh ${VERSION:-unknown}"

rm -rf "$OUT"
mkdir -p "$OUT"
cp "$BIN" "$OUT/esh.bin"

# the launcher only erases and writes the length of the data given for a
# partition: 8 kB of 0xff clear both LittleFS superblocks, so that an old
# file system left there is not mounted, and the first start formats it
python3 -c 'import sys; sys.stdout.buffer.write(b"\xff" * 8192)' > "$OUT/blank"

# the 86x48 RGB565 tile shown by the launcher: "esh" on a dark background
python3 - "$OUT/tile.raw" <<'PY'
import struct, sys
W, H = 86, 48
font = {
    "e": ["01110", "10001", "11111", "10000", "01111"],
    "s": ["01111", "10000", "01110", "00001", "11110"],
    "h": ["10000", "10000", "11110", "10001", "10001"],
}
def rgb(r, g, b):
    return (r >> 3) << 11 | (g >> 2) << 5 | b >> 3
bg, fg = rgb(16, 24, 32), rgb(120, 220, 120)
px = [[bg] * W for _ in range(H)]
S, x0, y0 = 4, 9, 14
for n, ch in enumerate("esh"):
    for y, row in enumerate(font[ch]):
        for x, bit in enumerate(row):
            if bit == "1":
                for dy in range(S):
                    for dx in range(S):
                        px[y0 + y * S + dy][x0 + n * 24 + x * S + dx] = fg
with open(sys.argv[1], "wb") as f:
    for row in px:
        f.write(struct.pack("<%dH" % W, *row))
PY

# type 0 (app) subtype 16 (ota_0), type 1 (data) subtype 131 (littlefs)
cd "$OUT"
"$MKFW" "$DESC" tile.raw \
	0 16 $((APP_KB * 1024)) esh esh.bin \
	1 131 $((FILES_KB * 1024)) storage blank >/dev/null
mv firmware.fw ../esh.fw
echo "build/esh.fw ($DESC): copy it to the SD card, in odroid/firmware/"
