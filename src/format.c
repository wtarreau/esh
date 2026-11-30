/*
 * esh - printf-like formatting.
 *
 * Small libcs often come with a reduced printf (no flags, precision or '*'),
 * or with a heavy one. This one supports what the shell and its printf
 * builtin need:
 *
 *   %[-+ 0#][width|*][.prec|.*][h|hh|l|ll|z|j]{d,i,u,x,X,o,c,s,p,%}
 */
#include "sh_priv.h"

struct fmt_out {
	char *buf;
	int size, len;
};

static void fmt_putc(struct fmt_out *o, char ch)
{
	if (o->len < o->size - 1)
		o->buf[o->len] = ch;
	o->len++;
}

static void fmt_pad(struct fmt_out *o, char ch, int n)
{
	while (n-- > 0)
		fmt_putc(o, ch);
}

int esh_vsnprintf(char *buf, int size, const char *fmt, va_list ap)
{
	struct fmt_out o = { buf, size, 0 };
	unsigned long long u;
	const char *s, *pfx;
	char tmp[24], conv;
	int left, zero, plus, space, alt, width, prec, lmod, neg, nd, n, i, base;

	for (; *fmt; fmt++) {
		if (*fmt != '%') {
			fmt_putc(&o, *fmt);
			continue;
		}
		left = zero = plus = space = alt = 0;
		for (fmt++; ; fmt++) {
			if (*fmt == '-') left = 1;
			else if (*fmt == '0') zero = 1;
			else if (*fmt == '+') plus = 1;
			else if (*fmt == ' ') space = 1;
			else if (*fmt == '#') alt = 1;
			else break;
		}
		width = 0;
		if (*fmt == '*') {
			width = va_arg(ap, int);
			if (width < 0) {
				left = 1;
				width = -width;
			}
			fmt++;
		} else
			for (; *fmt >= '0' && *fmt <= '9'; fmt++)
				width = width * 10 + *fmt - '0';
		prec = -1;
		if (*fmt == '.') {
			fmt++;
			prec = 0;
			if (*fmt == '*') {
				prec = va_arg(ap, int);
				fmt++;
			} else
				for (; *fmt >= '0' && *fmt <= '9'; fmt++)
					prec = prec * 10 + *fmt - '0';
		}
		lmod = 0;
		for (;; fmt++) {
			if (*fmt == 'l')
				lmod++;
			else if (*fmt == 'z')
				lmod = sizeof(size_t) > sizeof(long) ? 2 : 1;
			else if (*fmt == 'j')
				lmod = 2;
			else if (*fmt != 'h')
				break;
		}
		conv = *fmt;
		if (!conv)
			break;
		switch (conv) {
		case '%':
			fmt_putc(&o, '%');
			continue;
		case 'c':
			tmp[0] = (char)va_arg(ap, int);
			s = tmp;
			n = 1;
			goto string;
		case 's':
			s = va_arg(ap, const char *);
			if (!s)
				s = "(null)";
			for (n = 0; s[n] && (prec < 0 || n < prec); n++)
				;
		string:
			if (!left)
				fmt_pad(&o, ' ', width - n);
			for (i = 0; i < n; i++)
				fmt_putc(&o, s[i]);
			if (left)
				fmt_pad(&o, ' ', width - n);
			continue;
		}

		/* numbers */
		neg = 0;
		base = 10;
		if (conv == 'd' || conv == 'i') {
			long long v = lmod > 1 ? va_arg(ap, long long) :
			              lmod ? va_arg(ap, long) : va_arg(ap, int);
			neg = v < 0;
			u = neg ? -(unsigned long long)v : (unsigned long long)v;
		} else if (conv == 'p') {
			u = (unsigned long)va_arg(ap, void *);
			base = 16;
			alt = 1;
		} else if (conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o') {
			u = lmod > 1 ? va_arg(ap, unsigned long long) :
			    lmod ? va_arg(ap, unsigned long) : va_arg(ap, unsigned int);
			base = conv == 'o' ? 8 : conv == 'u' ? 10 : 16;
		} else {
			/* unknown conversion: print it verbatim */
			fmt_putc(&o, '%');
			fmt_putc(&o, conv);
			continue;
		}
		nd = 0;
		while (u || (!nd && prec != 0)) {
			tmp[nd++] = "0123456789abcdef0123456789ABCDEF"[(u % base) + (conv == 'X' ? 16 : 0)];
			u /= base;
		}
		pfx = neg ? "-" : conv != 'd' && conv != 'i' ? "" : plus ? "+" : space ? " " : "";
		if (alt && base == 16 && nd && !(nd == 1 && tmp[0] == '0'))
			pfx = conv == 'X' ? "0X" : "0x";
		if (alt && base == 8 && prec <= nd && (!nd || tmp[nd - 1] != '0'))
			tmp[nd++] = '0';
		n = (prec > nd ? prec : nd) + strlen(pfx);
		if (prec >= 0)
			zero = 0;
		if (!left && !zero)
			fmt_pad(&o, ' ', width - n);
		while (*pfx)
			fmt_putc(&o, *pfx++);
		if (!left && zero)
			fmt_pad(&o, '0', width - n);
		fmt_pad(&o, '0', prec - nd);
		while (nd)
			fmt_putc(&o, tmp[--nd]);
		if (left)
			fmt_pad(&o, ' ', width - n);
	}
	if (size > 0)
		buf[o.len < size ? o.len : size - 1] = 0;
	return o.len;
}

int esh_snprintf(char *buf, int size, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = esh_vsnprintf(buf, size, fmt, ap);
	va_end(ap);
	return n;
}
