/*
 * esh - system interface of the Unix port.
 *
 * With a regular libc this only includes the usual headers. With nolibc
 * (which defines NOLIBC and is force-included by the build), the missing
 * functions are implemented here with raw system calls: sockets, termios,
 * sigaction (SIG_IGN/SIG_DFL only), rename, statfs and
 * process_vm_readv/writev. Name resolution is limited to numeric IPv4
 * addresses and "localhost" there.
 */
#ifndef PORT_UNIX_COMPAT_H
#define PORT_UNIX_COMPAT_H

#ifndef NOLIBC
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <dirent.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/ioctl.h>

#ifndef NOLIBC

#include <termios.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <netdb.h>

#define HAVE_DNS 1

static inline int sig_set(int sig, void (*handler)(int))
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handler;
	return sigaction(sig, &sa, NULL);
}

static inline int fs_usage(const char *path, long *total_kb, long *used_kb)
{
	struct statvfs sv;

	if (statvfs(path, &sv))
		return -1;
	*total_kb = (long)(sv.f_blocks * sv.f_frsize / 1024);
	*used_kb = (long)((sv.f_blocks - sv.f_bfree) * sv.f_frsize / 1024);
	return 0;
}

/* directory iteration */
struct dir_it {
	DIR *d;
};

static inline struct dir_it *dir_open(const char *path)
{
	struct dir_it *it = malloc(sizeof(*it));

	if (it && !(it->d = opendir(path))) {
		free(it);
		it = NULL;
	}
	return it;
}

static inline const char *dir_next(struct dir_it *it)
{
	struct dirent *de = readdir(it->d);

	return de ? de->d_name : NULL;
}

static inline void dir_close(struct dir_it *it)
{
	closedir(it->d);
	free(it);
}

#else /* NOLIBC */

#include <linux/in.h>
#include <linux/termios.h>
#include <linux/uio.h>
#include <asm/socket.h>
#include <asm/statfs.h>

#define AF_INET       2
#if defined(__mips__)
#define SOCK_STREAM   2
#define SOCK_DGRAM    1
#else
#define SOCK_STREAM   1
#define SOCK_DGRAM    2
#endif
#define MSG_NOSIGNAL  0x4000
#define MSG_DONTWAIT  0x40
#define TCSANOW       0
#define TCSADRAIN     1
#define TCSAFLUSH     2

typedef unsigned int socklen_t;

#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
static inline uint16_t htons(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }
static inline uint32_t htonl(uint32_t v) { return __builtin_bswap32(v); }
#else
static inline uint16_t htons(uint16_t v) { return v; }
static inline uint32_t htonl(uint32_t v) { return v; }
#endif
#define ntohs htons
#define ntohl htonl

static inline int socket(int domain, int type, int proto)
{
	return __sysret(my_syscall3(__NR_socket, domain, type, proto));
}

static inline int connect(int fd, const void *sa, socklen_t len)
{
	return __sysret(my_syscall3(__NR_connect, fd, sa, len));
}

static inline int bind(int fd, const void *sa, socklen_t len)
{
	return __sysret(my_syscall3(__NR_bind, fd, sa, len));
}

static inline int listen(int fd, int backlog)
{
	return __sysret(my_syscall2(__NR_listen, fd, backlog));
}

static inline int accept(int fd, void *sa, socklen_t *len)
{
	return __sysret(my_syscall4(__NR_accept4, fd, sa, len, 0));
}

static inline int setsockopt(int fd, int level, int opt, const void *val, socklen_t len)
{
	return __sysret(my_syscall5(__NR_setsockopt, fd, level, opt, val, len));
}

static inline int getsockopt(int fd, int level, int opt, void *val, socklen_t *len)
{
	return __sysret(my_syscall5(__NR_getsockopt, fd, level, opt, val, len));
}

static inline int fcntl(int fd, int cmd, long arg)
{
	return __sysret(my_syscall3(__NR_fcntl, fd, cmd, arg));
}

static inline ssize_t sendto(int fd, const void *buf, size_t len, int flags, const void *sa, socklen_t salen)
{
	return __sysret(my_syscall6(__NR_sendto, fd, buf, len, flags, sa, salen));
}

static inline ssize_t recvfrom(int fd, void *buf, size_t len, int flags, void *sa, socklen_t *salen)
{
	return __sysret(my_syscall6(__NR_recvfrom, fd, buf, len, flags, sa, salen));
}

static inline ssize_t send(int fd, const void *buf, size_t len, int flags)
{
	return sendto(fd, buf, len, flags, NULL, 0);
}

static inline ssize_t recv(int fd, void *buf, size_t len, int flags)
{
	return recvfrom(fd, buf, len, flags, NULL, NULL);
}

static inline int tcgetattr(int fd, struct termios *t)
{
	return ioctl(fd, TCGETS, t);
}

static inline int tcsetattr(int fd, int action, const struct termios *t)
{
	return ioctl(fd, action == TCSANOW ? TCSETS : action == TCSADRAIN ? TCSETSW : TCSETSF, t);
}

/* the kernel's termios keeps the speed in c_cflag (input speed = output) */
typedef unsigned int speed_t;

static inline speed_t cfgetospeed(const struct termios *t)
{
	return t->c_cflag & CBAUD;
}

static inline int cfsetospeed(struct termios *t, speed_t s)
{
	t->c_cflag = (t->c_cflag & ~(CBAUD | CIBAUD)) | (s & CBAUD);
	return 0;
}

static inline int cfsetispeed(struct termios *t, speed_t s)
{
	(void)t; (void)s;
	return 0;
}

static inline int isatty(int fd)
{
	struct termios t;

	return ioctl(fd, TCGETS, &t) == 0;
}

static inline int rename(const char *from, const char *to)
{
#ifdef __NR_renameat2
	return __sysret(my_syscall5(__NR_renameat2, AT_FDCWD, from, AT_FDCWD, to, 0));
#elif defined(__NR_renameat)
	return __sysret(my_syscall4(__NR_renameat, AT_FDCWD, from, AT_FDCWD, to));
#else
	return __sysret(my_syscall2(__NR_rename, from, to));
#endif
}

static inline ssize_t process_vm_readv(pid_t pid, const struct iovec *l, unsigned long ln,
                                       const struct iovec *r, unsigned long rn, unsigned long flags)
{
	return __sysret(my_syscall6(__NR_process_vm_readv, pid, l, ln, r, rn, flags));
}

static inline ssize_t process_vm_writev(pid_t pid, const struct iovec *l, unsigned long ln,
                                        const struct iovec *r, unsigned long rn, unsigned long flags)
{
	return __sysret(my_syscall6(__NR_process_vm_writev, pid, l, ln, r, rn, flags));
}

/* only SIG_IGN and SIG_DFL are needed, so no signal restorer is required */
static inline int sig_set(int sig, void (*handler)(int))
{
	struct sigaction sa;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = handler;
	return __sysret(my_syscall4(__NR_rt_sigaction, sig, &sa, NULL, sizeof(sa.sa_mask)));
}

static inline int fs_usage(const char *path, long *total_kb, long *used_kb)
{
	struct statfs sf;

	if (__sysret(my_syscall2(__NR_statfs, path, &sf)))
		return -1;
	*total_kb = (long)(sf.f_blocks * sf.f_bsize / 1024);
	*used_kb = (long)((sf.f_blocks - sf.f_bfree) * sf.f_bsize / 1024);
	return 0;
}

/* directory iteration with getdents64(), several entries per call. Note:
 * nolibc's readdir_r() is not used as it truncates 64-bit directory
 * offsets (e.g. ext4 hashes) and then stops after the first entry.
 */
struct dir_it {
	int fd, len, pos;
	char buf[2048] __attribute__((aligned(8)));
};

static inline struct dir_it *dir_open(const char *path)
{
	struct dir_it *it = malloc(sizeof(*it));

	if (!it)
		return NULL;
	it->fd = open(path, O_RDONLY | O_DIRECTORY);
	if (it->fd < 0) {
		free(it);
		return NULL;
	}
	it->len = it->pos = 0;
	return it;
}

static inline const char *dir_next(struct dir_it *it)
{
	struct linux_dirent64 *de;

	if (it->pos >= it->len) {
		it->len = sys_getdents64(it->fd, (void *)it->buf, sizeof(it->buf));
		it->pos = 0;
		if (it->len <= 0)
			return NULL;
	}
	de = (void *)(it->buf + it->pos);
	it->pos += de->d_reclen;
	return de->d_name;
}

static inline void dir_close(struct dir_it *it)
{
	close(it->fd);
	free(it);
}

#define execv(path, argv) execve(path, argv, environ)

#endif /* NOLIBC */

#endif
