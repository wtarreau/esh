/*
 * esh - variables, local frames and functions.
 */
#include "sh_priv.h"

static struct esh_var *var_find(struct esh_ctx *c, const char *name, int n)
{
	struct esh_var *v;

	for (v = c->vars; v; v = v->next)
		if (!strncmp(v->name, name, n) && !v->name[n])
			return v;
	return NULL;
}

const char *esh_getvarn(struct esh_ctx *c, const char *name, int n)
{
	struct esh_var *v = var_find(c, name, n);

	if (v)
		return v->val;
	if (n == 6 && !memcmp(name, "RANDOM", 6)) {
		c->rnd ^= c->rnd << 13;
		c->rnd ^= c->rnd >> 7;
		c->rnd ^= c->rnd << 17;
		esh_snprintf(c->num, sizeof(c->num), "%lu", (c->rnd >> 5) & 32767);
		return c->num;
	}
	if (n == 2 && !memcmp(name, "MS", 2)) {
		esh_snprintf(c->num, sizeof(c->num), "%lu", esh_port_ms());
		return c->num;
	}
	return NULL;
}

const char *esh_getvar(struct esh_ctx *c, const char *name)
{
	return esh_getvarn(c, name, strlen(name));
}

int esh_setvarn(struct esh_ctx *c, const char *name, int n, const char *val, int vlen)
{
	struct esh_var *v = var_find(c, name, n);
	char *nv = esh_strndup(val, vlen);

	if (!nv)
		return -1;
	if (!v) {
		v = esh_malloc(sizeof(*v) + n);
		if (!v) {
			esh_free(nv);
			return -1;
		}
		memcpy(v->name, name, n);
		v->name[n] = 0;
		v->next = c->vars;
		c->vars = v;
	} else {
		esh_free(v->val);
	}
	v->val = nv;
	return 0;
}

int esh_setvar(struct esh_ctx *c, const char *name, const char *val)
{
	return esh_setvarn(c, name, strlen(name), val, strlen(val));
}

int esh_setvar_int(struct esh_ctx *c, const char *name, esh_int v)
{
	char buf[24];

	esh_snprintf(buf, sizeof(buf), "%ld", v);
	return esh_setvar(c, name, buf);
}

int esh_unsetvarn(struct esh_ctx *c, const char *name, int n)
{
	struct esh_var **pv, *v;

	for (pv = &c->vars; (v = *pv); pv = &v->next) {
		if (!strncmp(v->name, name, n) && !v->name[n]) {
			*pv = v->next;
			esh_free(v->val);
			esh_free(v);
			return 0;
		}
	}
	return -1;
}

int esh_unsetvar(struct esh_ctx *c, const char *name)
{
	return esh_unsetvarn(c, name, strlen(name));
}

/* makes <name> local to the current function: its value is restored on return */
int esh_local(struct esh_ctx *c, const char *name, int n)
{
	struct esh_frame *fr = c->frame;
	struct esh_local *l;
	struct esh_var *v;

	if (fr == &c->root)
		return -1;
	for (l = fr->locals; l; l = l->next)
		if (!strncmp(l->name, name, n) && !l->name[n])
			return 0;
	l = esh_malloc(sizeof(*l) + n);
	if (!l)
		return -1;
	memcpy(l->name, name, n);
	l->name[n] = 0;
	v = var_find(c, name, n);
	l->val = v ? esh_strdup(v->val) : NULL;
	l->next = fr->locals;
	fr->locals = l;
	esh_unsetvarn(c, name, n);
	return 0;
}

void esh_frame_restore(struct esh_ctx *c, struct esh_frame *fr)
{
	struct esh_local *l;

	while ((l = fr->locals)) {
		fr->locals = l->next;
		if (l->val)
			esh_setvar(c, l->name, l->val);
		else
			esh_unsetvar(c, l->name);
		esh_free(l->val);
		esh_free(l);
	}
}

struct esh_func *esh_func_find(struct esh_ctx *c, const char *name, int n)
{
	struct esh_func *f;

	for (f = c->funcs; f; f = f->next)
		if (!strncmp(f->name, name, n) && !f->name[n])
			return f;
	return NULL;
}

/* drops a reference; frees functions that were unlinked and are unused */
void esh_func_release(struct esh_ctx *c, struct esh_func *f)
{
	(void)c;
	if (--f->refs <= 0 && f->dead) {
		esh_free(f->body);
		esh_free(f);
	}
}

static void func_unlink(struct esh_ctx *c, struct esh_func *old)
{
	struct esh_func **pf;

	for (pf = &c->funcs; *pf; pf = &(*pf)->next) {
		if (*pf == old) {
			*pf = old->next;
			break;
		}
	}
	old->dead = 1;
	old->refs++;
	esh_func_release(c, old);
}

int esh_func_define(struct esh_ctx *c, const char *name, int n, const char *body, int len)
{
	struct esh_func *f, *old = esh_func_find(c, name, n);

	f = esh_malloc(sizeof(*f) + n);
	if (!f)
		return -1;
	f->body = esh_strndup(body, len);
	if (!f->body) {
		esh_free(f);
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

int esh_func_unset(struct esh_ctx *c, const char *name)
{
	struct esh_func *f = esh_func_find(c, name, strlen(name));

	if (!f)
		return -1;
	func_unlink(c, f);
	return 0;
}

int esh_copy_env(struct esh_ctx *dst, struct esh_ctx *src)
{
	struct esh_var *v;
	struct esh_func *f;

	for (v = src->vars; v; v = v->next)
		if (esh_setvar(dst, v->name, v->val))
			return -1;
	for (f = src->funcs; f; f = f->next)
		if (esh_func_define(dst, f->name, strlen(f->name), f->body, f->len))
			return -1;
	memcpy(dst->cwd, src->cwd, sizeof(dst->cwd));
	return 0;
}

void esh_vars_free(struct esh_ctx *c)
{
	struct esh_var *v;

	while ((v = c->vars)) {
		c->vars = v->next;
		esh_free(v->val);
		esh_free(v);
	}
	while (c->funcs)
		func_unlink(c, c->funcs);
}
