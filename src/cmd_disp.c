/*
 * esh - the "disp" command: drawing with espux's graphics (the same as
 * ebasic's) on the selected output, the display that the port registers
 * (esh_disp_device(); "lcd" on the ODROID-GO), shown after each command
 * unless held, or a PNG picture:
 *
 *   disp                          width and height of the output
 *   disp output                   prints it: "lcd", "png file WxH", "none"
 *   disp output lcd               the display (the default if any)
 *   disp output png file.png [w [h]]   a picture (320x240),
 *   disp output close             written to the file then, back to lcd
 *   disp clear [color]            all (the background color by default)
 *   disp color fg [bg]            the drawing and text colors
 *   disp size n | font 8|16       text: 8x16 (or 8x8) pixels times n (1-8)
 *   disp pset x y [color]
 *   disp line x1 y1 x2 y2 [color]
 *   disp box x1 y1 x2 y2 [color]
 *   disp boxf x1 y1 x2 y2 [color [border]]
 *   disp circle x y r [color]
 *   disp fill x y [color [border]]   paints up to the border color
 *   disp fill x y w h [color]     (four numbers: a filled rectangle)
 *   disp text x y text...         in fg on bg (bg "none": transparent)
 *   disp seg7 [-u n] x y text...  the same in 7-segment characters, 12x21
 *                                 pixels times the size (a clock), the
 *                                 character n (from 0) underlined
 *   disp point x y                the color of a pixel, as 0xRRGGBB
 *   disp save file.png            the current drawing as a picture
 *   disp hold                     this shell's drawings no longer shown...
 *   disp show                     ...until then, all at once: a screen
 *                                 redrawn without a blank frame between
 *
 * A hold ends at "show", and at the latest when the command line ends
 * (back at the prompt, e.g. after ^C) or the shell does. Other shells'
 * drawings are still shown, with what the holding one drew so far.
 *
 * Colors are names or 0xRRGGBB; on a black and white display (an OLED)
 * any but black is white; with 256 colors (8 bits per pixel, when
 * there is memory enough) they get exact entries of the palette, else
 * the nearest of 16. The text is UTF-8 or Latin-1, shown with the CP437
 * glyphs of espux's fonts (accents, degrees, boxes...).
 *
 * The console may also be drawn on the display (the port's "ctty lcd"),
 * in the same pixels, with espux's terminal: esh_disp_con_*().
 */
#include "sh_priv.h"

#if ESH_DISP
#include "espux_gfx.h"
#include "espux_png.h"
#include "espux_vt.h"
#include "espux_cp437.h"
#include "espux_seg7.h"

#define PAINT_SEEDS 2048

struct pic {
	struct ux_fb fb;
	uint8_t *px;
	uint32_t *pal;                  /* 1 << bpp entries, before px in
	                                 * the same block (no static RAM)
	                                 */
	int npal;                       /* entries used (8 bpp) */
	int fg, bg;                     /* indexes; bg -1: none */
};

static const struct esh_display *dev;
static struct pic dpic, opic;           /* the display's, the picture's */
static struct pic *cur;                 /* the output, NULL: the display */
static char oname[ESH_PATH_MAX];
static int scale = 1, fh = 16, lit;
static struct esh_ctx *holder;          /* the shell holding the display */

/* the console on the display */
static struct ux_vt vt;
static int vt_on;
static unsigned vt_u, vt_left, vt_lead; /* UTF-8 sequence being decoded */

void esh_disp_device(const struct esh_display *d)
{
	dev = d;
}

static void lock(int on)
{
	if (dev && dev->lock)
		dev->lock(on);
}

/* what changed on the display sent to it, the hold ended */
static void show(void)
{
	holder = NULL;
	if (dpic.pal)
		ux_fb_flush(&dpic.fb);
}

void esh_disp_release(struct esh_ctx *c)
{
	if (holder != c)
		return;
	lock(1);
	show();
	lock(0);
}

static void to_display(void *arg, int x, int y, int w, int h)
{
	struct pic *p = arg;

	dev->draw(x, y, w, h, p->px, p->fb.w, p->fb.bpp, p->pal);
	/* the backlight comes on at the first drawing */
	if (!lit && dev->light) {
		dev->light(100);
		lit = 1;
	}
}

/* the palette (1 << bpp entries) and the pixels of a picture in one
 * block: NULL without memory
 */
static int pic_alloc(struct pic *p, int w, int h, int bpp)
{
	long pal = (4L << bpp);

	p->pal = esh_malloc(pal + ux_fb_size(w, h, bpp));
	if (!p->pal)
		return -1;
	p->px = (uint8_t *)p->pal + pal;
	return 0;
}

/* a picture of w x h, of 256 colors if possible (maxbpp 8), else 16,
 * or black and white (maxbpp 1), cleared
 */
static int pic_new(struct pic *p, int w, int h, int show, int maxbpp)
{
	int bpp;

	if (maxbpp == 1) {
		if (pic_alloc(p, w, h, 1))
			return -1;
		ux_fb_init(&p->fb, p->px, w, h, 1, p->pal, show ? to_display : NULL, p);
		p->pal[0] = 0x000000;
		p->pal[1] = 0xffffff;
		p->npal = 2;
		p->fg = 1;
		p->bg = 0;
		ux_gfx_boxf(&p->fb, 0, 0, w - 1, h - 1, 0);
		return 0;
	}
	for (bpp = 8; bpp >= 4; bpp -= 4)
		if (!pic_alloc(p, w, h, bpp))
			break;
	if (bpp < 4)
		return -1;
	ux_fb_init(&p->fb, p->px, w, h, bpp, p->pal, show ? to_display : NULL, p);
	ux_fb_palette_default(&p->fb);
	p->npal = 80;
	p->fg = 15;
	p->bg = 0;
	ux_gfx_boxf(&p->fb, 0, 0, w - 1, h - 1, 0);
	return 0;
}

static void pic_free(struct pic *p)
{
	esh_free(p->pal);
	p->pal = NULL;
	p->px = NULL;
}

/* the display's picture, made on first use; NULL if none (said on c
 * when given)
 */
static struct pic *display(struct esh_ctx *c)
{
	if (dpic.px)
		return &dpic;
	if (!dev) {
		if (c)
			esh_eprintf(c, "disp: no display: \"disp output png file.png\" first\n");
		return NULL;
	}
	if (pic_new(&dpic, dev->w, dev->h, 1, dev->bpp == 1 ? 1 : 8)) {
		if (c)
			esh_eprintf(c, "disp: out of memory\n");
		return NULL;
	}
	return &dpic;
}

/* a color name or 0xRRGGBB as an index; -2 if invalid (printed), -1 for
 * "none" when allowed
 */
static int color(struct esh_ctx *c, struct pic *p, const char *s, int none)
{
	static const struct { const char *name; uint32_t rgb; } names[] = {
		{ "black", 0x000000 }, { "white", 0xffffff }, { "red", 0xff0000 },
		{ "green", 0x00ff00 }, { "blue", 0x0000ff }, { "yellow", 0xffff00 },
		{ "cyan", 0x00ffff }, { "magenta", 0xff00ff }, { "gray", 0x808080 },
		{ "grey", 0x808080 }, { "orange", 0xffa500 }, { "darkgray", 0x404040 },
	};
	unsigned i;
	uint32_t rgb;
	esh_int v;
	int k;

	if (none && !strcmp(s, "none"))
		return -1;
	for (i = 0; i < sizeof(names) / sizeof(names[0]) && strcmp(s, names[i].name); i++)
		;
	if (i < sizeof(names) / sizeof(names[0]))
		rgb = names[i].rgb;
	else if (!esh_parse_int(s, &v) && v >= 0 && v <= 0xffffff)
		rgb = v;
	else {
		esh_eprintf(c, "disp: color: a name (red...) or 0xRRGGBB: %s\n", s);
		return -2;
	}
	if (p->fb.bpp == 1)
		return rgb != 0;
	k = p->fb.bpp == 8 ? p->npal : 16;
	for (i = 0; i < (unsigned)k; i++)
		if (p->pal[i] == rgb)
			return i;
	if (p->fb.bpp == 8 && p->npal < 256) {
		p->pal[p->npal] = rgb;
		return p->npal++;
	}
	return ux_fb_rgb(&p->fb, rgb);
}

/* n integer arguments */
static int ints(struct esh_ctx *c, char **argv, int n, int *v)
{
	esh_int x;
	int i;

	for (i = 0; i < n; i++) {
		if (esh_arg_int(c, argv[i], &x))
			return -1;
		v[i] = x;
	}
	return 0;
}

/* optional colors after the numbers: col[0] (default fg), col[1]
 * (default def1, -3: col[0])
 */
static int colors(struct esh_ctx *c, struct pic *p, char **argv, int n, int *col, int def1)
{
	col[0] = p->fg;
	col[1] = def1;
	if (n > 0 && (col[0] = color(c, p, argv[0], 0)) < 0)
		return -1;
	if (n > 1 && (col[1] = color(c, p, argv[1], 0)) < 0)
		return -1;
	if (n <= 1 && def1 == -3)
		col[1] = col[0];
	return 0;
}

/* a plain decimal number (not a color: names, 0xRRGGBB) */
static int decimal(const char *s)
{
	if (!*s)
		return 0;
	for (; *s; s++)
		if (*s < '0' || *s > '9')
			return 0;
	return 1;
}

static int png_out(void *f, const void *buf, int n)
{
	return esh_port_fs_write(f, buf, n) == n ? 0 : -1;
}

/* writes picture p to file name */
static int save(struct esh_ctx *c, struct pic *p, const char *name)
{
	char path[ESH_PATH_MAX];
	void *f;
	ux_err_t e;

	if (!esh_path(c, name, path, sizeof(path)) || !(f = esh_port_fs_open(path, "w"))) {
		esh_eprintf(c, "disp: cannot write %s\n", name);
		return 1;
	}
	e = ux_png_write(png_out, f, p->px, p->fb.w, p->fb.h, p->fb.w, p->fb.bpp, p->pal);
	esh_port_fs_close(f);
	if (e != UX_OK) {
		esh_eprintf(c, "disp: cannot write %s\n", name);
		return 1;
	}
	return 0;
}

/* the picture being drawn written, back to the display */
static int close_png(struct esh_ctx *c)
{
	int r;

	if (cur != &opic)
		return 0;
	r = save(c, &opic, oname);
	pic_free(&opic);
	cur = NULL;
	return r;
}

/* disp output [lcd | png file.png [w [h]] | close] */
static int output(struct esh_ctx *c, int argc, char **argv)
{
	int v[2] = { 320, 240 }, n = argc - 3;

	if (argc == 2) {
		if (cur)
			esh_printf(c, "png %s %dx%d\n", oname, cur->fb.w, cur->fb.h);
		else
			esh_puts(c, dev ? "lcd\n" : "none\n");
		return 0;
	}
	if (!strcmp(argv[2], "close") && argc == 3) {
		if (cur != &opic) {
			esh_eprintf(c, "disp: no picture being drawn\n");
			return 1;
		}
		return close_png(c);
	}
	if (!strcmp(argv[2], "lcd") && argc == 3) {
		if (!dev) {
			esh_eprintf(c, "disp: no display\n");
			return 1;
		}
		return close_png(c);
	}
	if (strcmp(argv[2], "png") || n < 1 || n > 3)
		return esh_usage(c, argv[0]);
	if (ints(c, argv + 4, n - 1, v) || v[0] < 1 || v[1] < 1 || v[0] > 4096 || v[1] > 4096) {
		esh_eprintf(c, "disp: output png file.png [width [height]]\n");
		return 1;
	}
	if (strlen(argv[3]) >= sizeof(oname)) {
		esh_eprintf(c, "disp: name too long\n");
		return 1;
	}
	/* a picture already drawn is written first */
	if (close_png(c))
		return 1;
	if (pic_new(&opic, v[0], v[1], 0, 8)) {
		esh_eprintf(c, "disp: out of memory\n");
		return 1;
	}
	strcpy(oname, argv[3]);
	cur = &opic;
	return 0;
}

/* the commands which draw, on picture p */
static int draw(struct esh_ctx *c, struct pic *p, const char *sub, int argc, char **argv)
{
	int v[4], col[2], i, n = argc - 2;
	int16_t *seeds;
	struct ux_fb *f = &p->fb;

	if (!strcmp(sub, "clear") && n <= 1) {
		col[0] = p->bg < 0 ? 0 : p->bg;
		if (n && (col[0] = color(c, p, argv[2], 0)) < 0)
			return 1;
		ux_gfx_boxf(f, 0, 0, f->w - 1, f->h - 1, col[0]);
	} else if (!strcmp(sub, "pset") && (n == 2 || n == 3)) {
		if (ints(c, argv + 2, 2, v) || colors(c, p, argv + 4, n - 2, col, 0))
			return 1;
		ux_gfx_pset(f, v[0], v[1], col[0]);
	} else if ((!strcmp(sub, "line") || !strcmp(sub, "box")) && (n == 4 || n == 5)) {
		if (ints(c, argv + 2, 4, v) || colors(c, p, argv + 6, n - 4, col, 0))
			return 1;
		if (sub[0] == 'l')
			ux_gfx_line(f, v[0], v[1], v[2], v[3], col[0]);
		else
			ux_gfx_box(f, v[0], v[1], v[2], v[3], col[0]);
	} else if (!strcmp(sub, "boxf") && n >= 4 && n <= 6) {
		if (ints(c, argv + 2, 4, v) || colors(c, p, argv + 6, n - 4, col, -3))
			return 1;
		ux_gfx_boxf(f, v[0], v[1], v[2], v[3], col[0]);
		if (col[1] != col[0])
			ux_gfx_box(f, v[0], v[1], v[2], v[3], col[1]);
	} else if (!strcmp(sub, "circle") && (n == 3 || n == 4)) {
		if (ints(c, argv + 2, 3, v) || colors(c, p, argv + 5, n - 3, col, 0))
			return 1;
		ux_gfx_circle(f, v[0], v[1], v[2], col[0]);
	} else if (!strcmp(sub, "fill") && (n == 4 || n == 5) && decimal(argv[4]) && decimal(argv[5])) {
		/* "fill x y w h [color]": a filled rectangle */
		if (ints(c, argv + 2, 4, v) || colors(c, p, argv + 6, n - 4, col, 0))
			return 1;
		if (v[2] > 0 && v[3] > 0)
			ux_gfx_boxf(f, v[0], v[1], v[0] + v[2] - 1, v[1] + v[3] - 1, col[0]);
	} else if (!strcmp(sub, "fill") && n >= 2 && n <= 4) {
		if (ints(c, argv + 2, 2, v) || colors(c, p, argv + 4, n - 2, col, -3))
			return 1;
		seeds = esh_malloc(PAINT_SEEDS * sizeof(*seeds));
		if (!seeds) {
			esh_eprintf(c, "disp: out of memory\n");
			return 1;
		}
		i = ux_gfx_paint(f, v[0], v[1], col[0], col[1], seeds, PAINT_SEEDS);
		esh_free(seeds);
		if (i != UX_OK) {
			esh_eprintf(c, "disp: fill: shape too complex, partly filled\n");
			return 1;
		}
	} else if (!strcmp(sub, "text") && n >= 3) {
		if (ints(c, argv + 2, 2, v))
			return 1;
		/* the words joined by spaces */
		for (i = 4; i < argc; i++) {
			if (i > 4)
				v[0] = ux_gfx_text(f, v[0], v[1], " ", 1, 1, fh, scale, p->fg, p->bg);
			v[0] = ux_gfx_text(f, v[0], v[1], argv[i], strlen(argv[i]), 1, fh, scale, p->fg, p->bg);
		}
	} else if (!strcmp(sub, "seg7") && n >= 3) {
		esh_int u = -1;
		const char *q;
		int k = 0, a = 2;

		/* -u n: the character n (from 0) underlined, e.g. the digit
		 * being set
		 */
		if (!strcmp(argv[2], "-u")) {
			if (n < 5 || esh_arg_int(c, argv[3], &u))
				return n < 5 ? esh_usage(c, argv[0]) : 1;
			a = 4;
		}
		if (ints(c, argv + a, 2, v))
			return 1;
		/* k: the index of the word's first character in the text */
		for (i = a + 2; i < argc; i++) {
			if (i > a + 2) {
				v[0] = ux_seg7_str(f, v[0], v[1], " ", scale, p->fg, p->bg, u == k ? 0 : -1);
				k++;
			}
			v[0] = ux_seg7_str(f, v[0], v[1], argv[i], scale, p->fg, p->bg,
			                   u >= k ? (int)(u - k) : -1);
			for (q = argv[i]; *q; q++)
				k += (*q & 0xc0) != 0x80;
		}
	} else if (!strcmp(sub, "point") && n == 2) {
		if (ints(c, argv + 2, 2, v))
			return 1;
		if ((v[0] = ux_gfx_get(f, v[0], v[1])) < 0) {
			esh_eprintf(c, "disp: point outside\n");
			return 1;
		}
		esh_printf(c, "0x%06lx\n", (unsigned long)p->pal[v[0]]);
	} else
		return esh_usage(c, argv[0]);
	return 0;
}

static int c_disp(struct esh_ctx *c, int argc, char **argv)
{
	const char *sub = argc > 1 ? argv[1] : "";
	struct pic *p;
	int v[2], r = 0, n = argc - 2;

	lock(1);
	if (argc == 1) {
		if (cur)
			esh_printf(c, "%d %d\n", cur->fb.w, cur->fb.h);
		else if (dev)
			esh_printf(c, "%d %d\n", dev->w, dev->h);
		else
			r = !!esh_eprintf(c, "disp: no output\n");
	} else if (!strcmp(sub, "output")) {
		r = output(c, argc, argv);
	} else if (!strcmp(sub, "hold") && !n) {
		holder = c;
	} else if (!strcmp(sub, "show") && !n) {
		show();
	} else if (!strcmp(sub, "size") && n == 1) {
		if (ints(c, argv + 2, 1, v) || v[0] < 1 || v[0] > 8)
			r = !!esh_eprintf(c, "disp: size 1 to 8\n");
		else
			scale = v[0];
	} else if (!strcmp(sub, "font") && n == 1) {
		if (strcmp(argv[2], "8") && strcmp(argv[2], "16"))
			r = !!esh_eprintf(c, "disp: font 8 or 16\n");
		else
			fh = argv[2][0] == '8' ? 8 : 16;
	} else if (!(p = cur ? cur : display(c))) {
		r = 1;
	} else if (!strcmp(sub, "color") && (n == 1 || n == 2)) {
		v[0] = color(c, p, argv[2], 0);
		v[1] = n == 2 ? color(c, p, argv[3], 1) : p->bg;
		if (v[0] < 0 || v[1] < -1)
			r = 1;
		else
			p->fg = v[0], p->bg = v[1];
	} else if (!strcmp(sub, "save") && n == 1) {
		r = save(c, p, argv[2]);
	} else {
		r = draw(c, p, sub, argc, argv);
		if (p == &dpic && holder != c)
			ux_fb_flush(&p->fb);
	}
	lock(0);
	return r;
}

/* ---- the console on the display ---- */

int esh_disp_con_open(int font_h)
{
	int r = -1;

	lock(1);
	if (display(NULL)) {
		ux_vt_init(&vt, &dpic.fb, font_h);
		ux_vt_write(&vt, "\033[2J", 4);
		vt_on = 1;
		vt_left = 0;
		r = 0;
	}
	lock(0);
	return r;
}

void esh_disp_con_close(void)
{
	vt_on = 0;
}

/* UTF-8 (or Latin-1 where it is not) to CP437, the control characters
 * and escape sequences kept as they are
 */
int esh_disp_con_write(const void *buf, int len)
{
	const unsigned char *s = buf;
	unsigned char out[64];
	int i, n = 0, b;

	if (!vt_on)
		return -1;
	lock(1);
	for (i = 0; i < len; i++) {
		b = s[i];
		if (vt_left && (b & 0xc0) == 0x80) {
			vt_u = vt_u << 6 | (b & 0x3f);
			if (--vt_left)
				continue;
			out[n++] = ux_cp437_find(vt_u);
		} else {
			/* a broken sequence: its first byte was Latin-1 */
			if (vt_left && n < (int)sizeof(out) - 1)
				out[n++] = ux_cp437_find(vt_lead);
			vt_left = 0;
			if (b >= 0xc2 && b <= 0xf4) {
				vt_lead = b;
				vt_left = b >= 0xf0 ? 3 : b >= 0xe0 ? 2 : 1;
				vt_u = b & (0x3f >> vt_left);
				continue;
			}
			out[n++] = b < 0x80 ? b : ux_cp437_find(b);
		}
		if (n == sizeof(out)) {
			ux_vt_write(&vt, out, n);
			n = 0;
		}
	}
	if (n)
		ux_vt_write(&vt, out, n);
	lock(0);
	return len;
}

void esh_disp_con_cursor(int on)
{
	if (!vt_on || vt.hidden)
		return;
	lock(1);
	ux_vt_cursor(&vt, on);
	lock(0);
}

int esh_disp_con_reply(void)
{
	return vt_on ? ux_vt_reply(&vt) : -1;
}

int esh_disp_con_cols(void)
{
	return vt_on ? vt.cols : -1;
}

ESH_CMD_TABLE(esh_disp_cmds,
	{ "disp", c_disp, "disp [sub-command] - drawing on the display or in a PNG file:\n"
	  "  disp                          width and height of the output\n"
	  "  disp output                   prints it: lcd, png file WxH, none\n"
	  "  disp output lcd               the display (the default if any)\n"
	  "  disp output png file [w [h]]  a picture (320x240)...\n"
	  "  disp output close             ...written to the file then\n"
	  "  disp clear [color]            all, in the background color by default\n"
	  "  disp color fg [bg]            drawing and text colors (bg none: clear)\n"
	  "  disp size n                   text size times n (1-8)\n"
	  "  disp font 8|16                text in 8x8 or 8x16 pixels\n"
	  "  disp pset x y [color]         a pixel\n"
	  "  disp line x1 y1 x2 y2 [color]\n"
	  "  disp box x1 y1 x2 y2 [color]\n"
	  "  disp boxf x1 y1 x2 y2 [color [border]]   filled\n"
	  "  disp circle x y r [color]\n"
	  "  disp fill x y [color [border]]   paints up to the border color\n"
	  "  disp fill x y w h [color]     a filled rectangle\n"
	  "  disp text x y text...         in fg on bg\n"
	  "  disp seg7 [-u n] x y text...  7-segment digits, character n underlined\n"
	  "  disp point x y                the color of a pixel, as 0xRRGGBB\n"
	  "  disp save file.png            the drawing as a picture\n"
	  "  disp hold                     drawings not shown...\n"
	  "  disp show                     ...until then, all at once (no blank frame)\n"
	  "Colors: names or 0xRRGGBB." },
);

#endif
