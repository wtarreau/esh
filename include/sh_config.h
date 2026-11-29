/*
 * esh - build-time configuration. Every value may be overridden with -D or
 * by a port-specific header named by SH_PORT_CONFIG.
 */
#ifndef SH_CONFIG_H
#define SH_CONFIG_H

#ifdef SH_PORT_CONFIG
#include SH_PORT_CONFIG
#endif

#ifndef SH_LINE_MAX
#define SH_LINE_MAX       256    /* longest input line accepted by the editor */
#endif
#ifndef SH_HIST_SIZE
#define SH_HIST_SIZE      1024   /* bytes of history kept per session */
#endif
#ifndef SH_MAX_FD
#define SH_MAX_FD         10     /* handles #0..#(SH_MAX_FD-1) */
#endif
#ifndef SH_MAX_DEPTH
#define SH_MAX_DEPTH      32     /* nested function calls / $(..) / source */
#endif
#ifndef SH_MAX_NEST
#define SH_MAX_NEST       64     /* nested compound commands */
#endif
#ifndef SH_MAX_REDIR
#define SH_MAX_REDIR      6      /* redirections on a single command */
#endif
#ifndef SH_CAPTURE_MAX
#define SH_CAPTURE_MAX    8192   /* max output kept by $(..), pipes and >@var */
#endif
#ifndef SH_SCRIPT_MAX
#define SH_SCRIPT_MAX     16384  /* max script file / multi-line input size */
#endif
#ifndef SH_PATH_MAX
#define SH_PATH_MAX       96     /* longest path, current directory included */
#endif
#ifndef SH_EDIT_MAX_LINES
#define SH_EDIT_MAX_LINES 1000   /* max lines handled by the 'edit' command */
#endif

/* optional features */
#ifndef SH_NET
#define SH_NET            1      /* tcp/udp commands, needs port_tcp_* / port_udp_* */
#endif
#ifndef SH_EDIT
#define SH_EDIT           1      /* 'edit' command */
#endif
#ifndef SH_XMODEM
#define SH_XMODEM         1      /* 'xrecv', 'xsend', 'ysend' on the console */
#endif
#ifndef SH_DISP
#define SH_DISP           1      /* 'disp' drawing, needs espux's lib (gfx, png, vt) */
#endif
#ifndef SH_CLOCK
#define SH_CLOCK          1      /* 'date', needs port_time() / port_settime() */
#endif
#ifndef SH_JSON
#define SH_JSON           1      /* 'json', needs espux's lib (json.c) */
#endif
#ifndef SH_KV
#define SH_KV             1      /* 'kv', needs espux's ux_kv_* */
#endif

/* memory allocator */
#ifndef sh_malloc
#include <stdlib.h>
#define sh_malloc  malloc
#define sh_realloc realloc
#define sh_free    free
#endif

/* buffer of file transfers ("http recv"...): large writes are much faster
 * on SD cards. SH_XFER_MALLOC may name a port function giving memory
 * suited to file I/O (e.g. DMA capable), freed by sh_free.
 */
#ifndef SH_XFER_BUF
#define SH_XFER_BUF       4096
#endif
#ifdef SH_XFER_MALLOC
void *SH_XFER_MALLOC(unsigned long size);
#define sh_malloc_xfer    SH_XFER_MALLOC
#else
#define sh_malloc_xfer    sh_malloc
#endif

#endif
