/*
 * r800keys (with Tizen-style bezel-to-swipe on Watch Face & Tiles Carousel):
 *
 * 1. Top button (gpio_keys KEY_BACK) on the watch face turns the screen off.
 * 2. Bottom button (s2mpw02-power-keys, grabbed):
 *      short press:  HOME (KEY_HOMEPAGE), or WAKEUP if screen off/ambient
 *      double press: ASSIST intent
 *      hold 0.6 s:   POWER long press (power menu)
 * 3. Rotating bezel (tizen_detent REL_WHEEL, grabbed):
 *      - In ambient / screen off: wakes screen (consumes wake click)
 *      - On Watch Face (MODE_WATCH_FACE) or Tiles Carousel (MODE_CAROUSEL)
 *        with no other app in front: injects a smooth horizontal touchscreen
 *        swipe on virtual device "r800-swipe" (CW -> Right-to-Left / next tile,
 *        CCW -> Left-to-Right / previous tile), just like Tizen!
 *      - Everywhere else (Notifications MODE_STREAM, Quick Settings, App List,
 *        or any app): forwards REL_WHEEL unmodified to virtual rotary encoder
 *        "r800-rotary" for normal Wear OS vertical scrolling.
 *
 *   r800keys <top button eventN> [other input eventN ...]
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <signal.h>

#define DOUBLE_MS     350   /* bottom button double press */
#define HOLD_MS       600   /* bottom button held this long = power menu */
#define POWER_HOLD_MS 800   /* POWER down this long: Android long press */
#define SWIPE_COOL_MS 220   /* debounce/settle cooldown between bezel swipes */
/*
 * Fast spins (Tizen-style): bezel clicks are queued instead of dropped during
 * the cooldown, and drained one tile per click. While a backlog remains the
 * swipe is shorter and the gap smaller, so a big turn runs through tiles.
 */
#define SWIPE_FAST_COOL_MS 90
#define SWIPE_RUSH_COOL_MS 60   /* backlog of 4+ clicks: drain faster */
#define DRAIN_COOL(q) (((q) >= 4 || (q) <= -4) ? SWIPE_RUSH_COOL_MS : SWIPE_FAST_COOL_MS)
#define BEZEL_QUEUE_MAX    8
#define SCREEN_W      360
#define SCREEN_H      360

#define DECON_STATE "/sys/devices/platform/148b0000.decon_f/decon_power_state"

/*
 * Palm cover = screen off (Tizen's "cover the screen to turn it off").
 * sec_touchscreen (Samsung touch IC) reports ABS code 0x3e = 1 when its palm
 * detection fires and 0 when the palm lifts (recorded 2026-12-03: three palm
 * covers all set it, a finger tap never does). Disable with an empty file
 * NO_PALM_FLAG.
 */
#define ABS_MT_PALM_SEC 0x3e
#define PALM_COOL_MS    1500
#define NO_PALM_FLAG    "/oem/r800dev/android/NO_PALM"

static void klog(const char *msg)
{
	int k = open("/dev/kmsg", O_WRONLY);
	if (k >= 0) {
		(void)write(k, msg, strlen(msg));
		close(k);
	}
}

static void launch_gemini(void)
{
	pid_t p = fork();
	if (p == 0) {
		setsid();
		if (fork() == 0) {
			execl("/system/bin/am", "am", "start", "-a", "android.intent.action.ASSIST",
			      "-p", "com.google.android.wearable.assistant", "-f", "0x10000000",
			      (char *)0);
			_exit(127);
		}
		_exit(0);
	}
	if (p > 0)
		waitpid(p, 0, 0);
}

static int screen_on(void)
{
	char b[16] = "";
	int fd = open(DECON_STATE, O_RDONLY), n;
	if (fd < 0)
		return 0;
	n = read(fd, b, sizeof(b) - 1);
	close(fd);
	return n > 0 && (!strncmp(b, "ON", 2) || !strncmp(b, "HBM", 3));
}

static int in_ambient(void)
{
	char b[16] = "";
	int fd = open(DECON_STATE, O_RDONLY), n;
	if (fd < 0)
		return 0;
	n = read(fd, b, sizeof(b) - 1);
	close(fd);
	return n > 0 && !strncmp(b, "LP", 2);
}

/*
 * Fast (~200 ms) foreground UI check via `dumpsys activity top`:
 *   The last "  ACTIVITY " section is the foreground resumed activity.
 *   When it is SysUiActivity, ModuleBus prints "uiMode = MODE_*":
 *     MODE_WATCH_FACE -> face=1, carousel=1
 *     MODE_CAROUSEL   -> face=0, carousel=1
 *     MODE_STREAM / MODE_QUICK_SETTINGS / MODE_LAUNCHER / etc. -> face=0, carousel=0
 */
static void query_ui_state(int *out_face, int *out_carousel, int *out_rot)
{
	char line[512];
	int is_sysui = 0;
	int mode_face = 0;
	int mode_carousel = 0;
	int rot = *out_rot;
	/*
	 * Each dumpsys gets a hard time limit (SIGKILL, so the pipe closes):
	 * with the cached-apps freezer on, `dumpsys activity top` can wait
	 * forever on a frozen app's activity dump, and r800keys then stops
	 * handling the bezel and buttons (2026-12-03).
	 */
	FILE *p = popen("exec /system/bin/nice -n 10 /system/bin/sh -c '"
			"/system/bin/timeout -s 9 2 /system/bin/dumpsys window displays; "
			"/system/bin/timeout -s 9 3 /system/bin/dumpsys activity top' 2>/dev/null", "r");
	if (!p) {
		*out_face = 0;
		*out_carousel = 0;
		return;
	}
	while (fgets(line, sizeof(line), p)) {
		char *rm = strstr(line, "mRotation=");
		if (rm) {
			int r = atoi(rm + 10);
			if (r >= 0 && r <= 3)
				rot = r;
		}
		if (strstr(line, "  ACTIVITY ")) {
			is_sysui = (strstr(line, "SysUiActivity") != NULL);
			mode_face = 0;
			mode_carousel = 0;
		} else if (is_sysui) {
			char *m = strstr(line, "uiMode = ");
			if (m) {
				if (strstr(m, "MODE_WATCH_FACE") && !strstr(m, "MODE_WATCH_FACE_PICKER")) {
					mode_face = 1;
					mode_carousel = 1;
				} else if (strstr(m, "MODE_CAROUSEL")) {
					mode_face = 0;
					mode_carousel = 1;
				} else {
					mode_face = 0;
					mode_carousel = 0;
				}
			}
		}
	}
	pclose(p);
	*out_face = is_sysui && mode_face;
	*out_carousel = is_sysui && mode_carousel;
	*out_rot = rot;
}

/*
 * Asynchronous version of query_ui_state(): the dumpsys pair runs in a child
 * and its output is parsed as it arrives through the main poll loop, so the
 * bezel never waits 0.5-1.5 s on it (a touch made the next bezel click run the
 * blocking query and every queued tile swipe stalled behind it, 2026-12-03).
 * Until the result is in, the last known face/carousel/rot is used.
 */
struct uiq {
	pid_t pid;
	int fd;
	char buf[768];
	int len;
	int is_sysui, mode_face, mode_carousel, rot;
	unsigned touch_seq;	/* touches seen when started */
};

static int uiq_start(struct uiq *q, int cur_rot, unsigned touch_seq)
{
	int pp[2];
	if (q->pid > 0)
		return 0;	/* already running */
	if (pipe(pp) < 0)
		return -1;
	q->pid = fork();
	if (q->pid < 0) {
		close(pp[0]);
		close(pp[1]);
		q->pid = 0;
		return -1;
	}
	if (q->pid == 0) {
		dup2(pp[1], 1);
		close(pp[0]);
		close(pp[1]);
		execl("/system/bin/sh", "sh", "-c",
		      "exec /system/bin/nice -n 10 /system/bin/sh -c '"
		      "/system/bin/timeout -s 9 2 /system/bin/dumpsys window displays; "
		      "/system/bin/timeout -s 9 3 /system/bin/dumpsys activity top' 2>/dev/null",
		      (char *)0);
		_exit(127);
	}
	close(pp[1]);
	fcntl(pp[0], F_SETFL, O_NONBLOCK);
	q->fd = pp[0];
	q->len = 0;
	q->is_sysui = q->mode_face = q->mode_carousel = 0;
	q->rot = cur_rot;
	q->touch_seq = touch_seq;
	return 1;
}

static void uiq_line(struct uiq *q, const char *line)
{
	const char *rm = strstr(line, "mRotation=");
	if (rm) {
		int r = atoi(rm + 10);
		if (r >= 0 && r <= 3)
			q->rot = r;
	}
	if (strstr(line, "  ACTIVITY ")) {
		q->is_sysui = (strstr(line, "SysUiActivity") != NULL);
		q->mode_face = 0;
		q->mode_carousel = 0;
	} else if (q->is_sysui) {
		const char *m = strstr(line, "uiMode = ");
		if (m) {
			if (strstr(m, "MODE_WATCH_FACE") && !strstr(m, "MODE_WATCH_FACE_PICKER")) {
				q->mode_face = 1;
				q->mode_carousel = 1;
			} else if (strstr(m, "MODE_CAROUSEL")) {
				q->mode_face = 0;
				q->mode_carousel = 1;
			} else {
				q->mode_face = 0;
				q->mode_carousel = 0;
			}
		}
	}
}

/* Read what is available. Returns 1 when the query finished (result in q). */
static int uiq_feed(struct uiq *q)
{
	for (;;) {
		int r = read(q->fd, q->buf + q->len, sizeof(q->buf) - 1 - q->len);
		if (r > 0) {
			char *s, *nl;
			q->len += r;
			q->buf[q->len] = 0;
			s = q->buf;
			while ((nl = strchr(s, '\n'))) {
				*nl = 0;
				uiq_line(q, s);
				s = nl + 1;
			}
			q->len -= (int)(s - q->buf);
			memmove(q->buf, s, q->len);
			if (q->len >= (int)sizeof(q->buf) - 1)
				q->len = 0;	/* overlong line: drop it */
			continue;
		}
		if (r < 0 && (errno == EAGAIN || errno == EINTR))
			return 0;
		/* EOF or error: done */
		close(q->fd);
		q->fd = -1;
		waitpid(q->pid, 0, 0);
		q->pid = 0;
		return 1;
	}
}

/*
 * Fast (<2 ms) check: is a non-Wear app currently at oom_score_adj 0 (top)?
 */
static int other_app_in_front(void)
{
	static const char *wear[] = { "com.google.android.wearable.sysui",
		"com.google.android.wearable.app", "com.google.android.wearable.watchface", 0 };
	DIR *d = opendir("/proc");
	struct dirent *e;
	int found = 0;
	while (d && !found && (e = readdir(d))) {
		char p[64], b[128];
		int fd, n, i, ours = 0;
		if (e->d_name[0] < '1' || e->d_name[0] > '9')
			continue;
		snprintf(p, sizeof(p), "/proc/%s/oom_score_adj", e->d_name);
		fd = open(p, O_RDONLY);
		if (fd < 0)
			continue;
		n = read(fd, b, sizeof(b) - 1);
		close(fd);
		if (n <= 0 || b[0] != '0' || (b[1] != '\n' && b[1] != 0))
			continue;
		snprintf(p, sizeof(p), "/proc/%s/cmdline", e->d_name);
		fd = open(p, O_RDONLY);
		if (fd < 0)
			continue;
		n = read(fd, b, sizeof(b) - 1);
		close(fd);
		if (n <= 0)
			continue;
		b[n] = 0;
		if (!strchr(b, '.') || strchr(b, '/') || strchr(b, ' '))
			continue;
		for (i = 0; wear[i]; i++)
			if (!strncmp(b, wear[i], strlen(wear[i])))
				ours = 1;
		if (!ours)
			found = 1;
	}
	if (d)
		closedir(d);
	return found;
}

static void emit(int fd, int type, int code, int value)
{
	struct input_event ev;
	memset(&ev, 0, sizeof(ev));
	ev.type = type;
	ev.code = code;
	ev.value = value;
	if (write(fd, &ev, sizeof(ev)) != sizeof(ev))
		perror("uinput write");
}

static int make_uinput_keys(void)
{
	struct uinput_user_dev u;
	int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
	if (fd < 0) {
		perror("/dev/uinput keys");
		return -1;
	}
	ioctl(fd, UI_SET_EVBIT, EV_KEY);
	ioctl(fd, UI_SET_KEYBIT, KEY_SLEEP);
	ioctl(fd, UI_SET_KEYBIT, KEY_WAKEUP);
	ioctl(fd, UI_SET_KEYBIT, KEY_HOMEPAGE);
	ioctl(fd, UI_SET_KEYBIT, KEY_POWER);
	memset(&u, 0, sizeof(u));
	snprintf(u.name, UINPUT_MAX_NAME_SIZE, "r800-keys");
	u.id.bustype = BUS_VIRTUAL;
	u.id.vendor = 0x0800;
	u.id.product = 0x0001;
	if (write(fd, &u, sizeof(u)) != sizeof(u) || ioctl(fd, UI_DEV_CREATE)) {
		perror("uinput keys create");
		close(fd);
		return -1;
	}
	return fd;
}

static int make_uinput_rotary(void)
{
	struct uinput_user_dev u;
	int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
	if (fd < 0) {
		perror("/dev/uinput rotary");
		return -1;
	}
	ioctl(fd, UI_SET_EVBIT, EV_REL);
	ioctl(fd, UI_SET_RELBIT, REL_WHEEL);
	memset(&u, 0, sizeof(u));
	snprintf(u.name, UINPUT_MAX_NAME_SIZE, "r800_rotary");
	u.id.bustype = BUS_VIRTUAL;
	u.id.vendor = 0x0800;
	u.id.product = 0x0002;
	if (write(fd, &u, sizeof(u)) != sizeof(u) || ioctl(fd, UI_DEV_CREATE)) {
		perror("uinput rotary create");
		close(fd);
		return -1;
	}
	return fd;
}

static int make_uinput_swipe(void)
{
	struct uinput_user_dev u;
	int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
	if (fd < 0) {
		perror("/dev/uinput swipe");
		return -1;
	}
	ioctl(fd, UI_SET_EVBIT, EV_KEY);
	ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH);
	ioctl(fd, UI_SET_EVBIT, EV_ABS);
	ioctl(fd, UI_SET_ABSBIT, ABS_MT_SLOT);
	ioctl(fd, UI_SET_ABSBIT, ABS_MT_TRACKING_ID);
	ioctl(fd, UI_SET_ABSBIT, ABS_MT_POSITION_X);
	ioctl(fd, UI_SET_ABSBIT, ABS_MT_POSITION_Y);
	ioctl(fd, UI_SET_ABSBIT, ABS_MT_TOUCH_MAJOR);
	ioctl(fd, UI_SET_ABSBIT, ABS_MT_PRESSURE);
	ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);

	memset(&u, 0, sizeof(u));
	snprintf(u.name, UINPUT_MAX_NAME_SIZE, "r800_swipe");
	u.id.bustype = BUS_VIRTUAL;
	u.id.vendor = 0x0800;
	u.id.product = 0x0003;
	u.absmin[ABS_MT_SLOT] = 0;
	u.absmax[ABS_MT_SLOT] = 1;
	u.absmin[ABS_MT_TRACKING_ID] = 0;
	u.absmax[ABS_MT_TRACKING_ID] = 65535;
	u.absmin[ABS_MT_POSITION_X] = 0;
	u.absmax[ABS_MT_POSITION_X] = SCREEN_W - 1;
	u.absmin[ABS_MT_POSITION_Y] = 0;
	u.absmax[ABS_MT_POSITION_Y] = SCREEN_H - 1;
	u.absmin[ABS_MT_TOUCH_MAJOR] = 0;
	u.absmax[ABS_MT_TOUCH_MAJOR] = 255;
	u.absmin[ABS_MT_PRESSURE] = 0;
	u.absmax[ABS_MT_PRESSURE] = 255;

	if (write(fd, &u, sizeof(u)) != sizeof(u) || ioctl(fd, UI_DEV_CREATE)) {
		perror("uinput swipe create");
		close(fd);
		return -1;
	}
	return fd;
}

static long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

static void tap(int out, int code)
{
	emit(out, EV_KEY, code, 1);
	emit(out, EV_SYN, SYN_REPORT, 0);
	emit(out, EV_KEY, code, 0);
	emit(out, EV_SYN, SYN_REPORT, 0);
}

static void key(int out, int code, int value)
{
	emit(out, EV_KEY, code, value);
	emit(out, EV_SYN, SYN_REPORT, 0);
}

static void send_sleep(int out)
{
	klog("<6>r800: r800keys: top button on watch face -> sleep\n");
	tap(out, KEY_SLEEP);
}

static volatile sig_atomic_t test_swipe_dir = 0;
static void on_usr1(int s) { (void)s; test_swipe_dir = 1; }
static void on_usr2(int s) { (void)s; test_swipe_dir = -1; }

/*
 * Map logical screen coordinates (lx, ly) to raw panel coordinates (rx, ry)
 * for any display rotation (0=wrist, 1=90deg charger, 2=180deg, 3=270deg).
 */
static void map_rot(int lx, int ly, int rot, int *rx, int *ry)
{
	switch (rot) {
	case 1:  *rx = (SCREEN_H - 1) - ly; *ry = lx; break;
	case 2:  *rx = (SCREEN_W - 1) - lx; *ry = (SCREEN_H - 1) - ly; break;
	case 3:  *rx = ly;                  *ry = (SCREEN_W - 1) - lx; break;
	default: *rx = lx;                  *ry = ly; break;
	}
}

/*
 * Inject a fast, smooth horizontal touchscreen swipe (140 ms, 11 points)
 * automatically compensated for current display rotation:
 *   dir > 0 (CW bezel):  Logical Right -> Left (advances to next Tile right)
 *   dir < 0 (CCW bezel): Logical Left -> Right (moves to previous Tile / Watch Face)
 */
static void send_bezel_swipe(int swipe_fd, int dir, int rot, int fast)
{
	static int tid = 1;
	/* normal: 10 x 14 ms = 140 ms flick; fast (queued clicks): 5 x 8 ms */
	const int steps = fast ? 5 : 10;
	const int step_us = fast ? 8000 : 14000;
	const int lx0 = (dir > 0) ? 305 : 55;
	const int lx1 = (dir > 0) ? 55 : 305;
	const int ly = SCREEN_H / 2;
	int rx, ry, k;

	if (++tid > 60000)
		tid = 1;

	map_rot(lx0, ly, rot, &rx, &ry);

	/* Finger down */
	emit(swipe_fd, EV_ABS, ABS_MT_SLOT, 0);
	emit(swipe_fd, EV_ABS, ABS_MT_TRACKING_ID, tid);
	emit(swipe_fd, EV_ABS, ABS_MT_POSITION_X, rx);
	emit(swipe_fd, EV_ABS, ABS_MT_POSITION_Y, ry);
	emit(swipe_fd, EV_ABS, ABS_MT_TOUCH_MAJOR, 14);
	emit(swipe_fd, EV_ABS, ABS_MT_PRESSURE, 60);
	emit(swipe_fd, EV_KEY, BTN_TOUCH, 1);
	emit(swipe_fd, EV_SYN, SYN_REPORT, 0);

	/* Smooth motion */
	for (k = 1; k <= steps; k++) {
		int lx = lx0 + ((lx1 - lx0) * k) / steps;
		map_rot(lx, ly, rot, &rx, &ry);
		usleep(step_us);
		emit(swipe_fd, EV_ABS, ABS_MT_POSITION_X, rx);
		emit(swipe_fd, EV_ABS, ABS_MT_POSITION_Y, ry);
		emit(swipe_fd, EV_SYN, SYN_REPORT, 0);
	}

	/* Finger up */
	emit(swipe_fd, EV_ABS, ABS_MT_TRACKING_ID, -1);
	emit(swipe_fd, EV_KEY, BTN_TOUCH, 0);
	emit(swipe_fd, EV_SYN, SYN_REPORT, 0);
}

static void maybe_wake(int out, const struct input_event *ev)
{
	static long last;
	long t;

	if (!((ev->type == EV_KEY && ev->value == 1) ||
	      (ev->type == EV_ABS && ev->code == ABS_MT_TRACKING_ID && ev->value >= 0) ||
	      (ev->type == EV_REL && ev->value != 0)))
		return;
	t = now_ms();
	if (t - last < 500 || !in_ambient())
		return;
	last = t;
	tap(out, KEY_WAKEUP);
}

int main(int argc, char **argv)
{
	struct pollfd pf[10];
	struct uiq uq;
	unsigned touch_seq = 0;
	int np;
	struct input_event ev;
	int n = 0, i, out, out_rotary = -1, out_swipe = -1;
	int lit = 0, dirty = 1, touch_dirty = 1, face = 0, carousel = 0, rot = 0, ever_queried = 0;
	int pwr = -1, detent = -1, app_up = 0;
	long home_due = 0;
	long deadline = now_ms() + 400;
	long last_swipe = 0, last_query = 0;
	long b_down = 0, p_down = 0;
	int b_held = 0, b_lit = 0, p_sent = 0, p_up_pending = 0;
	int bezel_q = 0;	/* queued bezel clicks on the carousel (+CW / -CCW) */
	int spinning = 0;

	memset(&uq, 0, sizeof(uq));
	uq.fd = -1;

	signal(SIGUSR1, on_usr1);
	signal(SIGUSR2, on_usr2);

	if (argc < 2 || argc > 9) {
		fprintf(stderr, "usage: r800keys <top button eventN> [other eventN ...]\n");
		return 2;
	}
	for (i = 1; i < argc; i++) {
		pf[n].fd = open(argv[i], O_RDONLY);
		if (pf[n].fd < 0) {
			perror(argv[i]);
			if (i == 1)
				return 1;
			continue;
		}
		{
			char name[64] = "";
			ioctl(pf[n].fd, EVIOCGNAME(sizeof(name)), name);
			if (!strcmp(name, "s2mpw02-power-keys")) {
				if (ioctl(pf[n].fd, EVIOCGRAB, 1) == 0)
					pwr = n;
				else
					perror("EVIOCGRAB power key");
			} else if (!strcmp(name, "tizen_detent")) {
				if (ioctl(pf[n].fd, EVIOCGRAB, 1) == 0)
					detent = n;
				else
					perror("EVIOCGRAB tizen_detent");
			}
		}
		pf[n++].events = POLLIN;
	}

	out = make_uinput_keys();
	if (out < 0)
		return 1;
	if (detent >= 0) {
		out_rotary = make_uinput_rotary();
		out_swipe = make_uinput_swipe();
		if (out_rotary < 0 || out_swipe < 0) {
			/* Fallback: release detent grab so bezel still works natively */
			ioctl(pf[detent].fd, EVIOCGRAB, 0);
			detent = -1;
			klog("<4>r800: r800keys: bezel uinput failed, released detent grab\n");
		} else {
			klog("<6>r800: r800keys: bezel-to-swipe active (r800-swipe + r800-rotary)\n");
		}
	}

	for (;;) {
		long t = now_ms();
		int timeout = dirty ? (int)(deadline > t ? deadline - t : 0) : -1;

		if (b_held && !p_sent) {
			int w = (int)(b_down + HOLD_MS - t);
			if (w < 0) w = 0;
			if (timeout < 0 || w < timeout) timeout = w;
		}
		if (p_up_pending) {
			int w = (int)(p_down + POWER_HOLD_MS - t);
			if (w < 0) w = 0;
			if (timeout < 0 || w < timeout) timeout = w;
		}
		if (home_due) {
			int w = (int)(home_due - t);
			if (w < 0) w = 0;
			if (timeout < 0 || w < timeout) timeout = w;
		}
		if (bezel_q) {
			int w = (int)(last_swipe + DRAIN_COOL(bezel_q) - t);
			if (w < 0) w = 0;
			if (timeout < 0 || w < timeout) timeout = w;
		}

		np = n;
		if (uq.fd >= 0) {
			pf[n].fd = uq.fd;
			pf[n].events = POLLIN;
			pf[n].revents = 0;
			np = n + 1;
		}
		int pr = poll(pf, np, timeout);
		t = now_ms();

		/* ---- async UI-state result ---- */
		if (np > n && (pf[n].revents & (POLLIN | POLLHUP | POLLERR)) && uiq_feed(&uq)) {
			face = uq.is_sysui && uq.mode_face;
			carousel = uq.is_sysui && uq.mode_carousel;
			rot = uq.rot;
			ever_queried = 1;
			last_query = now_ms();
			if (uq.touch_seq == touch_seq)
				touch_dirty = 0;	/* no touch since it started */
			else {
				dirty = 1;		/* touched meanwhile: refresh again */
				deadline = now_ms() + 400;
			}
		}

		/* ---- drain queued bezel clicks: one tile per click ---- */
		if (bezel_q && out_swipe >= 0 && t - last_swipe >= DRAIN_COOL(bezel_q)) {
			int d = bezel_q > 0 ? 1 : -1;
			if (carousel && screen_on()) {
				send_bezel_swipe(out_swipe, d, rot, 1);
				bezel_q -= d;
			} else {
				bezel_q = 0;
			}
			last_swipe = now_ms();
			dirty = 1;
			deadline = last_swipe + 600;
		}

		if (test_swipe_dir && out_swipe >= 0) {
			int d = test_swipe_dir;
			test_swipe_dir = 0;
			query_ui_state(&face, &carousel, &rot);
			send_bezel_swipe(out_swipe, d, rot, 0);
			{
				char m[96];
				snprintf(m, sizeof(m), "<6>r800: r800keys: test swipe %s rot=%d\n",
					 d > 0 ? "CW (R->L)" : "CCW (L->R)", rot);
				klog(m);
			}
			continue;
		}
		if (pr < 0)
			continue;

		if (home_due && t >= home_due) {
			tap(out, KEY_HOMEPAGE);
			home_due = 0;
		}
		if (b_held && !p_sent && t - b_down >= HOLD_MS) {
			key(out, KEY_POWER, 1);
			p_sent = 1;
			p_down = t;
		}
		if (p_up_pending && t - p_down >= POWER_HOLD_MS) {
			key(out, KEY_POWER, 0);
			p_up_pending = 0;
		}
		if (pr == 0 && (b_held || p_up_pending || p_sent))
			continue;
		/*
		 * A wake-up for the bezel queue (or any wake before the deadline)
		 * is not "UI settled": the dumpsys refresh below blocks this loop
		 * for 0.5-1.5 s, which made fast spins stall every few tiles.
		 */
		if (pr == 0 && (bezel_q || now_ms() < deadline))
			continue;
		if (pr == 0) {
			if (screen_on()) {
				uiq_start(&uq, rot, touch_seq);	/* result arrives via poll */
				dirty = 0;
			} else {
				/* Screen is off/ambient: stop polling, but keep touch_dirty=1
				 * so the first bezel click after wake ALWAYS queries uiMode! */
				dirty = 0;
				touch_dirty = 1;
			}
			continue;
		}

		for (i = 0; i < n; i++) {
			if (!(pf[i].revents & POLLIN))
				continue;
			if (read(pf[i].fd, &ev, sizeof(ev)) != sizeof(ev))
				continue;

			/* ---- Bottom button (power/home/gemini) ---- */
			if (i == pwr) {
				if (ev.type != EV_KEY || ev.code != KEY_POWER)
					continue;
				if (ev.value == 1 && !b_held) {
					b_held = 1;
					b_down = now_ms();
					b_lit = screen_on() || in_ambient();
					p_sent = 0;
					if (!b_lit)
						tap(out, KEY_WAKEUP);
				} else if (ev.value == 0 && b_held) {
					b_held = 0;
					if (p_sent) {
						if (now_ms() - p_down >= POWER_HOLD_MS)
							key(out, KEY_POWER, 0);
						else
							p_up_pending = 1;
						p_sent = 0;
					} else if (!b_lit) {
						;
					} else {
						if (in_ambient()) {
							tap(out, KEY_WAKEUP);
						} else if (home_due) {
							home_due = 0;
							launch_gemini();
						} else {
							home_due = now_ms() + DOUBLE_MS;
						}
					}
				}
				dirty = 1;
				touch_dirty = 1;
				deadline = now_ms() + 450;
				continue;
			}

			/* ---- Rotating bezel (tizen_detent) ---- */
			if (i == detent) {
				long now;
				int app;
				if (ev.type != EV_REL || ev.code != REL_WHEEL || ev.value == 0)
					continue;
				if (in_ambient() || !screen_on()) {
					maybe_wake(out, &ev);
					dirty = 1;
					touch_dirty = 1;
					deadline = now_ms() + 450;
					continue;
				}
				now = now_ms();
				/* mid-spin on the carousel (no touch since): an app cannot have
				 * come to front, so skip the /proc scan (15-30 ms per click) */
				spinning = carousel && !touch_dirty && ever_queried &&
					   (bezel_q || now - last_swipe < 1500);
				app = spinning ? 0 : other_app_in_front();
				if (app) {
					emit(out_rotary, EV_REL, REL_WHEEL, ev.value);
					emit(out_rotary, EV_SYN, SYN_REPORT, 0);
					dirty = 1;
					touch_dirty = 1;
					deadline = now + 500;
					continue;
				}
				/* Refresh UI state if stale (never queried, after touch/wake,
				 * or >1.5 s idle since last spin/query). Rapid consecutive
				 * tile spins skip this and stay 0 ms instant. */
				if (!ever_queried) {
					/* very first click: nothing cached yet, ask once */
					query_ui_state(&face, &carousel, &rot);
					ever_queried = 1;
					last_query = now_ms();
					dirty = 0;
					touch_dirty = 0;
				} else if (touch_dirty ||
					   (now - last_swipe > 1500 && now - last_query > 1500)) {
					/* stale: refresh in the background, act on the cached
					 * state now (other_app_in_front() above already caught
					 * a real app coming to front) */
					uiq_start(&uq, rot, touch_seq);
				}
				if (!spinning) {	/* log the first click of a spin only */
					char m[128];
					snprintf(m, sizeof(m),
						 "<6>r800: bezel val=%d face=%d car=%d rot=%d -> %s\n",
						 ev.value, face, carousel, rot,
						 carousel ? "swipe" : "rotary");
					klog(m);
				}
				if (carousel) {
					now = now_ms();
					int d = ev.value > 0 ? 1 : -1;
					/* reversing direction drops the old backlog */
					if ((bezel_q > 0 && d < 0) || (bezel_q < 0 && d > 0))
						bezel_q = 0;
					if (now - last_swipe >= SWIPE_COOL_MS && bezel_q == 0) {
						send_bezel_swipe(out_swipe, d, rot, 0);
						last_swipe = now_ms();
						dirty = 1;
						deadline = last_swipe + 600;
					} else if (bezel_q * d < BEZEL_QUEUE_MAX) {
						bezel_q += d;	/* drained from the main loop */
					}
				} else {
					emit(out_rotary, EV_REL, REL_WHEEL, ev.value);
					emit(out_rotary, EV_SYN, SYN_REPORT, 0);
					dirty = 1;
					deadline = now_ms() + 500;
				}
				continue;
			}

			/* a real finger on the screen cancels queued bezel swipes */
			if (ev.type == EV_ABS && ev.code == ABS_MT_TRACKING_ID && ev.value >= 0)
				bezel_q = 0;

			/* ---- Palm cover: screen off ---- */
			if (ev.type == EV_ABS && ev.code == ABS_MT_PALM_SEC && ev.value == 1) {
				static long last_palm;
				long tp = now_ms();
				if (tp - last_palm >= PALM_COOL_MS &&
				    access(NO_PALM_FLAG, F_OK) != 0 &&
				    (screen_on() || in_ambient())) {
					last_palm = tp;
					klog("<6>r800: r800keys: palm cover -> sleep\n");
					tap(out, KEY_SLEEP);
					face = 0;
					carousel = 0;
				}
				continue;
			}

			/* ---- Ambient wake for touch / top button ---- */
			maybe_wake(out, &ev);

			/* ---- Top button (Back / sleep on watch face) ---- */
			if (i == 0 && ev.type == EV_KEY && ev.code == KEY_BACK) {
				if (ev.value == 1) {
					lit = screen_on();
					app_up = lit && other_app_in_front();
				} else if (ev.value == 0 && lit) {
					if (dirty)
						query_ui_state(&face, &carousel, &rot);
					if (face && !app_up) {
						send_sleep(out);
						face = 0;
						carousel = 0;
					}
				}
			}

			if (i == 0 && (ev.type == EV_SYN ||
				       (ev.type == EV_KEY && ev.code == KEY_BACK && ev.value == 1)))
				continue;
			dirty = 1;
			touch_dirty = 1;
			touch_seq++;
			deadline = now_ms() + 400;
		}
	}
	return 0;
}
