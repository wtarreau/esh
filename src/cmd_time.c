/*
 * esh - the wall clock: "date". The calendar and the POSIX TZ rules are
 * computed here rather than by the libc (which nolibc lacks), so that the
 * ports only give the seconds since 1970 in UTC, and that each context
 * has its own $TZ, e.g. TZ=CET-1CEST,M3.5.0,M10.5.0/3 for central Europe.
 * Without $TZ, the time is UTC.
 */
#include "sh_priv.h"

#if ESH_CLOCK

struct tm_ {
	int year, mon, mday;            /* 1970.., 1..12, 1..31 */
	int hour, min, sec;
	int wday, yday;                 /* 0 = Sunday, 0..365 */
	long off;                       /* seconds east of UTC */
	const char *zone;               /* abbreviation, zlen chars */
	int zlen;
};

/* days since 1970-01-01 of a date (proleptic Gregorian calendar) */
static long days_from_civil(long y, int m, int d)
{
	long era, yoe, doy, doe;

	y -= m <= 2;
	era = (y >= 0 ? y : y - 399) / 400;
	yoe = y - era * 400;
	doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

static void civil_from_days(long z, int *y, int *m, int *d)
{
	long era, doe, yoe, doy, mp;

	z += 719468;
	era = (z >= 0 ? z : z - 146096) / 146097;
	doe = z - era * 146097;
	yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	mp = (5 * doy + 2) / 153;
	*d = doy - (153 * mp + 2) / 5 + 1;
	*m = mp < 10 ? mp + 3 : mp - 9;
	*y = yoe + era * 400 + (*m <= 2);
}

static int leap(int y)
{
	return (y % 4 == 0 && y % 100) || y % 400 == 0;
}

static int mdays(int y, int m)
{
	static const char n[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

	return m == 2 && leap(y) ? 29 : n[m - 1];
}

static void split(long long t, struct tm_ *tm)
{
	long days = (long)(t >= 0 ? t / 86400 : (t - 86399) / 86400);
	long s = (long)(t - (long long)days * 86400);

	civil_from_days(days, &tm->year, &tm->mon, &tm->mday);
	tm->hour = s / 3600;
	tm->min = s / 60 % 60;
	tm->sec = s % 60;
	tm->wday = (int)((days % 7 + 11) % 7);  /* 1970-01-01 was a Thursday */
	tm->yday = days - days_from_civil(tm->year, 1, 1);
}

/* ---- POSIX TZ: std offset [dst [offset] [,start[/time],end[/time]]] ---- */

struct rule {
	char kind;                      /* 'M', 'J' (1..365, no Feb 29) or 'D' (0..365) */
	int m, w, d;                    /* Mm.w.d, or d for J and D */
	long time;                      /* local seconds after midnight */
};

struct tz {
	const char *std, *dst;          /* abbreviations */
	int stdlen, dstlen;
	long stdoff, dstoff;            /* seconds east of UTC */
	struct rule start, end;
};

static const char *tz_name(const char *p, const char **name, int *len)
{
	const char *s = p;

	if (*p == '<') {
		for (s = ++p; *p && *p != '>'; p++)
			;
		if (*p != '>')
			return NULL;
		*name = s;
		*len = p - s;
		return p + 1;
	}
	while ((*p | 0x20) >= 'a' && (*p | 0x20) <= 'z')
		p++;
	if (p - s < 3)
		return NULL;
	*name = s;
	*len = p - s;
	return p;
}

static const char *tz_num(const char *p, long *v)
{
	if (*p < '0' || *p > '9')
		return NULL;
	for (*v = 0; *p >= '0' && *p <= '9'; p++)
		*v = *v * 10 + *p - '0';
	return p;
}

/* [+-]hh[:mm[:ss]] in seconds */
static const char *tz_hms(const char *p, long *v)
{
	long h, m = 0, s = 0;
	int neg = *p == '-';

	if (*p == '-' || *p == '+')
		p++;
	if (!(p = tz_num(p, &h)))
		return NULL;
	if (*p == ':' && !(p = tz_num(p + 1, &m)))
		return NULL;
	if (p && *p == ':' && !(p = tz_num(p + 1, &s)))
		return NULL;
	*v = h * 3600 + m * 60 + s;
	if (neg)
		*v = -*v;
	return p;
}

static const char *tz_rule(const char *p, struct rule *r)
{
	long v;

	r->time = 7200;
	if (*p == 'M') {
		r->kind = 'M';
		if (!(p = tz_num(p + 1, &v)) || v < 1 || v > 12 || *p != '.')
			return NULL;
		r->m = v;
		if (!(p = tz_num(p + 1, &v)) || v < 1 || v > 5 || *p != '.')
			return NULL;
		r->w = v;
		if (!(p = tz_num(p + 1, &v)) || v > 6)
			return NULL;
		r->d = v;
	} else {
		r->kind = *p == 'J' ? 'J' : 'D';
		if (*p == 'J')
			p++;
		if (!(p = tz_num(p, &v)) || v > 365 || (r->kind == 'J' && !v))
			return NULL;
		r->d = v;
	}
	if (*p == '/' && !(p = tz_hms(p + 1, &r->time)))
		return NULL;
	return p;
}

/* 0 if s is a valid TZ */
static int tz_parse(const char *s, struct tz *z)
{
	const char *p = s;
	long v;

	memset(z, 0, sizeof(*z));
	if (!(p = tz_name(p, &z->std, &z->stdlen)) || !(p = tz_hms(p, &v)))
		return -1;
	z->stdoff = -v;
	if (!*p)
		return 0;
	if (!(p = tz_name(p, &z->dst, &z->dstlen)))
		return -1;
	z->dstoff = z->stdoff + 3600;
	if (*p && *p != ',') {
		if (!(p = tz_hms(p, &v)))
			return -1;
		z->dstoff = -v;
	}
	if (!*p) {
		/* the US rules, as the libcs do */
		p = ",M3.2.0,M11.1.0";
	}
	if (*p != ',' || !(p = tz_rule(p + 1, &z->start)) ||
	    *p != ',' || !(p = tz_rule(p + 1, &z->end)) || *p)
		return -1;
	return 0;
}

/* the local midnight of the rule's day in year y, in days since 1970 */
static long rule_day(int y, const struct rule *r)
{
	long first;
	int d;

	if (r->kind == 'J')
		return days_from_civil(y, 1, 1) + r->d - 1 + (leap(y) && r->d >= 60);
	if (r->kind == 'D')
		return days_from_civil(y, 1, 1) + r->d;
	first = days_from_civil(y, r->m, 1);
	d = 1 + (r->d - (int)((first % 7 + 11) % 7) + 7) % 7 + (r->w - 1) * 7;
	while (d > mdays(y, r->m))
		d -= 7;
	return first + d - 1;
}

static int tz_isdst(const struct tz *z, long long t)
{
	long long start, end;
	struct tm_ tm;

	if (!z->dst)
		return 0;
	split(t + z->stdoff, &tm);
	/* the start is in standard time, the end in summer time */
	start = (long long)rule_day(tm.year, &z->start) * 86400 + z->start.time - z->stdoff;
	end = (long long)rule_day(tm.year, &z->end) * 86400 + z->end.time - z->dstoff;
	if (start < end)
		return t >= start && t < end;
	return !(t >= end && t < start);        /* southern hemisphere */
}

/* the zone of TZ string s, UTC if NULL, empty or invalid */
static void tz_from(const char *s, struct tz *z)
{
	if (!s || !*s || tz_parse(s, z)) {
		memset(z, 0, sizeof(*z));
		z->std = "UTC";
		z->stdlen = 3;
	}
}

/* $TZ of the context */
static void get_tz(struct esh_ctx *c, struct tz *z, int utc)
{
	tz_from(utc ? NULL : esh_getvar(c, "TZ"), z);
}

static void local(const struct tz *z, long long t, struct tm_ *tm)
{
	int dst = tz_isdst(z, t);

	tm->off = dst ? z->dstoff : z->stdoff;
	split(t + tm->off, tm);
	tm->zone = dst ? z->dst : z->std;
	tm->zlen = dst ? z->dstlen : z->stdlen;
}

/* UTC time of a local time; in a skipped hour, as in standard time */
static long long mklocal(const struct tz *z, int y, int mo, int d, int h, int mi, int s)
{
	long long l = (long long)days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s;

	/* in the hour repeated in autumn, the first one (summer time) */
	if (z->dst && tz_isdst(z, l - z->dstoff))
		return l - z->dstoff;
	return l - z->stdoff;
}

/* ---- formatting, a subset of strftime() ---- */

static const char wdays[] = "SunMonTueWedThuFriSat";
static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";

static int fmt_time(char *buf, int size, const char *f, const struct tm_ *tm, long long t)
{
	int n = 0, w;
	long off;

	for (; *f && n < size - 1; f++) {
		char *o = buf + n;
		int left = size - n;

		if (*f != '%' || !f[1]) {
			buf[n++] = *f;
			continue;
		}
		switch (*++f) {
		case 'Y': w = esh_snprintf(o, left, "%d", tm->year); break;
		case 'y': w = esh_snprintf(o, left, "%02d", tm->year % 100); break;
		case 'm': w = esh_snprintf(o, left, "%02d", tm->mon); break;
		case 'd': w = esh_snprintf(o, left, "%02d", tm->mday); break;
		case 'e': w = esh_snprintf(o, left, "%2d", tm->mday); break;
		case 'H': w = esh_snprintf(o, left, "%02d", tm->hour); break;
		case 'I': w = esh_snprintf(o, left, "%02d", (tm->hour + 11) % 12 + 1); break;
		case 'M': w = esh_snprintf(o, left, "%02d", tm->min); break;
		case 'S': w = esh_snprintf(o, left, "%02d", tm->sec); break;
		case 'p': w = esh_snprintf(o, left, "%s", tm->hour < 12 ? "AM" : "PM"); break;
		case 'j': w = esh_snprintf(o, left, "%03d", tm->yday + 1); break;
		case 'u': w = esh_snprintf(o, left, "%d", tm->wday ? tm->wday : 7); break;
		case 'w': w = esh_snprintf(o, left, "%d", tm->wday); break;
		case 'a': w = esh_snprintf(o, left, "%.3s", wdays + tm->wday * 3); break;
		case 'b': w = esh_snprintf(o, left, "%.3s", months + (tm->mon - 1) * 3); break;
		case 'Z': w = esh_snprintf(o, left, "%.*s", tm->zlen, tm->zone); break;
		case 'z':
			off = tm->off < 0 ? -tm->off : tm->off;
			w = esh_snprintf(o, left, "%c%02ld%02ld", tm->off < 0 ? '-' : '+', off / 3600, off / 60 % 60);
			break;
		case 's': w = esh_snprintf(o, left, "%ld", (long)t); break;
		case 'F': w = esh_snprintf(o, left, "%d-%02d-%02d", tm->year, tm->mon, tm->mday); break;
		case 'T': w = esh_snprintf(o, left, "%02d:%02d:%02d", tm->hour, tm->min, tm->sec); break;
		case 'R': w = esh_snprintf(o, left, "%02d:%02d", tm->hour, tm->min); break;
		case 'n': w = esh_snprintf(o, left, "\n"); break;
		case 't': w = esh_snprintf(o, left, "\t"); break;
		case '%': w = esh_snprintf(o, left, "%%"); break;
		default:  w = esh_snprintf(o, left, "%%%c", *f); break;
		}
		n += w < left ? w : left - 1;
	}
	buf[n] = 0;
	return n;
}

/* ---- parsing: @seconds, YYYY-MM-DD [HH:MM[:SS]], HH:MM[:SS] ---- */

static const char *num(const char *p, int digits_max, int *v)
{
	int n = 0;

	for (*v = 0; *p >= '0' && *p <= '9' && n < digits_max; p++, n++)
		*v = *v * 10 + *p - '0';
	return n ? p : NULL;
}

static const char *hms(const char *p, int *h, int *m, int *s)
{
	*s = 0;
	if (!(p = num(p, 2, h)) || *p != ':' || !(p = num(p + 1, 2, m)))
		return NULL;
	if (*p == ':' && !(p = num(p + 1, 2, s)))
		return NULL;
	return *h < 24 && *m < 60 && *s < 60 ? p : NULL;
}

/* 0 and *t if s is a time, now being the time to take the day from */
static int parse_time(const struct tz *z, const char *s, long long now, long long *t)
{
	int y, mo, d, h = 0, mi = 0, sec = 0;
	struct tm_ tm;
	const char *p;
	esh_int v;

	if (*s == '@') {
		if (esh_parse_int(s + 1, &v))
			return -1;
		*t = v;
		return 0;
	}
	if ((p = hms(s, &h, &mi, &sec)) && !*p) {
		local(z, now, &tm);
		*t = mklocal(z, tm.year, tm.mon, tm.mday, h, mi, sec);
		return 0;
	}
	h = mi = sec = 0;
	if (!(p = num(s, 4, &y)) || *p != '-' || !(p = num(p + 1, 2, &mo)) ||
	    *p != '-' || !(p = num(p + 1, 2, &d)))
		return -1;
	if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > mdays(y, mo))
		return -1;
	if ((*p == ' ' || *p == 'T') && !(p = hms(p + 1, &h, &mi, &sec)))
		return -1;
	if (*p)
		return -1;
	*t = mklocal(z, y, mo, d, h, mi, sec);
	return 0;
}

/* for the ports (e.g. a scheduler): the time given as "date -d" takes it
 * in zone tz, "HH:MM" being on the day of ref; 0 if valid
 */
int esh_time_parse(const char *tz, const char *spec, long long ref, long long *t)
{
	struct tz z;

	tz_from(tz, &z);
	return parse_time(&z, spec, ref, t);
}

/* t as formatted by "date +fmt" in zone tz */
void esh_time_format(const char *tz, long long t, const char *fmt, char *buf, int size)
{
	struct tm_ tm;
	struct tz z;

	tz_from(tz, &z);
	local(&z, t, &tm);
	fmt_time(buf, size, fmt, &tm, t);
}

/* date [-u] [-d time | -s time] [+format] */
static int c_date(struct esh_ctx *c, int argc, char **argv)
{
	const char *fmt = "%a %b %e %H:%M:%S %Z %Y", *when = NULL;
	int i, utc = 0, set = 0, vars = 0, shown = 1;
	long long now = esh_port_time(), t = now;
	struct tm_ tm;
	struct tz z;
	char buf[128];

	for (i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
		if (!strcmp(argv[i], "-u"))
			utc = 1;
		else if (!strcmp(argv[i], "-v"))
			vars = 1;
		else if ((!strcmp(argv[i], "-d") || !strcmp(argv[i], "-s")) && i + 1 < argc && !when) {
			set = argv[i][1] == 's';
			when = argv[++i];
		} else
			return esh_usage(c, argv[0]);
	}
	if (vars)
		shown = 0;
	if (i < argc && argv[i][0] == '+') {
		fmt = argv[i++] + 1;
		shown = 1;
	}
	if (i < argc)
		return esh_usage(c, argv[0]);
	get_tz(c, &z, utc);
	if (when && parse_time(&z, when, now, &t)) {
		esh_eprintf(c, "date: invalid time: %s (YYYY-MM-DD [HH:MM[:SS]], HH:MM[:SS] or @seconds)\n", when);
		return 2;
	}
	if (set && esh_port_settime(t)) {
		esh_eprintf(c, "date: cannot set the clock\n");
		return 1;
	}
	local(&z, t, &tm);
	/* -v: the fields as numbers (no leading 0, which $((..)) would read
	 * as octal), without running "date +.." in "$(..)" for each
	 */
	if (vars) {
		esh_setvar_int(c, "YEAR", tm.year);
		esh_setvar_int(c, "MONTH", tm.mon);
		esh_setvar_int(c, "DAY", tm.mday);
		esh_setvar_int(c, "HOUR", tm.hour);
		esh_setvar_int(c, "MIN", tm.min);
		esh_setvar_int(c, "SEC", tm.sec);
		esh_setvar_int(c, "WDAY", tm.wday);
		esh_setvar_int(c, "YDAY", tm.yday + 1);
		esh_setvar_int(c, "EPOCH", t);
		esh_setvar_int(c, "TZOFF", tm.off);
	}
	if (shown) {
		fmt_time(buf, sizeof(buf), fmt, &tm, t);
		esh_printf(c, "%s\n", buf);
	}
	return 0;
}

ESH_CMD_TABLE(esh_time_cmds,
	{ "date", c_date, "date [-u] [-v] [-d time | -s time] [+format] - shows, converts or sets the time "
	                "(-v: $YEAR $MONTH $DAY $HOUR $MIN $SEC $WDAY $YDAY $EPOCH $TZOFF)" },
);

#endif
