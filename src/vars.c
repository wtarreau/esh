/*
 * esh - variables, local frames and functions.
 */
#include "sh_priv.h"

static struct sh_var *var_find(struct sh_ctx *c, const char *name, int n)
{
	struct sh_var *v;

	for (v = c->vars; v; v = v->next)
		if (!strncmp(v->name, name, n) && !v->name[n])
			return v;
	return NULL;
}

const char *sh_getvarn(struct sh_ctx *c, const char *name, int n)
{
	struct sh_var *v = var_find(c, name, n);

	if (v)
		return v->val;
	if (n == 6 && !memcmp(name, "RANDOM", 6)) {
		c->rnd ^= c->rnd << 13;
		c->rnd ^= c->rnd >> 7;
		c->rnd ^= c->rnd << 17;
		sh_snprintf(c->num, sizeof(c->num), "%lu", (c->rnd >> 5) & 32767);
		return c->num;
	}
	if (n == 2 && !memcmp(name, "MS", 2)) {
		sh_snprintf(c->num, sizeof(c->num), "%lu", port_ms());
		return c->num;
	}
	return NULL;
}

const char *sh_getvar(struct sh_ctx *c, const char *name)
{
	return sh_getvarn(c, name, strlen(name));
}

int sh_setvarn(struct sh_ctx *c, const char *name, int n, const char *val, int vlen)
{
	struct sh_var *v = var_find(c, name, n);
	char *nv = sh_strndup(val, vlen);

	if (!nv)
		return -1;
	if (!v) {
		v = sh_malloc(sizeof(*v) + n);
		if (!v) {
			sh_free(nv);
			return -1;
		}
		memcpy(v->name, name, n);
		v->name[n] = 0;
		v->next = c->vars;
		c->vars = v;
	} else {
		sh_free(v->val);
	}
	v->val = nv;
	return 0;
}

int sh_setvar(struct sh_ctx *c, const char *name, const char *val)
{
	return sh_setvarn(c, name, strlen(name), val, strlen(val));
}

int sh_setvar_int(struct sh_ctx *c, const char *name, sh_int v)
{
	char buf[24];

	sh_snprintf(buf, sizeof(buf), "%ld", v);
	return sh_setvar(c, name, buf);
}

int sh_unsetvarn(struct sh_ctx *c, const char *name, int n)
{
	struct sh_var **pv, *v;

	for (pv = &c->vars; (v = *pv); pv = &v->next) {
		if (!strncmp(v->name, name, n) && !v->name[n]) {
			*pv = v->next;
			sh_free(v->val);
			sh_free(v);
			return 0;
		}
	}
	return -1;
}

int sh_unsetvar(struct sh_ctx *c, const char *name)
{
	return sh_unsetvarn(c, name, strlen(name));
}

/* makes <name> local to the current function: its value is restored on return */
int sh_local(struct sh_ctx *c, const char *name, int n)
{
	struct sh_frame *fr = c->frame;
	struct sh_local *l;
	struct sh_var *v;

	if (fr == &c->root)
		return -1;
	for (l = fr->locals; l; l = l->next)
		if (!strncmp(l->name, name, n) && !l->name[n])
			return 0;
	l = sh_malloc(sizeof(*l) + n);
	if (!l)
		return -1;
	memcpy(l->name, name, n);
	l->name[n] = 0;
	v = var_find(c, name, n);
	l->val = v ? sh_strdup(v->val) : NULL;
	l->next = fr->locals;
	fr->locals = l;
	sh_unsetvarn(c, name, n);
	return 0;
}

void frame_restore(struct sh_ctx *c, struct sh_frame *fr)
{
	struct sh_local *l;

	while ((l = fr->locals)) {
		fr->locals = l->next;
		if (l->val)
			sh_setvar(c, l->name, l->val);
		else
			sh_unsetvar(c, l->name);
		sh_free(l->val);
		sh_free(l);
	}
}

struct sh_func *func_find(struct sh_ctx *c, const char *name, int n)
{
	struct sh_func *f;

	for (f = c->funcs; f; f = f->next)
		if (!strncmp(f->name, name, n) && !f->name[n])
			return f;
	return NULL;
}

/* drops a reference; frees functions that were unlinked and are unused */
void func_release(struct sh_ctx *c, struct sh_func *f)
{
	(void)c;
	if (--f->refs <= 0 && f->dead) {
		sh_free(f->body);
		sh_free(f);
	}
}

static void func_unlink(struct sh_ctx *c, struct sh_func *old)
{
	struct sh_func **pf;

	for (pf = &c->funcs; *pf; pf = &(*pf)->next) {
		if (*pf == old) {
			*pf = old->next;
			break;
		}
	}
	old->dead = 1;
	old->refs++;
	func_release(c, old);
}

int func_define(struct sh_ctx *c, const char *name, int n, const char *body, int len)
{
	struct sh_func *f, *old = func_find(c, name, n);

	f = sh_malloc(sizeof(*f) + n);
	if (!f)
		return -1;
	f->body = sh_strndup(body, len);
	if (!f->body) {
		sh_free(f);
		return -1;
	}
	memcpy(f->name, name, n);
	f->name[n] = 0;
	f->len = len;
	f->refs = f->dead = 0;
	if (old)
		func_unlink(c, old);
	f->next = c->funcs;
	c->funcs = f;
	return 0;
}

int func_unset(struct sh_ctx *c, const char *name)
{
	struct sh_func *f = func_find(c, name, strlen(name));

	if (!f)
		return -1;
	func_unlink(c, f);
	return 0;
}

int sh_copy_env(struct sh_ctx *dst, struct sh_ctx *src)
{
	struct sh_var *v;
	struct sh_func *f;

	for (v = src->vars; v; v = v->next)
		if (sh_setvar(dst, v->name, v->val))
			return -1;
	for (f = src->funcs; f; f = f->next)
		if (func_define(dst, f->name, strlen(f->name), f->body, f->len))
			return -1;
	memcpy(dst->cwd, src->cwd, sizeof(dst->cwd));
	return 0;
}

void vars_free(struct sh_ctx *c)
{
	struct sh_var *v;

	while ((v = c->vars)) {
		c->vars = v->next;
		sh_free(v->val);
		sh_free(v);
	}
	while (c->funcs)
		func_unlink(c, c->funcs);
}
