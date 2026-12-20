#ifndef PORT_UNIX_H
#define PORT_UNIX_H

#include "compat.h"
#include "sh.h"

struct ustream {
	int in, out, tty, telnet, tstate, binary;
	struct termios saved;
	int len, pos;
	unsigned char buf[256];
};

void ustream_init_stdio(struct ustream *u, struct esh_stream *s);
void ustream_init_telnet(struct ustream *u, struct esh_stream *s, int sock);

/* cmds_unix.c */
void unix_cmds_register(void);
int  unix_exec(struct esh_ctx *c, int argc, char **argv);
extern struct esh_stream *unix_stdio_stream;
/* closed by the processes put in the background: the telnet server's
 * listening socket and its session's (-1: none)
 */
extern int unix_session_fds[2];

#endif
