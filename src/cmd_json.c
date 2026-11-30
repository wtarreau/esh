/* SPDX-License-Identifier: MIT */
/*
 * esh - JSON, over espux's lib/json.c (shared with ebasic's JSONDEC$ and
 * JSONENC$):
 *
 *   json path [file]      the value at path ("a.b[2].c", "" for all) in
 *                         the file or the input, e.g. after "http get"
 *   json -e words...      the words quoted and escaped as a JSON string
 *
 * The document is read once, as a stream: only the value is kept.
 */
#include "sh_priv.h"

#if ESH_JSON
#include "espux_json.h"

#define JSON_VAL 1024           /* the longest value printed */

/* the rest of the document, from the input or the file */
static int js_read(void *arg, void *buf, int len)
{
	struct esh_io *io = arg;
	char *p = buf;
	int n, ch;

	for (n = 0; n < len && (ch = esh_io_getc(io, -1)) >= 0; n++)
		p[n] = ch;
	return n;
}

static int json_enc(struct esh_ctx *c, int argc, char **argv)
{
	int i, n = 0, r = 1;
	char *s, *o;

	for (i = 2; i < argc; i++)
		n += strlen(argv[i]) + 1;
	s = esh_malloc(n + 1);
	o = esh_malloc(JSON_VAL);
	if (s && o) {
		for (n = 0, i = 2; i < argc; i++) {
			if (i > 2)
				s[n++] = ' ';
			memcpy(s + n, argv[i], strlen(argv[i]));
			n += strlen(argv[i]);
		}
		n = ux_json_enc(o, JSON_VAL - 1, s, n, UX_CS_UTF8);
		if (n < 0)
			esh_eprintf(c, "json: more than %d bytes\n", JSON_VAL - 1);
		else {
			o[n++] = '\n';
			esh_write(c, 1, o, n);
			r = 0;
		}
	}
	esh_free(s);
	esh_free(o);
	return r;
}

static int c_json(struct esh_ctx *c, int argc, char **argv)
{
	struct ux_json *j;
	struct esh_io *io;
	char *o;
	int n;

	if (argc >= 2 && !strcmp(argv[1], "-e"))
		return json_enc(c, argc, argv);
	if (argc < 2 || argc > 3)
		return esh_usage(c, argv[0]);
	io = argc == 3 ? esh_file_open(c, argv[2], "r") : esh_get_io(c, 0);
	if (io && argc == 2)
		esh_io_ref(io);
	if (!io) {
		esh_eprintf(c, argc == 3 ? "%s: cannot open\n" : "json: no input\n", argv[2]);
		return 1;
	}
	/* the parser's state holds a buffer: on the heap, not the stack */
	j = esh_malloc(sizeof(*j));
	o = esh_malloc(JSON_VAL);
	n = UX_ENOMEM;
	if (j && o) {
		memset(j, 0, sizeof(*j));
		j->read = js_read;
		j->arg = io;
		j->cs = UX_CS_UTF8;
		n = ux_json_get(j, argv[1], o, JSON_VAL - 1);
	}
	esh_io_unref(io);
	if (n >= 0) {
		o[n++] = '\n';
		esh_write(c, 1, o, n);
	} else if (n == UX_EINVAL)
		esh_eprintf(c, "json: malformed document or path\n");
	else if (n == UX_E2BIG)
		esh_eprintf(c, "json: value longer than %d bytes\n", JSON_VAL - 1);
	esh_free(j);
	esh_free(o);
	/* 1: not there, 2: an error */
	return n >= 0 ? 0 : n == UX_ENOENT ? 1 : 2;
}

ESH_CMD_TABLE(esh_json_cmds,
	{ "json", c_json, "json path [file] | json -e words... - a value from a JSON document "
	                  "(path a.b[2].c; status 1 if missing), or the words as a JSON string" },
);

#endif
