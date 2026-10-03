CC       ?= cc
CFLAGS   ?= -O2 -g -Wall -Wextra
CPPFLAGS += -Iinclude
LDFLAGS  ?=

CORE_SRC = src/util.c src/format.c src/io.c src/vars.c src/expr.c src/lex.c src/expand.c \
           src/exec.c src/shell.c src/lineedit.c src/cmd_core.c src/cmd_file.c \
           src/cmd_edit.c src/cmd_net.c
UNIX_SRC = port/unix/port_unix.c port/unix/cmds_unix.c port/unix/main.c

OBJ = $(CORE_SRC:.c=.o) $(UNIX_SRC:.c=.o)

all: esh

esh: $(OBJ)
	$(CC) $(LDFLAGS) -o $@ $(OBJ)

$(OBJ): include/sh.h include/sh_config.h include/sh_port.h src/sh_priv.h port/unix/port_unix.h port/unix/compat.h

test: esh
	@sh tests/run.sh

# footprint estimate of the portable core for a 32-bit target
size:
	@mkdir -p .size
	@for f in $(CORE_SRC); do \
		$(CC) -m32 -Os -ffunction-sections -fdata-sections -Iinclude -c $$f -o .size/$$(basename $$f .c).o || exit 1; \
	done
	@size -t .size/*.o
	@rm -rf .size

clean:
	rm -f esh $(OBJ)

.PHONY: all test size clean
