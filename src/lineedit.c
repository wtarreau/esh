/*
 * esh - VT100 line editor with history and completion.
 *
 * Keys: arrows, Home/End/Del, ^A ^E ^B ^F ^D ^H ^K ^U ^W ^L ^P ^N, Tab, ^V.
 */
#include "sh_priv.h"

/* ---- history: NUL-terminated entries packed in c->hist, oldest first ---- */

const char *esh_hist_get(struct esh_ctx *c, int idx)
{
	int p = c->hist_len, q;

	while (p > 0) {
		q = p - 1;
		while (q > 0 && c->hist[q - 1])
			q--;
		if (!idx--)
			return c->hist + q;
		p = q;
	}
	return NULL;
}

void esh_hist_add(struct esh_ctx *c, const char *line)
{
	int n = strlen(line) + 1, l;
	const char *last = esh_hist_get(c, 0);

	if (n == 1 || n > ESH_HIST_SIZE || (last && !strcmp(last, line)))
		return;
	while (c->hist_len + n > ESH_HIST_SIZE) {
		l = strlen(c->hist) + 1;
		memmove(c->hist, c->hist + l, c->hist_len - l);
		c->hist_len -= l;
	}
	memcpy(c->hist + c->hist_len, line, n);
	c->hist_len += n;
}

/* ---- editor ---- */

struct le {
	struct esh_ctx *c;
	const char *prompt;
	char *buf;
	int size, len, pos;
	int cols;                /* the terminal's width, 0: unknown */
	int crow;                /* with cols: the cursor's row below the prompt's */
};

/* all editing output goes through here, so that "stty -echo" hides it */
static void out(struct le *l, const char *s, int n)
{
	if (!l->c->noecho)
		esh_con_write(l->c, s, n);
}

/* the line on several rows of a known width: the cursor goes back to
 * the prompt's row, all is drawn again below it, then the cursor where
 * it belongs. A line ending on the last column gets a CR LF, so that the
 * cursor's place does not depend on the terminal's pending wrap.
 */
static void le_refresh_rows(struct le *l)
{
	char tmp[16];
	int n, plen = strlen(l->prompt), end, at;

	if (l->crow) {
		n = esh_snprintf(tmp, sizeof(tmp), "\x1b[%dA", l->crow);
		out(l, tmp, n);
	}
	out(l, "\r\x1b[J", 4);
	out(l, l->prompt, plen);
	out(l, l->buf, l->len);
	end = plen + l->len;
	if (end && end % l->cols == 0)
		out(l, "\r\n", 2);
	at = plen + l->pos;
	if (end / l->cols > at / l->cols) {
		n = esh_snprintf(tmp, sizeof(tmp), "\x1b[%dA", end / l->cols - at / l->cols);
		out(l, tmp, n);
	}
	out(l, "\r", 1);
	if (at % l->cols) {
		n = esh_snprintf(tmp, sizeof(tmp), "\x1b[%dC", at % l->cols);
		out(l, tmp, n);
	}
	l->crow = at / l->cols;
}

static void le_refresh(struct le *l)
{
	char tmp[16];
	int n;

	if (l->cols) {
		le_refresh_rows(l);
		return;
	}
	out(l, "\r", 1);
	out(l, l->prompt, strlen(l->prompt));
	out(l, l->buf, l->len);
	out(l, "\x1b[K", 3);
	if (l->len > l->pos) {
		n = esh_snprintf(tmp, sizeof(tmp), "\x1b[%dD", l->len - l->pos);
		out(l, tmp, n);
	}
}

/* on several rows, the cursor after the line before writing below it */
static void le_end(struct le *l)
{
	if (l->cols && l->pos != l->len) {
		l->pos = l->len;
		le_refresh(l);
	}
}

/* the cursor one character left */
static void le_left(struct le *l)
{
	l->pos--;
	if (l->cols)
		le_refresh(l);
	else
		out(l, "\b", 1);
}

static void le_insert(struct le *l, const char *s, int n)
{
	if (l->len + n > l->size - 1)
		n = l->size - 1 - l->len;
	if (n <= 0)
		return;
	memmove(l->buf + l->pos + n, l->buf + l->pos, l->len - l->pos);
	memcpy(l->buf + l->pos, s, n);
	l->len += n;
	l->pos += n;
	if (l->pos == l->len && !l->cols)
		out(l, s, n);
	else
		le_refresh(l);
}

static void le_delete(struct le *l, int from, int to)
{
	if (from < 0)
		from = 0;
	if (to > l->len)
		to = l->len;
	if (from >= to)
		return;
	memmove(l->buf + from, l->buf + to, l->len - to);
	l->len -= to - from;
	l->pos = from;
	le_refresh(l);
}

static void le_set(struct le *l, const char *s)
{
	int n = strlen(s);

	if (n > l->size - 1)
		n = l->size - 1;
	memcpy(l->buf, s, n);
	l->len = l->pos = n;
	le_refresh(l);
}

/* completion of command names (first word) or file names */
struct cmpl {
	struct le *l;
	const char *dir;         /* directory part of a file name, as typed */
	const char *w;
	int wl, count, cl, print;
	char common[64];
};

static void cm_add(struct cmpl *m, const char *name)
{
	int i;

	if (strncmp(name, m->w, m->wl))
		return;
	if (m->print) {
		out(m->l, name, strlen(name));
		out(m->l, "  ", 2);
		return;
	}
	if (!m->count++) {
		m->cl = strlen(name);
		if (m->cl > (int)sizeof(m->common) - 1)
			m->cl = sizeof(m->common) - 1;
		memcpy(m->common, name, m->cl);
		return;
	}
	for (i = 0; i < m->cl && m->common[i] == name[i]; i++)
		;
	m->cl = i;
}

/* directories end with '/' */
static int cm_file(void *arg, const char *name, long size)
{
	char buf[64];

	if (size < 0) {
		esh_snprintf(buf, sizeof(buf), "%s/", name);
		name = buf;
	}
	cm_add(arg, name);
	return 0;
}

static void cm_all(struct cmpl *m, int first)
{
	struct esh_cmd_table *t;
	struct esh_func *f;
	int i;

	char path[ESH_PATH_MAX];

	if (!first) {
		if (!*m->dir)
			esh_port_fs_list(m->l->c->cwd, cm_file, m);
		else if (esh_path(m->l->c, m->dir, path, sizeof(path)))
			esh_port_fs_list(path, cm_file, m);
		return;
	}
	for (t = esh_tables; t; t = t->next)
		for (i = 0; i < t->count; i++)
			cm_add(m, t->cmds[i].name);
	for (f = m->l->c->funcs; f; f = f->next)
		cm_add(m, f->name);
}

static void le_complete(struct le *l)
{
	struct cmpl m;
	char word[66], *slash;	/* room to split "dir/name" */
	int ws = l->pos, first = 1, i;

	while (ws > 0 && !strchr(" ;|&(", l->buf[ws - 1]))
		ws--;
	for (i = ws - 1; i >= 0; i--) {
		if (strchr(";|&(", l->buf[i]))
			break;
		if (l->buf[i] != ' ') {
			first = 0;
			break;
		}
	}
	if (l->pos - ws >= 64)
		return;
	memcpy(word, l->buf + ws, l->pos - ws);
	word[l->pos - ws] = 0;
	memset(&m, 0, sizeof(m));
	m.l = l;
	m.dir = "";
	m.w = word;
	slash = first ? NULL : strrchr(word, '/');
	if (slash) {
		/* "dir/na": "na" is completed in "dir", "/na" in the root */
		memmove(slash + 2, slash + 1, strlen(slash + 1) + 1);
		slash[1] = 0;
		m.dir = word;
		m.w = slash + 2;
	}
	m.wl = strlen(m.w);
	cm_all(&m, first);
	if (!m.count) {
		out(l, "\a", 1);
	} else if (m.count == 1) {
		le_insert(l, m.common + m.wl, m.cl - m.wl);
		if (m.common[m.cl - 1] != '/')
			le_insert(l, " ", 1);
	} else if (m.cl > m.wl) {
		le_insert(l, m.common + m.wl, m.cl - m.wl);
	} else {
		le_end(l);
		out(l, "\n", 1);
		m.print = 1;
		cm_all(&m, first);
		out(l, "\n", 1);
		l->crow = 0;
		le_refresh(l);
	}
}

static int le_dumb(struct esh_ctx *c, char *buf, int size)
{
	int len = 0, ch;

	for (;;) {
		/* a "kill -HUP" ending the shell: it wakes a console which
		 * can be, others are asked every 250 ms
		 */
		ch = esh_con_getc(c, c->con->wait ? -1 : 250);
		if (ch == ESH_TIMEOUT) {
			if (esh_signalled(c) && c->hup)
				return -1;
			continue;
		}
		if (ch == ESH_EOF) {
			if (!len)
				return -1;
			break;
		}
		if (ch == '\n')
			break;
		if (ch != '\r' && len < size - 1)
			buf[len++] = ch;
	}
	buf[len] = 0;
	return len;
}

static void le_hist(struct le *l, int *hidx, char **saved, int dir)
{
	int ni = *hidx + dir;
	const char *h;

	if (ni < -1)
		return;
	if (ni == -1) {
		h = *saved ? *saved : "";
	} else {
		h = esh_hist_get(l->c, ni);
		if (!h)
			return;
		if (*hidx == -1) {
			esh_free(*saved);
			*saved = esh_strndup(l->buf, l->len);
		}
	}
	*hidx = ni;
	le_set(l, h);
}

int esh_readline(struct esh_ctx *c, const char *prompt, char *buf, int size, const char *init)
{
	struct le l;
	char *saved = NULL, ch8;
	int ch, n, hidx = -1, ret;
	long val;

	if (!(c->con->flags & ESH_STREAM_TTY))
		return le_dumb(c, buf, size);
	l.c = c;
	l.prompt = prompt ? prompt : "";
	l.buf = buf;
	l.size = size;
	l.len = l.pos = 0;
	l.crow = 0;
	val = 0;
	l.cols = c->con->ctl && !c->con->ctl(c->con, ESH_CTL_GET_COLS, &val) && val > 0 ? val : 0;
	if (init) {
		le_set(&l, init);
	} else {
		esh_con_write(c, l.prompt, strlen(l.prompt));
	}
	for (;;) {
		/* a "kill": a hang up ends the shell, another signal is a
		 * ^C. It wakes a console which can be, others are asked
		 * every 250 ms.
		 */
		ch = esh_con_getc(c, c->con->wait ? -1 : 250);
		if (ch == ESH_TIMEOUT) {
			if (!esh_signalled(c))
				continue;
			le_end(&l);
			if (c->hup) {
				esh_con_write(c, "\n", 1);
				ret = -1;
			} else {
				esh_con_write(c, "^C\n", 3);
				ret = -2;
			}
			goto end;
		}
		if (c->last_cr && (ch == '\n' || ch == 0)) {
			c->last_cr = 0;
			continue;
		}
		c->last_cr = 0;
		if (ch == c->erase && ch)
			ch = 127;
		switch (ch) {
		case ESH_EOF:
			if (!l.len) {
				ret = -1;
				goto end;
			}
			/* fall through */
		case '\r':
			c->last_cr = ch == '\r';
			/* fall through */
		case '\n':
			le_end(&l);
			esh_con_write(c, "\n", 1);
			ret = l.len;
			goto end;
		case 3:                         /* ^C */
			le_end(&l);
			esh_con_write(c, "^C\n", 3);
			ret = -2;
			goto end;
		case 4:                         /* ^D */
			if (!l.len) {
				esh_con_write(c, "\n", 1);
				ret = -1;
				goto end;
			}
			le_delete(&l, l.pos, l.pos + 1);
			break;
		case 1: l.pos = 0; le_refresh(&l); break;
		case 5: l.pos = l.len; le_refresh(&l); break;
		case 2:
			if (l.pos > 0)
				le_left(&l);
			break;
		case 6:
			if (l.pos < l.len) {
				l.pos++;
				le_refresh(&l);
			}
			break;
		case 8: case 127:
			le_delete(&l, l.pos - 1, l.pos);
			break;
		case 11: l.len = l.pos; le_refresh(&l); break;
		case 21: le_delete(&l, 0, l.pos); break;
		case 23:
			n = l.pos;
			while (n > 0 && l.buf[n - 1] == ' ')
				n--;
			while (n > 0 && l.buf[n - 1] != ' ')
				n--;
			le_delete(&l, n, l.pos);
			break;
		case 12:
			out(&l, "\x1b[H\x1b[2J", 7);
			l.crow = 0;
			le_refresh(&l);
			break;
		case 16: le_hist(&l, &hidx, &saved, 1); break;
		case 14: le_hist(&l, &hidx, &saved, -1); break;
		case '\t': le_complete(&l); break;
		case 22:
			/* ^V: the next key is inserted as is, e.g. a tab */
			ch = esh_con_getc(c, -1);
			if (ch > 0 && ch < 256) {
				ch8 = ch;
				le_insert(&l, &ch8, 1);
			}
			break;
		case 27:
			ch = esh_con_getc(c, 100);
			if (ch != '[' && ch != 'O')
				break;
			n = 0;
			while ((ch = esh_con_getc(c, 100)) == ';' || (ch >= '0' && ch <= '9'))
				n = ch == ';' ? 0 : n * 10 + ch - '0';
			switch (ch) {
			case 'A': le_hist(&l, &hidx, &saved, 1); break;
			case 'B': le_hist(&l, &hidx, &saved, -1); break;
			case 'C':
				if (l.pos < l.len) {
					l.pos++;
					le_refresh(&l);
				}
				break;
			case 'D':
				if (l.pos > 0)
					le_left(&l);
				break;
			case 'H': l.pos = 0; le_refresh(&l); break;
			case 'F': l.pos = l.len; le_refresh(&l); break;
			case '~':
				if (n == 1 || n == 7) {
					l.pos = 0;
					le_refresh(&l);
				} else if (n == 4 || n == 8) {
					l.pos = l.len;
					le_refresh(&l);
				} else if (n == 3)
					le_delete(&l, l.pos, l.pos + 1);
				break;
			}
			break;
		default:
			if (ch >= 32 && ch < 256) {
				ch8 = ch;
				le_insert(&l, &ch8, 1);
			}
		}
	}
end:
	buf[ret > 0 ? ret : 0] = 0;
	esh_free(saved);
	return ret;
}
