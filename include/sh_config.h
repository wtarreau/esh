/*
 * esh - build-time configuration. Every value may be overridden with -D or
 * by a port-specific header named by ESH_PORT_CONFIG.
 */
#ifndef SH_CONFIG_H
#define SH_CONFIG_H

#ifdef ESH_PORT_CONFIG
#include ESH_PORT_CONFIG
#endif

#ifndef ESH_LINE_MAX
#define ESH_LINE_MAX       256    /* longest input line accepted by the editor */
#endif
#ifndef ESH_HIST_SIZE
#define ESH_HIST_SIZE      1024   /* bytes of history kept per session */
#endif
#ifndef ESH_MAX_FD
#define ESH_MAX_FD         10     /* handles #0..#(ESH_MAX_FD-1) */
#endif
#ifndef ESH_STACK_RESERVE
#define ESH_STACK_RESERVE  4096   /* a task's stack left to the system's calls */
#endif
#ifndef ESH_MAX_BG
#define ESH_MAX_BG         4      /* commands at once in the background ("&") */
#endif
#ifndef ESH_MAX_DEPTH
#define ESH_MAX_DEPTH      32     /* nested function calls / $(..) / source */
#endif
#ifndef ESH_MAX_NEST
#define ESH_MAX_NEST       64     /* nested compound commands */
#endif
#ifndef ESH_MAX_REDIR
#define ESH_MAX_REDIR      6      /* redirections on a single command */
#endif
#ifndef ESH_CAPTURE_MAX
#define ESH_CAPTURE_MAX    8192   /* max output kept by $(..), pipes and >@var */
#endif
#ifndef ESH_SCRIPT_MAX
#define ESH_SCRIPT_MAX     16384  /* max script file / multi-line input size */
#endif
/* 1: a loaded script kept without its comments and the blanks it does
 * not need, as the parser finds them (for small boards: an extra parse)
 */
#ifndef ESH_COMPACT
#define ESH_COMPACT        0
#endif
#ifndef ESH_PATH_MAX
#define ESH_PATH_MAX       96     /* longest path, current directory included */
#endif
#ifndef ESH_EDIT_MAX_LINES
#define ESH_EDIT_MAX_LINES 1000   /* max lines handled by the 'edit' command */
#endif

/* optional features */
#ifndef ESH_NET
#define ESH_NET            1      /* tcp/udp commands, needs esh_port_tcp_* / esh_port_udp_* */
#endif
#ifndef ESH_EDIT
#define ESH_EDIT           1      /* 'edit' command */
#endif
#ifndef ESH_XMODEM
#define ESH_XMODEM         1      /* 'xrecv', 'xsend', 'ysend' on the console */
#endif
#ifndef ESH_DISP
#define ESH_DISP           1      /* 'disp' drawing, needs espux's lib (gfx, png, vt) */
#endif
#ifndef ESH_CLOCK
#define ESH_CLOCK          1      /* 'date', needs esh_port_time() / esh_port_settime() */
#endif
#ifndef ESH_JSON
#define ESH_JSON           1      /* 'json', needs espux's lib (json.c) */
#endif
#ifndef ESH_KV
#define ESH_KV             1      /* 'kv', needs espux's ux_kv_* */
#endif
#ifndef ESH_OTA
#define ESH_OTA            0      /* 'ota', needs esh_port_ota_* and ESH_NET */
#endif

/* memory allocator */
#ifndef esh_malloc
#include <stdlib.h>
#define esh_malloc  malloc
#define esh_realloc realloc
#define esh_free    free
#endif

/* buffer of file transfers ("http recv"...): large writes are much faster
 * on SD cards. ESH_XFER_MALLOC may name a port function giving memory
 * suited to file I/O (e.g. DMA capable), freed by esh_free.
 */
#ifndef ESH_XFER_BUF
#define ESH_XFER_BUF       4096
#endif
#ifdef ESH_XFER_MALLOC
void *ESH_XFER_MALLOC(unsigned long size);
#define esh_malloc_xfer    ESH_XFER_MALLOC
#else
#define esh_malloc_xfer    esh_malloc
#endif

#endif
