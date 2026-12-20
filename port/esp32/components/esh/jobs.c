/*
 * esh - commands run later or periodically, in the background:
 *
 *   at HH:MM[:SS] | +N[s|m|h] command...    once
 *   every N[s|m|h] | HH:MM[:SS] command...  every N, or every day
 *   jobs                                    lists them
 *   cancel id... | all                      removes them, stopping it if
 *                                           running
 *
 * One task runs the commands due, one after the other, in a shell of its
 * own: they share its variables and start in "/", read no input, and
 * write on the console (when the board has one). A command is a line of
 * shell, given as one argument or several joined by spaces; quoting it
 * delays its expansions until it runs:
 *
 *   every 60 'echo "$(date +%T) $(adc read 34)" >> log'
 *
 * Intervals follow the uptime, times of the day the clock in the $TZ of
 * the shell which created the job, which the command also gets. Jobs are lost at restart: "autorun"
 * is the place to create them again.
 */
#include <string.h>
#include <stdlib.h>
#include "espux_rtos.h"
#include "espux_sys.h"
#include "espux_proc.h"
#include "esh.h"
#include "esh_priv.h"
#include "sh_port.h"

#define MAX_JOBS  16

struct job {
	int id;                         /* 0: free slot */
	int daily;                      /* at a time of the day, else interval */
	int once;                       /* "at" */
	unsigned long period;           /* interval in ms */
	unsigned long due_ms;           /* intervals: next run on esh_port_ms() */
	long long due;                  /* times of the day: next run */
	char when[12];                  /* as given */
	char *tz;                       /* of the creator, NULL if unset */
	char *cmd;
};

static struct job jobs[MAX_JOBS];
static SemaphoreHandle_t jlock;
static TaskHandle_t jtask;
static int next_id = 1;
static volatile int running = -1;       /* id of the job running */
static volatile int stop;               /* ^C for the job running */

/* ---- the stream of the jobs' shell: no input, the console's output ---- */

static int job_getch(struct esh_stream *s, int timeout_ms)
{
	if (stop) {
		stop = 0;
		return 3;
	}
	return timeout_ms ? ESH_EOF : ESH_TIMEOUT;
}

/* their shells wait for a signal ("kill", "cancel": the task's
 * notification), nothing else coming
 */
static int proc_wait(struct esh_stream *s, int timeout_ms)
{
	(void)s;
	ux_proc_wait(timeout_ms);
	return 0;
}

static int job_write(struct esh_stream *s, const void *buf, int len)
{
	struct esh_stream *con = esh_boot_console();

	return con ? con->write(con, buf, len) : len;
}

static struct esh_stream job_stream = {
	job_getch, job_write, NULL, ESH_STREAM_TTY | ESH_STREAM_CRLF, NULL, NULL, proc_wait
};

/* the same for the other shells in the background (esh_port_bg_shell()),
 * without the jobs' ^C
 */
static int bg_getch(struct esh_stream *s, int timeout_ms)
{
	(void)s;
	return timeout_ms ? ESH_EOF : ESH_TIMEOUT;
}

static struct esh_stream bg_stream = {
	bg_getch, job_write, NULL, ESH_STREAM_TTY | ESH_STREAM_CRLF, NULL, NULL, proc_wait
};

struct esh_ctx *esh_port_bg_shell(struct esh_stream *s)
{
	struct esh_ctx *c = esh_new_shell(s ? s : &bg_stream);

	if (c)
		esh_set_name(c, "background");
	return c;
}

/* ---- scheduling ---- */

/* the next time of the day "when" after now, in zone tz */
static long long next_daily(const struct job *j, long long now)
{
	long long t;

	if (esh_time_parse(j->tz, j->when, now, &t))
		return now + 86400;
	/* tomorrow's day, so that summer time changes are counted */
	if (t <= now && esh_time_parse(j->tz, j->when, now + 86400, &t))
		return now + 86400;
	return t;
}

static int due(const struct job *j, unsigned long ms, long long now)
{
	if (j->daily)
		return now >= j->due;
	return (long)(ms - j->due_ms) >= 0;
}

static void free_job(struct job *j)
{
	free(j->cmd);
	free(j->tz);
	memset(j, 0, sizeof(*j));
}

static void jobs_task(void *arg)
{
	struct esh_ctx *c = NULL;
	char *cmd, *tz;
	TickType_t wait;
	unsigned long ms;
	long long now;
	int i, id;

	for (;;) {
		if (!c && (c = esh_new_shell(&job_stream)))
			esh_set_name(c, "jobs");
		if (!c) {
			ux_sleep_ms(1000);
			continue;
		}
		/* the first job due, copied: it may be cancelled meanwhile */
		cmd = tz = NULL;
		xSemaphoreTake(jlock, portMAX_DELAY);
		ms = esh_port_ms();
		now = esh_port_time();
		for (i = 0; i < MAX_JOBS; i++) {
			struct job *j = &jobs[i];

			if (!j->id || !due(j, ms, now))
				continue;
			cmd = strdup(j->cmd);
			tz = j->tz ? strdup(j->tz) : NULL;
			id = j->id;
			if (j->once)
				free_job(j);
			else if (j->daily)
				j->due = next_daily(j, now + 1);
			else {
				j->due_ms += j->period;
				/* runs missed (a long job...) are not caught up */
				if ((long)(ms - j->due_ms) >= 0)
					j->due_ms = ms + j->period;
			}
			break;
		}
		if (cmd) {
			running = id;
			stop = 0;
			xSemaphoreGive(jlock);
			/* the time zone of the shell which created the job */
			if (tz)
				esh_setvar(c, "TZ", tz);
			else
				esh_unsetvar(c, "TZ");
			esh_run(c, cmd, strlen(cmd));
			free(cmd);
			free(tz);
			running = -1;
			stop = 0;
			if (esh_exited(c)) {
				esh_destroy(c);
				c = NULL;
			}
			continue;
		}
		/* until the next job is due, or for good when none is: new
		 * ones wake it up. Times of the day are looked at every
		 * minute at least, the clock may be set meanwhile.
		 */
		wait = portMAX_DELAY;
		for (i = 0; i < MAX_JOBS; i++) {
			const struct job *j = &jobs[i];
			long long d;

			if (!j->id)
				continue;
			d = j->daily ? (j->due - now) * 1000 : (long)(j->due_ms - ms);
			if (j->daily && d > 60000)
				d = 60000;
			if (d < 0)
				d = 0;
			if (wait == portMAX_DELAY || pdMS_TO_TICKS(d) < wait)
				wait = pdMS_TO_TICKS(d) ? pdMS_TO_TICKS(d) : 1;
		}
		xSemaphoreGive(jlock);
		ulTaskNotifyTake(pdTRUE, wait);
	}
}

static int jobs_init(struct esh_ctx *c)
{
	if (jtask)
		return 0;
	if (!jlock)
		jlock = xSemaphoreCreateMutex();
	if (!jlock || xTaskCreate(jobs_task, "esh-jobs", UX_STACK(esh_stack()), NULL, 1, &jtask) != pdPASS) {
		jtask = NULL;
		esh_eprintf(c, "jobs: out of memory\n");
		return -1;
	}
	return 0;
}

/* "30", "30s", "5m", "2h": milliseconds, 0 if invalid */
static unsigned long interval(const char *s)
{
	unsigned long v = 0;
	const char *p = s;

	for (; *p >= '0' && *p <= '9' && v < 10000000; p++)
		v = v * 10 + *p - '0';
	if (p == s || v == 0 || v >= 10000000)
		return 0;
	if (!*p || !strcmp(p, "s"))
		return v * 1000;
	if (!strcmp(p, "m") && v < 100000)
		return v * 60000;
	if (!strcmp(p, "h") && v < 1000)
		return v * 3600000;
	return 0;
}

static int is_time(const char *s)
{
	return s[0] >= '0' && s[0] <= '9' && strchr(s, ':');
}

/* at when command..., every when command... */
static int c_at(struct esh_ctx *c, int argc, char **argv)
{
	int every = argv[0][0] == 'e', i, len = 0, slot;
	const char *when, *tz = esh_getvar(c, "TZ");
	struct job j = { 0 };
	long long now = esh_port_time();
	char *cmd;

	if (argc < 3)
		return esh_usage(c, argv[0]);
	when = argv[1];
	if (strlen(when) >= sizeof(j.when))
		goto bad;
	strcpy(j.when, when);
	j.once = !every;
	if (is_time(when)) {
		long long t;

		if (!ux_clock_valid(now)) {
			esh_eprintf(c, "%s: the clock is not set (see ntp and date -s)\n", argv[0]);
			return 1;
		}
		if (esh_time_parse(tz, when, now, &t) || strchr(when, '-'))
			goto bad;
		j.daily = 1;
	}
	if (tz && *tz && !(j.tz = strdup(tz)))
		return 1;
	if (j.daily) {
		j.due = next_daily(&j, now);
	} else {
		if (!every && *when == '+')
			when++;
		else if (!every)
			goto bad;
		j.period = interval(when);
		if (!j.period)
			goto bad;
		j.due_ms = esh_port_ms() + j.period;
	}
	for (i = 2; i < argc; i++)
		len += strlen(argv[i]) + 1;
	cmd = j.cmd = malloc(len);
	if (!cmd) {
		free(j.tz);
		return 1;
	}
	for (i = 2, *cmd = 0; i < argc; i++) {
		strcat(cmd, argv[i]);
		if (i + 1 < argc)
			strcat(cmd, " ");
	}
	if (jobs_init(c)) {
		free_job(&j);
		return 1;
	}
	xSemaphoreTake(jlock, portMAX_DELAY);
	for (slot = 0; slot < MAX_JOBS && jobs[slot].id; slot++)
		;
	if (slot < MAX_JOBS) {
		j.id = next_id++;
		jobs[slot] = j;
	}
	xSemaphoreGive(jlock);
	if (slot == MAX_JOBS) {
		esh_eprintf(c, "%s: %d jobs at most\n", argv[0], MAX_JOBS);
		free_job(&j);
		return 1;
	}
	esh_setvar_int(c, "JOB", j.id);
	xTaskNotifyGive(jtask);
	return 0;
bad:
	free(j.tz);
	esh_eprintf(c, every ? "every: N[s|m|h] or HH:MM[:SS] expected: %s\n" :
	                      "at: HH:MM[:SS] or +N[s|m|h] expected: %s\n", argv[1]);
	return 2;
}

static int c_jobs(struct esh_ctx *c, int argc, char **argv)
{
	char next[24];
	unsigned long ms = esh_port_ms();
	int i;

	if (!jlock)
		return 0;
	xSemaphoreTake(jlock, portMAX_DELAY);
	for (i = 0; i < MAX_JOBS; i++) {
		struct job *j = &jobs[i];

		if (!j->id)
			continue;
		if (j->daily)
			esh_time_format(j->tz, j->due, "%a %H:%M:%S", next, sizeof(next));
		else
			esh_snprintf(next, sizeof(next), "in %lus", (j->due_ms - ms + 999) / 1000);
		esh_printf(c, "%3d  %-5s %-9s next %-12s %s%s\n", j->id, j->once ? "at" : "every", j->when,
		          next, j->cmd, j->id == running ? "  (running)" : "");
	}
	xSemaphoreGive(jlock);
	return 0;
}

static int c_cancel(struct esh_ctx *c, int argc, char **argv)
{
	int i, k, all, found, r = 0;
	esh_int id = 0;

	if (argc < 2)
		return esh_usage(c, argv[0]);
	if (!jlock)
		goto none;
	for (i = 1; i < argc; i++) {
		all = !strcmp(argv[i], "all");
		if (!all && esh_arg_int(c, argv[i], &id))
			return 2;
		xSemaphoreTake(jlock, portMAX_DELAY);
		/* the job running ("at" ones are already out of the list) */
		found = running > 0 && (all || running == id);
		if (found) {
			stop = 1;
			/* its shell may be waiting */
			xTaskNotifyGive(jtask);
		}
		for (k = 0; k < MAX_JOBS; k++) {
			if (!jobs[k].id || (!all && jobs[k].id != id))
				continue;
			free_job(&jobs[k]);
			found = 1;
		}
		xSemaphoreGive(jlock);
		if (!all && !found) {
			esh_eprintf(c, "cancel: no job %s\n", argv[i]);
			r = 1;
		}
	}
	return r;
none:
	if (strcmp(argv[1], "all"))
		esh_eprintf(c, "cancel: no job %s\n", argv[1]);
	return strcmp(argv[1], "all") ? 1 : 0;
}

ESH_CMD_TABLE(esh_job_cmds,
	{ "at",     c_at,     "at HH:MM[:SS] | +N[s|m|h] command... - runs it once, in the background" },
	{ "every",  c_at,     "every N[s|m|h] | HH:MM[:SS] command... - runs it periodically, or every day" },
	{ "jobs",   c_jobs,   "jobs - lists the commands of at and every" },
	{ "cancel", c_cancel, "cancel id... | all - removes jobs, stopping the one running" },
);
