# SPDX-License-Identifier: MIT
# esh for the Wio Terminal, built with arduino-cli and Seeed's SAMD core
# (see README):
#   make                  build
#   make upload PORT=/dev/ttyACM0
#   make SSID=net PASSWORD=secret TZ=CET-1CEST,M3.5.0,M10.5.0/3
#
# The sketch is the ESP firmware's (port/esp32/main) and the esh component
# (port/esp32/components/esh) over espux: the sources are compiled as
# they are, the settings menuconfig gives on ESP are given here.

FQBN     ?= Seeeduino:samd:seeed_wio_terminal
PORT     ?= /dev/ttyACM0
SSID     ?=
PASSWORD ?=
NTP      ?= pool.ntp.org
TZ       ?=
TELNET   ?= 23       # 0: no telnet server
STACK    ?= 8192     # of each shell task, in FreeRTOS's 48 kB heap
BUILD    ?= build

TOP      := $(abspath ../..)
ESPUX    ?= $(abspath $(TOP)/../espux)
VERDIR   := $(abspath .version)
E        := $(strip $(ESPUX))
q         = \"$(strip $(1))\"
DEFS     := -I$(TOP)/include -I$(TOP)/src -I$(TOP)/port/esp32/components/esh \
            -I$(TOP)/port/esp32/components/esh/include -I$(TOP)/port/esp32/main \
            -I$(E)/include -I$(E)/lib -I$(E)/drivers -I$(E)/platform/wio -I$(E)/net/lwip \
            -I$(VERDIR) -DUX_WIO_RTOS=1 \
            -DCONFIG_ESH_CONSOLE_USB=1 -DCONFIG_ESH_UART_BAUD=115200 \
            -DCONFIG_ESH_TELNET_PORT=$(strip $(TELNET)) -DCONFIG_ESH_TELNET_PASSWORD=1 \
            -DCONFIG_ESH_SESSIONS=1 -DCONFIG_ESH_STACK=$(strip $(STACK)) \
            -DCONFIG_ESH_CMD_WIFI=1 -DCONFIG_ESH_WIFI_SSID=$(call q,$(SSID)) \
            -DCONFIG_ESH_WIFI_PASSWORD=$(call q,$(PASSWORD)) \
            -DCONFIG_ESH_NTP_SERVER=$(call q,$(NTP)) -DCONFIG_ESH_TZ=$(call q,$(TZ)) \
            -DCONFIG_ESH_I2C_SDA=46 -DCONFIG_ESH_I2C_SCL=45 \
            -DCONFIG_UX_LCD_ILI9341=1 -DCONFIG_UX_SD_SPI=1 \
            -DESH_XFER_BUF=4096
PROPS    := --build-property "compiler.c.extra_flags=$(DEFS)" \
            --build-property "compiler.cpp.extra_flags=$(DEFS)"

all:
	@mkdir -p $(VERDIR)
	@sh $(TOP)/tools/version.sh -o $(VERDIR)/esh_version.h
	arduino-cli compile --fqbn $(FQBN) --build-path $(BUILD) $(PROPS) esh

upload: all
	arduino-cli upload --fqbn $(FQBN) --input-dir $(BUILD) -p $(PORT) esh

clean:
	rm -rf $(BUILD) .version

.PHONY: all upload clean
