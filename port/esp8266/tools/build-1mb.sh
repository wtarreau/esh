#!/bin/sh
# SPDX-License-Identifier: MIT
# The build for 1 MB of flash (ESP8285 modules), always in build-1mb/ with
# sdkconfig.1mb, apart from the 4 MB one of build/: the image is
# build-1mb/esh-1mb-full.bin, to write at 0x0 with "-fm dout -fs 1MB".
# Arguments go to idf.py after the build directory options (default:
# "build"), e.g. "tools/build-1mb.sh menuconfig build".
cd "$(dirname "$0")/.." || exit 1
mkdir -p build-1mb
# the SDK refuses to create this sdkconfig itself
[ -e build-1mb/sdkconfig ] || touch build-1mb/sdkconfig
[ $# -gt 0 ] || set -- build
d=$(pwd)
# absolute: the SDK resolves them from inside the build directory
exec idf.py -B "$d/build-1mb" -D SDKCONFIG="$d/build-1mb/sdkconfig" \
	-D SDKCONFIG_DEFAULTS="$d/sdkconfig.1mb" "$@"
