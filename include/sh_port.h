/*
 * esh - the interface a port must provide. Nothing else from the platform
 * is used by the core besides a few libc string functions, snprintf and
 * the allocator configured in sh_config.h.
 */
#ifndef SH_PORT_H
#define SH_PORT_H

#include "sh_config.h"

#define ESH_EOF      (-1)
#define ESH_TIMEOUT  (-2)
#define ESH_BREAK    (-5)               /* stopped by the break function */

#define ESH_SEEK_SET 0
#define ESH_SEEK_CUR 1
#define ESH_SEEK_END 2

/* stream control operations, see struct esh_stream's ctl() */
enum {
	ESH_CTL_GET_SPEED = 1,    /* *val = current speed in bauds */
	ESH_CTL_SET_SPEED,        /* sets speed *val */
	ESH_CTL_BINARY,           /* *val = 1: every byte as is (file transfers),
	                          * 0: back to text */
	ESH_CTL_GET_COLS,         /* *val = the terminal's width in characters,
	                          * when the stream knows it (a display): the
	                          * line being edited then wraps on rows */
};

/* stream flags */
#define ESH_STREAM_TTY   1   /* interactive: line editing, prompts, ^C polling */
#define ESH_STREAM_CRLF  2   /* translate "\n" to "\r\n" on output */

/*
 * A console stream (UART, telnet socket, stdin/stdout...). One shell
 * context runs on one stream, several contexts may run in parallel.
 */
struct esh_stream {
	/* returns a byte, ESH_EOF or ESH_TIMEOUT. timeout_ms < 0 waits forever,
	 * 0 only polls.
	 */
	int  (*getch)(struct esh_stream *s, int timeout_ms);
	int  (*write)(struct esh_stream *s, const void *buf, int len);
	/* optional (may be NULL): raw=1 for the shell, raw=0 when handing the
	 * terminal to an external program.
	 */
	void (*mode)(struct esh_stream *s, int raw);
	int flags;
	void *priv;
	/* optional (may be NULL): ESH_CTL_* operations for "stty". Returns 0 on
	 * success, <0 if unsupported or invalid.
	 */
	int  (*ctl)(struct esh_stream *s, int op, long *val);
	/* optional (may be NULL): waits up to timeout_ms (< 0: no limit) for
	 * a byte, left to read, or until the shell's process is woken (a
	 * signal: ux_proc_wake()), as a blocked call ends on Linux. 1 when a
	 * byte is there, 0 otherwise. Without it, a shell waiting (sleep,
	 * button wait, the prompt) looks every 50 ms for ^C and signals.
	 */
	int  (*wait)(struct esh_stream *s, int timeout_ms);
};

/* time */
/* runs fn(arg) in a process of its own named name (espux_proc.h): a
 * task with stack bytes of stack on the boards, which owns arg; on Unix
 * a forked copy, input and output closed, its caller keeping arg to
 * free. Its id, <0 where the port has none.
 */
long esh_port_spawn(const char *name, int (*fn)(void *arg), void *arg, int stack);
/* stack 0 above: the stack of a shell task, for a shell made by
 * esh_port_bg_shell() on stream s, or with s NULL no input and its output
 * on the console; NULL where there is no background or no memory.
 * esh_destroy() frees it.
 */
struct esh_ctx *esh_port_bg_shell(struct esh_stream *s);
/* the lock of what shells share (the jobs of "&", the MQTT connection):
 * taken (1), given (0), recursive; nothing where shells are not tasks
 */
void esh_port_lock(int take);
unsigned long esh_port_ms(void);              /* monotonic milliseconds */
void esh_port_sleep_ms(unsigned long ms);
void esh_port_yield(void);                    /* feed watchdogs, let other tasks run */
#if ESH_CLOCK
long long esh_port_time(void);                /* wall clock: seconds since 1970, UTC */
int  esh_port_settime(long long t);           /* 0 if the clock was set */
#endif

/* file system. Paths are relative to its root, which is "": components
 * separated by single '/', never "." nor "..", no leading nor trailing
 * '/'. The core resolves the names typed by the user against the current
 * directory of each context. A flat file system lists only "", and fails
 * in esh_port_fs_mkdir().
 */
void *esh_port_fs_open(const char *name, const char *mode);  /* "r", "w", "a", "r+", "w+" */
int   esh_port_fs_read(void *f, void *buf, int len);         /* bytes read, 0 at EOF, <0 error */
int   esh_port_fs_write(void *f, const void *buf, int len);
long  esh_port_fs_seek(void *f, long off, int whence);       /* new position or <0 */
void  esh_port_fs_close(void *f);
int   esh_port_fs_remove(const char *name);                  /* 0 on success, files only */
int   esh_port_fs_rename(const char *from, const char *to);  /* files and directories */
int   esh_port_fs_mkdir(const char *name);                   /* 0 on success */
int   esh_port_fs_rmdir(const char *name);                   /* 0 on success, if empty */
/* 0 for a file (its size in *size), 1 for a directory, <0 if missing */
int   esh_port_fs_stat(const char *name, long *size);
/* calls cb() for each entry of directory dir, in name order, with a size
 * of -1 for directories; stops if cb() returns non-zero. <0 if dir is not
 * a directory.
 */
int   esh_port_fs_list(const char *dir, int (*cb)(void *arg, const char *name, long size), void *arg);
/* size and use, in kB, of the file system holding dir; <0 if unsupported */
int   esh_port_fs_info(const char *dir, long *total, long *used);

#if ESH_NET
/* sockets are small non-negative integers chosen by the port. A connect
 * or a send gives up after ms (< 0: when the system does; for a send, ms
 * without progress): ESH_TIMEOUT, or as soon as brk(arg), asked every
 * 100 ms or so when not NULL, returns non-zero (e.g. esh_break() for
 * ^C): ESH_BREAK. A send returns the bytes sent before, if any.
 */
int  esh_port_tcp_connect(const char *host, int port, long ms, int (*brk)(void *), void *arg);
int  esh_port_tcp_listen(int port);
/* returns a new socket, ESH_TIMEOUT or <0. peer receives "addr:port" */
int  esh_port_tcp_accept(int lsock, int timeout_ms, char *peer, int peerlen);
int  esh_port_udp_open(int port);                           /* port 0: any */
int  esh_port_sock_send(int s, const void *buf, int len, long ms, int (*brk)(void *), void *arg);
/* returns bytes, 0 when closed, ESH_TIMEOUT, or <0 */
int  esh_port_sock_recv(int s, void *buf, int len, int timeout_ms);
int  esh_port_udp_sendto(int s, const char *host, int port, const void *buf, int len);
int  esh_port_udp_recvfrom(int s, void *buf, int len, int timeout_ms,
                       char *from, int fromlen, int *fport);
void esh_port_sock_close(int s);
/* one ICMP echo to host: 0 with the time to the reply in *us, ESH_TIMEOUT
 * after timeout_ms or if host cannot be reached, -3 if it does not
 * resolve, -4 if the port cannot send it (no privilege, no support)
 */
int  esh_port_ping(const char *host, int timeout_ms, long *us);

#if ESH_OTA
/* firmware updates ("ota"): esh_port_ota_begin() prepares the place of
 * the next firmware for an image of size bytes (< 0: not known), NULL
 * with *why set when there is none (a flash too small for two) or it is
 * too small. esh_port_ota_write() takes the image in order, at least 64
 * bytes in its first call, whose header it checks. esh_port_ota_end()
 * then checks the whole image and makes it the one the next start runs
 * if ok, or gives it up, and frees ota. Both return 0, or -1 with *why
 * set. esh_port_ota_info() describes in buf where the firmware runs and
 * where an update goes, or why there are no updates: -1.
 */
void *esh_port_ota_begin(long size, const char **why);
int  esh_port_ota_write(void *ota, const void *buf, int len, const char **why);
int  esh_port_ota_end(void *ota, int ok, const char **why);
int  esh_port_ota_info(char *buf, int size);
#endif
#endif

#endif
