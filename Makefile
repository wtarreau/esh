CC       ?= cc
CFLAGS   ?= -O2 -g -Wall -Wextra
CPPFLAGS += -Iinclude
# "ota" writes to the file named by $ESH_OTA_SLOT (port/unix/port_unix.c)
CPPFLAGS += -DESH_OTA=1
LDFLAGS  ?=

CORE_SRC = src/util.c src/format.c src/io.c src/vars.c src/expr.c src/lex.c src/expand.c \
           src/exec.c src/shell.c src/lineedit.c src/cmd_core.c src/cmd_file.c \
           src/cmd_edit.c src/cmd_net.c src/cmd_http.c src/cmd_time.c src/cmd_xmodem.c \
           src/cmd_disp.c src/cmd_json.c src/cmd_kv.c
UNIX_SRC = $(ESPUX_SRC) port/unix/port_unix.c port/unix/cmds_unix.c port/unix/main.c

# espux, next to this repository: its portable lib (URL encoding, JSON,
# graphics, fonts, PNG), compiled here (nolibc)
ESPUX    ?= ../espux
CPPFLAGS += -I$(ESPUX)/include
ESPUX_SRC = $(ESPUX)/lib/url.c $(ESPUX)/lib/json.c $(ESPUX)/lib/http.c $(ESPUX)/lib/httpd.c $(ESPUX)/lib/gfx_fb.c $(ESPUX)/lib/png.c \
            $(ESPUX)/lib/cp437.c $(ESPUX)/lib/font8x8.c $(ESPUX)/lib/font8x16.c \
            $(ESPUX)/lib/vt.c $(ESPUX)/lib/seg7.c $(ESPUX)/lib/icmp.c $(ESPUX)/lib/mqtt.c $(ESPUX)/platform/unix/kv_unix.c \
            $(ESPUX)/platform/unix/proc_unix.c

OBJ = $(CORE_SRC:.c=.o) $(UNIX_SRC:.c=.o)

# nolibc build: NOLIBC_INC points to nolibc's sysroot, UAPI_INC to kernel
# UAPI headers (linux/, asm/, asm-generic/) without any libc header, such
# as those installed by the kernel's "make headers_install". By default a
# directory of symlinks to the distro's UAPI headers is created.
NOLIBC_INC ?= ../nolibc/sysroot/include
UAPI_INC   ?= .uapi
MULTIARCH  := $(shell $(CC) -print-multiarch 2>/dev/null)
NOLIBC_CFLAGS ?= -Os -g -Wall -Wextra -fno-asynchronous-unwind-tables -fno-ident

all: esh

esh: $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $(OBJ)

$(OBJ): include/sh.h include/sh_config.h include/sh_port.h src/sh_priv.h port/unix/port_unix.h port/unix/compat.h

# the version from git, in a header rewritten only when it changes
.version.h: FORCE
	@sh tools/version.sh -o $@
src/shell.o: .version.h
src/shell.o: CPPFLAGS += -DESH_VERSION_H='"../.version.h"'
FORCE:

nolibc: esh-nolibc

esh-nolibc: $(CORE_SRC) $(UNIX_SRC) include/*.h src/sh_priv.h port/unix/*.h .version.h $(if $(filter .uapi,$(UAPI_INC)),.uapi/linux)
	@test -e $(NOLIBC_INC)/nolibc.h || { echo "nolibc.h not found in NOLIBC_INC=$(NOLIBC_INC)"; exit 1; }
	$(CC) $(NOLIBC_CFLAGS) -nostdinc -isystem $(NOLIBC_INC) -isystem $(UAPI_INC) \
		-include nolibc.h -Iinclude -I$(ESPUX)/include -DESH_OTA=1 -DESH_VERSION_H='"../.version.h"' -nostdlib -static -o $@ $(CORE_SRC) $(UNIX_SRC) -lgcc

# ESH_COMPACT, as on the ESP8266: scripts loaded compacted
esh-compact: $(CORE_SRC) $(UNIX_SRC) include/*.h src/sh_priv.h port/unix/*.h .version.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -DESH_COMPACT=1 -DESH_VERSION_H='"../.version.h"' -o $@ $(CORE_SRC) $(UNIX_SRC) $(LDFLAGS)

.uapi/linux:
	mkdir -p .uapi
	ln -sfn /usr/include/linux .uapi/linux
	ln -sfn /usr/include/asm-generic .uapi/asm-generic
	ln -sfn $(if $(wildcard /usr/include/$(MULTIARCH)/asm),/usr/include/$(MULTIARCH)/asm,/usr/include/asm) .uapi/asm

test: esh
	@sh tests/run.sh

test-nolibc: esh-nolibc
	@ESH=./esh-nolibc sh tests/run.sh

test-compact: esh-compact
	@ESH=./esh-compact sh tests/run.sh

# footprint estimate of the portable core for a 32-bit target
size:
	@mkdir -p .size
	@for f in $(CORE_SRC); do \
		$(CC) -m32 -Os -ffunction-sections -fdata-sections -Iinclude -I$(ESPUX)/include -c $$f -o .size/$$(basename $$f .c).o || exit 1; \
	done
	@size -t .size/*.o
	@rm -rf .size

clean:
	rm -f esh esh-nolibc esh-compact $(OBJ) .version.h
	rm -rf .uapi

.PHONY: all test test-nolibc test-compact nolibc size clean
