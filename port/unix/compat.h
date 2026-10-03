/*
 * esh - system interface of the Unix port. Everything the port needs from
 * the system goes through here, so that other libcs may be supported.
 */
#ifndef PORT_UNIX_COMPAT_H
#define PORT_UNIX_COMPAT_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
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

#endif
