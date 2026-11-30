# SPDX-License-Identifier: MIT
# esh for the RP2040, built with arduino-cli and Earle Philhower's core
# (arduino-pico, see README); the default board is 01Space's
# RP2040-0.42LCD (2 MB flash, a 72x40 OLED on I2C1, GPIO 22 and 23):
#   make                  build
#   make upload PORT=/dev/ttyACM0
#   make OLED=0           without the OLED (a plain Pico)
#
# The sketch is the ESP firmware's (port/esp32/main) and the esh component
# (port/esp32/components/esh) over espux: the sources are compiled as
# they are, the settings menuconfig gives on ESP are given here. No
# network on the RP2040: no telnet, tcp, udp, http, wifi or ntp.

FQBN     ?= rp2040:rp2040:rpipico:flash=2097152_524288,os=freertos,usbstack=picosdk
PORT     ?= /dev/ttyACM0
TZ       ?=
STACK    ?= 8192     # of the shell task, in bytes
OLED     ?= 1
BUILD    ?= build

TOP      := $(abspath ../..)
ESPUX    ?= $(abspath $(TOP)/../espux)
VERDIR   := $(abspath .version)
E        := $(strip $(ESPUX))
q         = \"$(strip $(1))\"
DEFS     := -I$(TOP)/include -I$(TOP)/src -I$(TOP)/port/esp32/components/esh \
            -I$(TOP)/port/esp32/components/esh/include -I$(TOP)/port/esp32/main \
            -I$(E)/include -I$(E)/lib -I$(E)/drivers -I$(E)/platform/rp2040 \
            -I$(VERDIR) -DESH_NET=0 \
            -DCONFIG_ESH_CONSOLE_USB=1 -DCONFIG_ESH_UART_BAUD=115200 \
            -DCONFIG_ESH_TELNET_PORT=0 -DCONFIG_ESH_SESSIONS=1 \
            -DCONFIG_ESH_STACK=$(strip $(STACK)) \
            -DCONFIG_ESH_NTP_SERVER=\"\" -DCONFIG_ESH_TZ=$(call q,$(TZ)) \
            -DCONFIG_ESH_I2C_SDA=22 -DCONFIG_ESH_I2C_SCL=23 \
            -DESH_XFER_BUF=2048
ifeq ($(strip $(OLED)),1)
DEFS     += -DCONFIG_UX_OLED_SSD1306=1 -DCONFIG_UX_OLED_W=72 -DCONFIG_UX_OLED_H=40 \
            -DCONFIG_UX_OLED_ADDR=0x3c -DCONFIG_UX_OLED_SDA=22 -DCONFIG_UX_OLED_SCL=23 \
            -DCONFIG_UX_OLED_IREF=1
endif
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
