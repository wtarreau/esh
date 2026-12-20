/* SPDX-License-Identifier: MIT */
/*
 * esh - push buttons followed in the background: the pins of
 * CONFIG_ESH_BUTTONS ("12,13") and those of "button add", wired to the
 * ground with the internal pull-up, are polled every 10 ms by a FreeRTOS
 * timer through espux's debouncer, so that scripts miss no press while
 * they do something else. A press counts once the button stayed down
 * 20 ms (a rattle after a release does not), a release once it stayed
 * up 50 ms; an interrupt makes a bounce between two polls count as down
 * (ux_pin_latch()). The timer runs only from such an edge until every
 * button is released and settled, so that a board waiting sleeps, and
 * an event wakes the shells waiting for one:
 *
 *   button                         the buttons followed, held or not
 *   button add n[,n...] | del n    follows / forgets pins
 *   button n                       0, 1 (short press) or 2 (long press)
 *                                  since last asked, then forgotten
 *   button wait n[,n...] [ms]      the next event: $PIN, $EVENT (short,
 *                                  long, repeat); status 1 after ms
 *
 * A short press is reported at its release, a long one once held for
 * 1 s, then "repeat" every 200 ms while held. The first button of
 * CONFIG_ESH_BUTTONS held at startup skips "profile" and "autorun"
 * (esh_buttons_held()).
 */
#include <string.h>
#include <stdlib.h>
#include "esp_attr.h"
#include "espux_rtos.h"
#include "espux_proc.h"
#include "espux_sys.h"
#include "espux_hw.h"
#include "espux_debounce.h"
#include "esh.h"
#include "esh_priv.h"
#include "sh_port.h"

#ifndef CONFIG_ESH_BUTTONS
#define CONFIG_ESH_BUTTONS ""
#endif

#define BTN_MAX   4             /* buttons followed */
#define BTN_QUEUE 8             /* events kept for "button wait" */
#define BTN_POLL  10            /* ms */

enum { EV_NONE, EV_SHORT, EV_LONG, EV_REPEAT };
static const char *const ev_names[] = { "none", "short", "long", "repeat" };

static struct btn {
	int pin;                /* -1: free */
	uint8_t last;           /* EV_SHORT or EV_LONG for "button n" */
	struct ux_deb deb;
} btns[BTN_MAX];

static struct { int8_t pin; uint8_t ev; } queue[BTN_QUEUE];
static int qhead, qlen;

static SemaphoreHandle_t lock;  /* btns, queue and waiters */
static TimerHandle_t timer;
static volatile int edge;       /* an edge since the poll started */
static long waiters[BTN_MAX];   /* processes in "button wait", 0: none */

/* a latched edge: the polls start again (from the interrupt) */
static void IRAM_ATTR btn_edge(void *arg)
{
	BaseType_t woken = pdFALSE;

	(void)arg;
	edge = 1;
	if (timer)
		xTimerStartFromISR(timer, &woken);
#if UX_ESP8266
	if (woken)
		portYIELD_FROM_ISR();
#else
	portYIELD_FROM_ISR(woken);
#endif
}

/* the timer: never blocks, a poll is skipped while a shell holds the lock */
static void poll(TimerHandle_t t)
{
	unsigned long now = ux_ms();
	int i, e, ev, idle = 1, events = 0;

	(void)t;
	if (xSemaphoreTake(lock, 0) != pdTRUE)
		return;
	edge = 0;
	for (i = 0; i < BTN_MAX; i++) {
		if (btns[i].pin < 0)
			continue;
		/* a tap between two polls counts as down at this one */
		e = ux_deb_poll(&btns[i].deb,
				ux_pin_latched(btns[i].pin) ? 0 : ux_pin_read(btns[i].pin), now);
		ev = e == UX_DEB_RELEASE ? EV_SHORT : e == UX_DEB_LONG ? EV_LONG :
		     e == UX_DEB_REPEAT ? EV_REPEAT : EV_NONE;
		if (!ux_deb_idle(&btns[i].deb) || e != UX_DEB_NONE)
			idle = 0;
		if (ev == EV_NONE)
			continue;
		events = 1;
		if (ev != EV_REPEAT)
			btns[i].last = ev;
		/* the oldest is dropped when full */
		if (qlen == BTN_QUEUE) {
			qhead = (qhead + 1) % BTN_QUEUE;
			qlen--;
		}
		queue[(qhead + qlen) % BTN_QUEUE].pin = btns[i].pin;
		queue[(qhead + qlen) % BTN_QUEUE].ev = ev;
		qlen++;
	}
	/* all settled: no poll until an edge, which may have come meanwhile */
	if (idle) {
		xTimerStop(timer, 0);
		if (edge)
			xTimerStart(timer, 0);
	}
	for (i = 0; events && i < BTN_MAX; i++)
		if (waiters[i])
			ux_proc_wake(waiters[i]);
	xSemaphoreGive(lock);
}

static struct btn *find(int pin)
{
	int i;

	for (i = 0; i < BTN_MAX; i++)
		if (btns[i].pin == pin)
			return &btns[i];
	return NULL;
}

/* follows pin (lock held): 0, -1 if full or not a usable pin */
static int add(int pin)
{
	struct btn *b;

	if (find(pin))
		return 0;
	if (!ux_pin_ok(pin) || !(b = find(-1)))
		return -1;
	ux_pin_mode(pin, UX_IN);
	ux_pin_mode(pin, UX_UP);
	/* without a latch (no interrupt there), polled only */
	ux_pin_latch(pin, UX_FALL);
	ux_deb_init(&b->deb, 0);
	b->last = EV_NONE;
	b->pin = pin;
	/* polled from the first button on */
	xTimerStart(timer, 0);
	return 0;
}

static int btn_pin(struct esh_ctx *c, const char *s, int *pin)
{
	esh_int v;

	if (esh_arg_int(c, s, &v))
		return -1;
	*pin = v;
	return 0;
}

/* the pins of a list "12,13" into pins[], their number or -1 */
static int pin_list(struct esh_ctx *c, const char *s, int *pins)
{
	char l[64], *tok, *save;
	int n = 0;

	esh_snprintf(l, sizeof(l), "%s", s);
	for (tok = strtok_r(l, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
		if (n == BTN_MAX) {
			esh_eprintf(c, "button: %d at most\n", BTN_MAX);
			return -1;
		}
		if (btn_pin(c, tok, &pins[n]))
			return -1;
		n++;
	}
	return n;
}

static int b_list(struct esh_ctx *c, int argc, char **argv)
{
	int i, n = 0;

	(void)argv;
	if (argc != 1)
		return esh_usage(c, "button");
	for (i = 0; i < BTN_MAX; i++) {
		if (btns[i].pin < 0)
			continue;
		esh_printf(c, "%d %s\n", btns[i].pin, btns[i].deb.down ? "held" : "up");
		n++;
	}
	return !n;
}

static int b_add(struct esh_ctx *c, int argc, char **argv)
{
	int pins[BTN_MAX], n, i, r = 0;

	if (argc != 2 || (n = pin_list(c, argv[1], pins)) <= 0)
		return argc != 2 ? esh_usage(c, "button") : 1;
	xSemaphoreTake(lock, portMAX_DELAY);
	for (i = 0; i < n; i++) {
		if (add(pins[i])) {
			esh_eprintf(c, "button: cannot follow pin %d\n", pins[i]);
			r = 1;
		}
	}
	xSemaphoreGive(lock);
	return r;
}

static int b_del(struct esh_ctx *c, int argc, char **argv)
{
	struct btn *b;
	int pin, i;

	if (argc != 2)
		return esh_usage(c, "button");
	xSemaphoreTake(lock, portMAX_DELAY);
	if (!strcmp(argv[1], "all")) {
		for (i = 0; i < BTN_MAX; i++) {
			if (btns[i].pin >= 0)
				ux_pin_unlatch(btns[i].pin);
			btns[i].pin = -1;
		}
		qlen = 0;
	} else if (!btn_pin(c, argv[1], &pin) && (b = find(pin))) {
		ux_pin_unlatch(pin);
		b->pin = -1;
	} else {
		xSemaphoreGive(lock);
		esh_eprintf(c, "button: %s is not followed\n", argv[1]);
		return 1;
	}
	xSemaphoreGive(lock);
	return 0;
}

static int b_wait(struct esh_ctx *c, int argc, char **argv)
{
	int pins[BTN_MAX], n, i, k, w, r, pin = -1, ev = EV_NONE;
	unsigned long t0 = ux_ms();
	long left;
	esh_int ms = -1;

	if (argc < 2 || argc > 3)
		return esh_usage(c, "button");
	if ((n = pin_list(c, argv[1], pins)) <= 0 || (argc == 3 && esh_arg_int(c, argv[2], &ms)))
		return 1;
	xSemaphoreTake(lock, portMAX_DELAY);
	for (i = 0; i < n; i++)
		if (!find(pins[i])) {
			xSemaphoreGive(lock);
			esh_eprintf(c, "button: %d is not followed (\"button add %d\")\n", pins[i], pins[i]);
			return 1;
		}
	/* woken by the events: up to BTN_MAX waiters at once, more wait
	 * for their time or a signal
	 */
	for (w = 0; w < BTN_MAX && waiters[w]; w++)
		;
	if (w < BTN_MAX)
		waiters[w] = ux_proc_self();
	xSemaphoreGive(lock);
	for (;;) {
		xSemaphoreTake(lock, portMAX_DELAY);
		/* the oldest event of these pins, taken out of the queue */
		for (k = 0; k < qlen && ev == EV_NONE; k++) {
			int q = (qhead + k) % BTN_QUEUE, j;

			for (i = 0; i < n && queue[q].pin != pins[i]; i++)
				;
			if (i == n)
				continue;
			pin = queue[q].pin;
			ev = queue[q].ev;
			for (j = k; j < qlen - 1; j++)
				queue[(qhead + j) % BTN_QUEUE] = queue[(qhead + j + 1) % BTN_QUEUE];
			qlen--;
		}
		xSemaphoreGive(lock);
		if (ev != EV_NONE) {
			r = 0;
			break;
		}
		if (esh_break(c)) {
			r = 130;
			break;
		}
		left = ms < 0 ? 60000 : ms - (long)(ux_ms() - t0);
		if (left <= 0) {
			r = 1;
			break;
		}
		/* an event, a key or a signal ends the wait */
		esh_wait(c, left);
	}
	if (w < BTN_MAX) {
		xSemaphoreTake(lock, portMAX_DELAY);
		waiters[w] = 0;
		xSemaphoreGive(lock);
	}
	if (!r) {
		esh_setvar_int(c, "PIN", pin);
		esh_setvar(c, "EVENT", ev_names[ev]);
	}
	return r;
}

/* button n: the last press since asked */
static int b_get(struct esh_ctx *c, int pin)
{
	struct btn *b;
	int ev;

	xSemaphoreTake(lock, portMAX_DELAY);
	b = find(pin);
	ev = b ? b->last : -1;
	if (b)
		b->last = EV_NONE;
	xSemaphoreGive(lock);
	if (ev < 0) {
		esh_eprintf(c, "button: %d is not followed (\"button add %d\")\n", pin, pin);
		return 2;
	}
	esh_printf(c, "%d\n", ev);
	return ev == EV_NONE;
}

static const struct esh_subcmd btn_sub[] = {
	{ "add",  b_add,  "add n[,n...] - follows buttons from these pins to the ground" },
	{ "del",  b_del,  "del n|all - forgets them" },
	{ "wait", b_wait, "wait n[,n...] [ms] - the next event: $PIN, $EVENT (short, long, repeat); "
	                  "status 1 after ms" },
};

static int c_button(struct esh_ctx *c, int argc, char **argv)
{
	int pin;

	if (argc == 1)
		return b_list(c, argc, argv);
	if (argc == 2 && argv[1][0] >= '0' && argv[1][0] <= '9')
		return btn_pin(c, argv[1], &pin) ? 1 : b_get(c, pin);
	return esh_subcmd(c, argc, argv);
}

ESH_CMD_TABLE(esh_btn_cmds,
	{ "button", c_button, "button [n | add n[,n...] | del n | wait n[,n...] [ms]] - push buttons "
	                      "(n: 0 none, 1 short press, 2 long)", ESH_SUB(btn_sub) },
);

static int first_pin = -1;     /* of CONFIG_ESH_BUTTONS */

int esh_buttons_held(void)
{
	return first_pin >= 0 && ux_pin_read(first_pin) == 0;
}

/* at esh_init(): the lock and timer of "button", no pin yet */
void esh_buttons_setup(void)
{
	TickType_t period = pdMS_TO_TICKS(BTN_POLL);
	int i;

	for (i = 0; i < BTN_MAX; i++)
		btns[i].pin = -1;
	lock = xSemaphoreCreateMutex();
	timer = xTimerCreate("esh-btn", period ? period : 1, pdTRUE, NULL, poll);
	ux_pin_latch_notify(btn_edge, NULL);
}

/* pins: those followed from now on ("12,13"), NULL or "" for none */
void esh_buttons_follow(const char *pins)
{
	const char *p = pins ? pins : "";

	if (!lock || !timer)
		return;
	while (*p) {
		int pin = atoi(p);

		if (*p >= '0' && *p <= '9' && !add(pin) && first_pin < 0)
			first_pin = pin;
		while (*p && *p != ',')
			p++;
		if (*p == ',')
			p++;
	}
}

#if CONFIG_ESH_DEBUG_SLEEP
/* the polls running, keeping the chip awake ("power get -v") */
int esh_buttons_polling(void)
{
	return timer && xTimerIsTimerActive(timer);
}
#endif
