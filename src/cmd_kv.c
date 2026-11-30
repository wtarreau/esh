/* SPDX-License-Identifier: MIT */
/*
 * esh - "kv", strings kept across restarts, over espux's key/value store
 * (ux_kv_*: NVS on ESP, a hidden file on the Wio, a file on Unix):
 *
 *   kv get ns key [var]   prints the value, or sets var; status 1 if unset
 *   kv set ns key value...   the words joined by spaces
 *   kv del ns [key]       the key, or the whole namespace
 *   kv list [ns]          key=value lines, or the namespaces
 *
 * Every shell, telnet sessions included, sees the same store: a setting
 * changed from telnet is read by the main loop.
 */
#include "sh_priv.h"

#if ESH_KV
#include "espux_sys.h"

#define KV_SHORT 64             /* read on the stack */
#define KV_VAL   512            /* the longest value read */

/* a namespace or key: 1 to 15 characters, as NVS allows */
static int kv_name(struct esh_ctx *c, const char *s)
{
	if (!*s || strlen(s) > 15) {
		esh_eprintf(c, "kv: names of 1 to 15 characters: %s\n", s);
		return -1;
	}
	return 0;
}

/* the value into buf (KV_SHORT bytes), or into *big from the heap when
 * longer; the value's address, NULL if unset or on error
 */
static char *kv_read(struct esh_ctx *c, const char *ns, const char *key, char *buf, char **big)
{
	ux_err_t e = ux_kv_get(ns, key, buf, KV_SHORT);

	*big = NULL;
	if (e == UX_OK)
		return buf;
	if (e != UX_E2BIG)
		return NULL;
	*big = esh_malloc(KV_VAL);
	if (!*big)
		return NULL;
	e = ux_kv_get(ns, key, *big, KV_VAL);
	if (e == UX_OK)
		return *big;
	if (e == UX_E2BIG)
		esh_eprintf(c, "kv: value longer than %d bytes\n", KV_VAL - 1);
	return NULL;
}

static int kv_c_get(struct esh_ctx *c, int argc, char **argv)
{
	char buf[KV_SHORT], *big, *v;

	if (argc < 3 || argc > 4)
		return esh_usage(c, "kv");
	if (kv_name(c, argv[1]) || kv_name(c, argv[2]))
		return 1;
	v = kv_read(c, argv[1], argv[2], buf, &big);
	if (v) {
		if (argc == 4)
			esh_setvar(c, argv[3], v);
		else
			esh_printf(c, "%s\n", v);
	}
	esh_free(big);
	return !v;
}

static int kv_c_set(struct esh_ctx *c, int argc, char **argv)
{
	int i, l, n = 0;
	ux_err_t e;
	char *v;

	if (argc < 4)
		return esh_usage(c, "kv");
	if (kv_name(c, argv[1]) || kv_name(c, argv[2]))
		return 1;
	/* the words joined by spaces */
	for (i = 3; i < argc; i++)
		n += strlen(argv[i]) + 1;
	if (n > KV_VAL) {
		esh_eprintf(c, "kv: value longer than %d bytes\n", KV_VAL - 1);
		return 1;
	}
	v = esh_malloc(n);
	if (!v)
		return 1;
	for (n = 0, i = 3; i < argc; i++) {
		if (i > 3)
			v[n++] = ' ';
		l = strlen(argv[i]);
		memcpy(v + n, argv[i], l);
		n += l;
	}
	v[n] = 0;
	e = ux_kv_set(argv[1], argv[2], v);
	esh_free(v);
	if (e != UX_OK) {
		esh_eprintf(c, "kv: cannot save it\n");
		return 1;
	}
	return 0;
}

static int kv_c_del(struct esh_ctx *c, int argc, char **argv)
{
	if (argc < 2 || argc > 3)
		return esh_usage(c, "kv");
	if (kv_name(c, argv[1]) || (argc == 3 && kv_name(c, argv[2])))
		return 1;
	return ux_kv_del(argv[1], argc == 3 ? argv[2] : NULL) != UX_OK;
}

struct kv_list {
	struct esh_ctx *c;
	const char *ns;
};

static int kv_show(void *arg, const char *key)
{
	struct kv_list *l = arg;
	char buf[KV_SHORT], *big, *v;

	v = kv_read(l->c, l->ns, key, buf, &big);
	if (v)
		esh_printf(l->c, "%s=%s\n", key, v);
	esh_free(big);
	return esh_break(l->c);
}

/* a namespace's name */
static int kv_show_ns(void *arg, const char *ns)
{
	struct esh_ctx *c = arg;

	esh_printf(c, "%s\n", ns);
	return esh_break(c);
}

static int kv_c_list(struct esh_ctx *c, int argc, char **argv)
{
	struct kv_list l;

	if (argc > 2)
		return esh_usage(c, "kv");
	if (argc == 1)
		return ux_kv_list(NULL, kv_show_ns, c) <= 0;
	if (kv_name(c, argv[1]))
		return 1;
	l.c = c;
	l.ns = argv[1];
	return ux_kv_list(argv[1], kv_show, &l) <= 0;
}

static const struct esh_subcmd kv_sub[] = {
	{ "get",  kv_c_get,  "get ns key [var] - prints the value, or sets var; status 1 if not set" },
	{ "set",  kv_c_set,  "set ns key value... - saves it (the words joined by spaces)" },
	{ "del",  kv_c_del,  "del ns [key] - removes the key, or the whole namespace" },
	{ "list", kv_c_list, "list [ns] - key=value lines, or the namespaces" },
};

static int c_kv(struct esh_ctx *c, int argc, char **argv)
{
	return esh_subcmd(c, argc, argv);
}

ESH_CMD_TABLE(esh_kv_cmds,
	{ "kv", c_kv, "kv get|set|del|list ns ... - strings kept across restarts", ESH_SUB(kv_sub) },
);

#endif
