#!/bin/sh
# SPDX-License-Identifier: MIT
# The build for the ESP32-S2 (e.g. Olimex ESP32-S2-DevKit-LiPo-USB), always
# in build-s2/ with its own sdkconfig, apart from the ESP32 one of build/.
# The console is the USB OTG port (sdkconfig.defaults.esp32s2). After a
# build, build-s2/esh-s2-full.bin holds everything, to write at 0x0:
#     esptool.py --chip esp32s2 -p /dev/ttyACM0 write_flash 0x0 \
#         build-s2/esh-s2-full.bin
# (the first time: hold BOOT while pressing RESET). Arguments go to
# idf.py (default: "build"), e.g. "tools/build-s2.sh menuconfig".
cd "$(dirname "$0")/.." || exit 1
[ $# -gt 0 ] || set -- build
d=$(pwd)
idf.py -B "$d/build-s2" -D SDKCONFIG="$d/build-s2/sdkconfig" \
	-D IDF_TARGET=esp32s2 "$@" || exit 1
case " $* " in
*" build "*|*" all "*)
	cd build-s2 &&
	esptool.py --chip esp32s2 merge_bin -o esh-s2-full.bin @flash_args >/dev/null &&
	echo "build-s2/esh-s2-full.bin: write it at 0x0 (see tools/build-s2.sh)"
	;;
esac
