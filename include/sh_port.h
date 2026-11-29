/*
 * esh - the interface a port must provide. Nothing else from the platform
 * is used by the core besides a few libc string functions, snprintf and
 * the allocator configured in sh_config.h.
 */
#ifndef SH_PORT_H
#define SH_PORT_H

#include "sh_config.h"

#define SH_EOF      (-1)
#define SH_TIMEOUT  (-2)

#define SH_SEEK_SET 0
#define SH_SEEK_CUR 1
#define SH_SEEK_END 2

/* stream control operations, see struct sh_stream's ctl() */
enum {
	SH_CTL_GET_SPEED = 1,    /* *val = current speed in bauds */
	SH_CTL_SET_SPEED,        /* sets speed *val */
	SH_CTL_BINARY,           /* *val = 1: every byte as is (file transfers),
	                          * 0: back to text */
	SH_CTL_GET_COLS,         /* *val = the terminal's width in characters,
	                          * when the stream knows it (a display): the
	                          * line being edited then wraps on rows */
};

/* stream flags */
#define SH_STREAM_TTY   1   /* interactive: line editing, prompts, ^C polling */
#define SH_STREAM_CRLF  2   /* translate "\n" to "\r\n" on output */

/*
 * A console stream (UART, telnet socket, stdin/stdout...). One shell
 * context runs on one stream, several contexts may run in parallel.
 */
struct sh_stream {
	/* returns a byte, SH_EOF or SH_TIMEOUT. timeout_ms < 0 waits forever,
	 * 0 only polls.
	 */
	int  (*getch)(struct sh_stream *s, int timeout_ms);
	int  (*write)(struct sh_stream *s, const void *buf, int len);
	/* optional (may be NULL): raw=1 for the shell, raw=0 when handing the
	 * terminal to an external program.
	 */
	void (*mode)(struct sh_stream *s, int raw);
	int flags;
	void *priv;
	/* optional (may be NULL): SH_CTL_* operations for "stty". Returns 0 on
	 * success, <0 if unsupported or invalid.
	 */
	int  (*ctl)(struct sh_stream *s, int op, long *val);
};

/* time */
/* runs fn(arg) in a task (thread) of its own named name, with stack
 * bytes of stack; <0 where the port has none
 */
int  port_spawn(const char *name, void (*fn)(void *arg), void *arg, int stack);
/* stack 0 above: the stack of a shell task, for a shell made by
 * port_bg_shell(): no input, its output on the console; NULL where there
 * is no background or no memory. sh_destroy() frees it.
 */
struct sh_ctx *port_bg_shell(void);
unsigned long port_ms(void);              /* monotonic milliseconds */
void port_sleep_ms(unsigned long ms);
void port_yield(void);                    /* feed watchdogs, let other tasks run */
#if SH_CLOCK
long long port_time(void);                /* wall clock: seconds since 1970, UTC */
int  port_settime(long long t);           /* 0 if the clock was set */
#endif

/* file system. Paths are relative to its root, which is "": components
 * separated by single '/', never "." nor "..", no leading nor trailing
 * '/'. The core resolves the names typed by the user against the current
 * directory of each context. A flat file system lists only "", and fails
 * in port_fs_mkdir().
 */
void *port_fs_open(const char *name, const char *mode);  /* "r", "w", "a", "r+", "w+" */
int   port_fs_read(void *f, void *buf, int len);         /* bytes read, 0 at EOF, <0 error */
int   port_fs_write(void *f, const void *buf, int len);
long  port_fs_seek(void *f, long off, int whence);       /* new position or <0 */
void  port_fs_close(void *f);
int   port_fs_remove(const char *name);                  /* 0 on success, files only */
int   port_fs_rename(const char *from, const char *to);  /* files and directories */
int   port_fs_mkdir(const char *name);                   /* 0 on success */
int   port_fs_rmdir(const char *name);                   /* 0 on success, if empty */
/* 0 for a file (its size in *size), 1 for a directory, <0 if missing */
int   port_fs_stat(const char *name, long *size);
/* calls cb() for each entry of directory dir, in name order, with a size
 * of -1 for directories; stops if cb() returns non-zero. <0 if dir is not
 * a directory.
 */
int   port_fs_list(const char *dir, int (*cb)(void *arg, const char *name, long size), void *arg);
/* size and use, in kB, of the file system holding dir; <0 if unsupported */
int   port_fs_info(const char *dir, long *total, long *used);

#if SH_NET
/* sockets are small non-negative integers chosen by the port */
int  port_tcp_connect(const char *host, int port);
int  port_tcp_listen(int port);
/* returns a new socket, SH_TIMEOUT or <0. peer receives "addr:port" */
int  port_tcp_accept(int lsock, int timeout_ms, char *peer, int peerlen);
int  port_udp_open(int port);                           /* port 0: any */
int  port_sock_send(int s, const void *buf, int len);
/* returns bytes, 0 when closed, SH_TIMEOUT, or <0 */
int  port_sock_recv(int s, void *buf, int len, int timeout_ms);
int  port_udp_sendto(int s, const char *host, int port, const void *buf, int len);
int  port_udp_recvfrom(int s, void *buf, int len, int timeout_ms,
                       char *from, int fromlen, int *fport);
void port_sock_close(int s);
/* one ICMP echo to host: 0 with the time to the reply in *us, SH_TIMEOUT
 * after timeout_ms or if host cannot be reached, -3 if it does not
 * resolve, -4 if the port cannot send it (no privilege, no support)
 */
int  port_ping(const char *host, int timeout_ms, long *us);
/* the lock of what commands share between shells (the MQTT connection):
 * taken (1), given (0), recursive; nothing where shells are not tasks
 */
void port_lock(int take);
#endif

#endif
