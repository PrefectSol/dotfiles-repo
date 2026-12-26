#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DEVNAME "distro-click"
#define TESTBIT(arr, bit) ((arr)[(bit) / 8] & (1U << ((bit) % 8)))

typedef struct {
	int trigger;
	int button;
	int interval;
	int holdmode;
	char device[256];
} Config;

typedef struct {
	const char *name;
	int code;
} BtnMap;

static const BtnMap btnmap[] = {
	{ "left", BTN_LEFT },
	{ "right", BTN_RIGHT },
	{ "middle", BTN_MIDDLE },
	{ "side", BTN_SIDE },
	{ "back", BTN_SIDE },
	{ "extra", BTN_EXTRA },
	{ "forward", BTN_EXTRA },
	{ "task", BTN_TASK },
};

static volatile sig_atomic_t running = 1;
static volatile sig_atomic_t reload = 0;

static void
onsig(int sig)
{
	if (sig == SIGHUP)
		reload = 1;
	else
		running = 0;
}

static int64_t
nowns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void
sleepms(int ms, const sigset_t *sigmask)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000;
	ts.tv_nsec = (ms % 1000) * 1000000L;
	ppoll(NULL, 0, &ts, sigmask);
}

static char *
trim(char *s)
{
	size_t n;

	while (*s && isspace((unsigned char)*s))
		s++;
	n = strlen(s);
	while (n > 0 && isspace((unsigned char)s[n - 1]))
		s[--n] = '\0';
	return s;
}

static int
parseint(const char *s, int min, int max, int *out)
{
	char *end;
	long v;

	if (!s || !*s)
		return -1;
	errno = 0;
	v = strtol(s, &end, 10);
	if (errno != 0 || end == s || *end != '\0' || v < min || v > max)
		return -1;
	*out = (int)v;
	return 0;
}

static int
parsebtn(const char *s)
{
	char *end;
	long v;
	size_t i;

	if (!s || !*s)
		return -1;
	for (i = 0; i < sizeof(btnmap) / sizeof(btnmap[0]); i++)
		if (!strcasecmp(s, btnmap[i].name))
			return btnmap[i].code;
	errno = 0;
	v = strtol(s, &end, 0);
	if (errno == 0 && end != s && *end == '\0' && v >= 0 && v <= KEY_MAX)
		return (int)v;
	return -1;
}

static const char *
btnname(int code)
{
	static char buf[32];
	size_t i;

	for (i = 0; i < sizeof(btnmap) / sizeof(btnmap[0]); i++)
		if (btnmap[i].code == code)
			return btnmap[i].name;
	snprintf(buf, sizeof(buf), "0x%x", code);
	return buf;
}

static int
validdevice(const char *s)
{
	size_t i;

	if (!s || !*s || strlen(s) >= 256)
		return 0;
	for (i = 0; s[i]; i++)
		if (s[i] == '\n' || s[i] == '\r')
			return 0;
	return 1;
}

static void
cfgpath(char *buf, size_t n)
{
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");

	if (xdg && *xdg)
		snprintf(buf, n, "%s/distro-click.conf", xdg);
	else
		snprintf(buf, n, "%s/.config/distro-click.conf", home && *home ? home : "/tmp");
}

static void
pidpath(char *buf, size_t n)
{
	const char *dir = getenv("XDG_RUNTIME_DIR");

	snprintf(buf, n, "%s/distro-click.pid", dir && *dir ? dir : "/tmp");
}

static int
mkdirp(const char *path)
{
	char tmp[512];
	size_t len;
	char *p;

	len = strlen(path);
	if (len == 0 || len >= sizeof(tmp))
		return -1;
	memcpy(tmp, path, len + 1);
	for (p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
				return -1;
			*p = '/';
		}
	}
	if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
		return -1;
	return 0;
}

static void
cfgdefaults(Config *c)
{
	c->trigger = BTN_SIDE;
	c->button = BTN_LEFT;
	c->interval = 30;
	c->holdmode = 0;
	snprintf(c->device, sizeof(c->device), "auto");
}

static void
cfgload(Config *c)
{
	char path[512], line[512], *eq, *k, *v;
	FILE *fp;
	int b, iv;

	cfgdefaults(c);
	cfgpath(path, sizeof(path));
	if (!(fp = fopen(path, "r")))
		return;
	while (fgets(line, sizeof(line), fp)) {
		line[strcspn(line, "\r\n")] = '\0';
		k = trim(line);
		if (!*k || *k == '#' || !(eq = strchr(k, '=')))
			continue;
		*eq = '\0';
		k = trim(k);
		v = trim(eq + 1);
		if (!strcmp(k, "trigger") && (b = parsebtn(v)) >= 0)
			c->trigger = b;
		else if (!strcmp(k, "button") && (b = parsebtn(v)) >= 0)
			c->button = b;
		else if (!strcmp(k, "interval") && parseint(v, 5, 60000, &iv) == 0)
			c->interval = iv;
		else if (!strcmp(k, "mode"))
			c->holdmode = !strcasecmp(v, "hold");
		else if (!strcmp(k, "device") && validdevice(v))
			snprintf(c->device, sizeof(c->device), "%s", v);
	}
	fclose(fp);
}

static int
cfgsave(const Config *c)
{
	char path[512], tmp[528], dir[512], *slash;
	FILE *fp;
	int fd;

	cfgpath(path, sizeof(path));
	snprintf(dir, sizeof(dir), "%s", path);
	if ((slash = strrchr(dir, '/')) && slash != dir) {
		*slash = '\0';
		if (mkdirp(dir) < 0)
			return -1;
	}
	snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
	if ((fd = mkstemp(tmp)) < 0)
		return -1;
	if (!(fp = fdopen(fd, "w"))) {
		close(fd);
		unlink(tmp);
		return -1;
	}
	fprintf(fp, "trigger=%s\n", btnname(c->trigger));
	fprintf(fp, "button=%s\n", btnname(c->button));
	fprintf(fp, "interval=%d\n", c->interval);
	fprintf(fp, "mode=%s\n", c->holdmode ? "hold" : "toggle");
	fprintf(fp, "device=%s\n", c->device);
	if (fflush(fp) != 0 || ferror(fp)) {
		fclose(fp);
		unlink(tmp);
		return -1;
	}
	if (fclose(fp) != 0) {
		unlink(tmp);
		return -1;
	}
	if (rename(tmp, path) < 0) {
		unlink(tmp);
		return -1;
	}
	return 0;
}

static pid_t
daemonpid(void)
{
	char path[256], pdir[64], pcomm[64], comm[32] = "";
	struct stat st;
	FILE *fp;
	int pid = 0;

	pidpath(path, sizeof(path));
	if (!(fp = fopen(path, "r")))
		return 0;
	if (fscanf(fp, "%d", &pid) != 1)
		pid = 0;
	fclose(fp);
	if (pid <= 0)
		return 0;
	snprintf(pdir, sizeof(pdir), "/proc/%d", pid);
	if (stat(pdir, &st) < 0 || st.st_uid != getuid())
		return 0;
	snprintf(pcomm, sizeof(pcomm), "/proc/%d/comm", pid);
	if (!(fp = fopen(pcomm, "r")))
		return 0;
	if (!fgets(comm, sizeof(comm), fp))
		comm[0] = '\0';
	fclose(fp);
	if (strncmp(comm, "distro-click", 12))
		return 0;
	return (pid_t)pid;
}

static int
ismouse(int fd, int trigger, char *name, size_t nsz, int *hastrigger)
{
	unsigned char evbits[(EV_CNT + 7) / 8] = { 0 };
	unsigned char relbits[(REL_CNT + 7) / 8] = { 0 };
	unsigned char keybits[(KEY_CNT + 7) / 8] = { 0 };

	if (ioctl(fd, EVIOCGNAME(nsz), name) < 0)
		snprintf(name, nsz, "unknown");
	if (!strcmp(name, DEVNAME))
		return 0;
	if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0)
		return 0;
	if (!TESTBIT(evbits, EV_KEY) || !TESTBIT(evbits, EV_REL))
		return 0;
	if (ioctl(fd, EVIOCGBIT(EV_REL, sizeof(relbits)), relbits) < 0)
		return 0;
	if (!TESTBIT(relbits, REL_X) || !TESTBIT(relbits, REL_Y))
		return 0;
	if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0)
		return 0;
	if (!TESTBIT(keybits, BTN_LEFT))
		return 0;
	if (hastrigger)
		*hastrigger = trigger >= 0 && trigger <= KEY_MAX && TESTBIT(keybits, trigger) != 0;
	return 1;
}

static int
findmouse(int trigger, char *out, size_t n)
{
	struct dirent *e;
	DIR *d;
	char path[280], name[128], fallback[280] = "";
	int fd, has;

	if (!(d = opendir("/dev/input")))
		return -1;
	while ((e = readdir(d))) {
		if (strncmp(e->d_name, "event", 5))
			continue;
		snprintf(path, sizeof(path), "/dev/input/%s", e->d_name);
		if ((fd = open(path, O_RDONLY | O_NONBLOCK)) < 0)
			continue;
		if (ismouse(fd, trigger, name, sizeof(name), &has)) {
			close(fd);
			if (has) {
				snprintf(out, n, "%s", path);
				closedir(d);
				return 0;
			}
			if (!fallback[0])
				snprintf(fallback, sizeof(fallback), "%s", path);
		} else {
			close(fd);
		}
	}
	closedir(d);
	if (fallback[0]) {
		snprintf(out, n, "%s", fallback);
		return 0;
	}
	return -1;
}

static int
waitrelease(int fd, const sigset_t *sigmask)
{
	unsigned char keys[(KEY_CNT + 7) / 8];
	int tries, c;

	for (tries = 0; tries < 200 && running && !reload; tries++) {
		int down = 0;

		memset(keys, 0, sizeof(keys));
		if (ioctl(fd, EVIOCGKEY(sizeof(keys)), keys) < 0)
			return 0;
		for (c = BTN_MOUSE; c <= BTN_TASK; c++) {
			if (TESTBIT(keys, c)) {
				down = 1;
				break;
			}
		}
		if (!down)
			return 0;
		sleepms(10, sigmask);
	}
	return (running && !reload) ? 0 : -1;
}

static void
drainfd(int fd)
{
	struct input_event ev[64];

	while (read(fd, ev, sizeof(ev)) > 0)
		;
}

static int
setupuinput(int srcfd, int targetbtn)
{
	unsigned char evbits[(EV_CNT + 7) / 8] = { 0 };
	unsigned char relbits[(REL_CNT + 7) / 8] = { 0 };
	unsigned char keybits[(KEY_CNT + 7) / 8] = { 0 };
	unsigned char mscbits[(MSC_CNT + 7) / 8] = { 0 };
	struct uinput_setup us;
	int ufd, i;

	if ((ufd = open("/dev/uinput", O_WRONLY)) < 0)
		return -1;
	if (ioctl(srcfd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0 ||
	    ioctl(srcfd, EVIOCGBIT(EV_REL, sizeof(relbits)), relbits) < 0 ||
	    ioctl(srcfd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0) {
		close(ufd);
		return -1;
	}
	if (TESTBIT(evbits, EV_MSC)) {
		if (ioctl(srcfd, EVIOCGBIT(EV_MSC, sizeof(mscbits)), mscbits) < 0)
			memset(mscbits, 0, sizeof(mscbits));
	}

	if (ioctl(ufd, UI_SET_EVBIT, EV_SYN) < 0 ||
	    ioctl(ufd, UI_SET_EVBIT, EV_KEY) < 0 ||
	    ioctl(ufd, UI_SET_EVBIT, EV_REL) < 0) {
		close(ufd);
		return -1;
	}
	if (TESTBIT(evbits, EV_MSC)) {
		if (ioctl(ufd, UI_SET_EVBIT, EV_MSC) < 0) {
			close(ufd);
			return -1;
		}
		for (i = 0; i <= MSC_MAX; i++)
			if (TESTBIT(mscbits, i) && ioctl(ufd, UI_SET_MSCBIT, i) < 0) {
				close(ufd);
				return -1;
			}
	}
	for (i = 0; i <= REL_MAX; i++)
		if (TESTBIT(relbits, i) && ioctl(ufd, UI_SET_RELBIT, i) < 0) {
			close(ufd);
			return -1;
		}
	for (i = 0; i <= KEY_MAX; i++)
		if (TESTBIT(keybits, i) && ioctl(ufd, UI_SET_KEYBIT, i) < 0) {
			close(ufd);
			return -1;
		}
	if (ioctl(ufd, UI_SET_KEYBIT, targetbtn) < 0) {
		close(ufd);
		return -1;
	}

	memset(&us, 0, sizeof(us));
	snprintf(us.name, sizeof(us.name), "%s", DEVNAME);
	us.id.bustype = BUS_USB;
	us.id.vendor = 0x1234;
	us.id.product = 0x5678;
	us.id.version = 1;
	if (ioctl(ufd, UI_DEV_SETUP, &us) < 0 || ioctl(ufd, UI_DEV_CREATE) < 0) {
		close(ufd);
		return -1;
	}
	return ufd;
}

static int
writeall(int fd, const void *buf, size_t len)
{
	const unsigned char *p = buf;
	int retries = 0;

	while (len > 0) {
		ssize_t w = write(fd, p, len);

		if (w > 0) {
			p += w;
			len -= (size_t)w;
			retries = 0;
		} else if (w < 0 && errno == EINTR) {
			continue;
		} else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && retries < 20) {
			struct timespec sl = { 0, 1000000 };

			nanosleep(&sl, NULL);
			retries++;
		} else {
			return -1;
		}
	}
	return 0;
}

static void
emitbtn(int ufd, int code, int val)
{
	struct input_event ev[2];

	memset(ev, 0, sizeof(ev));
	ev[0].type = EV_KEY;
	ev[0].code = (unsigned short)code;
	ev[0].value = val;
	ev[1].type = EV_SYN;
	ev[1].code = SYN_REPORT;
	ev[1].value = 0;
	writeall(ufd, ev, sizeof(ev));
}

static void
syncsynth(int ufd, int code, int want, int *held, int physheld)
{
	if (want == *held)
		return;
	*held = want;
	if (!physheld)
		emitbtn(ufd, code, want);
}

static void
closedevs(int *srcfd, int *ufd, int code, int *held, int *physheld)
{
	if (*ufd >= 0) {
		if (*held || *physheld)
			emitbtn(*ufd, code, 0);
		ioctl(*ufd, UI_DEV_DESTROY);
		close(*ufd);
		*ufd = -1;
	}
	if (*srcfd >= 0) {
		ioctl(*srcfd, EVIOCGRAB, 0);
		close(*srcfd);
		*srcfd = -1;
	}
	*held = 0;
	*physheld = 0;
}

static int
rundaemon(void)
{
	Config cfg;
	struct sigaction sa;
	sigset_t blockset, origset;
	char pfile[256], devpath[280], pidbuf[32];
	int pfd, srcfd = -1, ufd = -1, active = 0, held = 0, physheld = 0;
	int swallowed = 0, hasnon = 0, hasmsc = 0;
	struct input_event mscev;
	int64_t nextns = 0;

	pidpath(pfile, sizeof(pfile));
	if ((pfd = open(pfile, O_CREAT | O_RDWR, 0600)) < 0) {
		perror("open pidfile");
		return 1;
	}
	if (flock(pfd, LOCK_EX | LOCK_NB) < 0) {
		fprintf(stderr, "distro-click: already running\n");
		close(pfd);
		return 1;
	}
	if (ftruncate(pfd, 0) == 0) {
		int plen = snprintf(pidbuf, sizeof(pidbuf), "%d\n", (int)getpid());
		if (plen > 0)
			writeall(pfd, pidbuf, (size_t)plen);
	}

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = onsig;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);

	sigemptyset(&blockset);
	sigaddset(&blockset, SIGTERM);
	sigaddset(&blockset, SIGINT);
	sigaddset(&blockset, SIGHUP);
	sigprocmask(SIG_BLOCK, &blockset, &origset);

	cfgload(&cfg);

	while (running) {
		struct pollfd pfd_ev;
		struct timespec ts, *tsp;
		int64_t now, ivns, holdns;
		struct input_event ev[64], out[70];
		ssize_t r;
		size_t n, i, nout;

		if (reload) {
			Config old = cfg;

			reload = 0;
			cfgload(&cfg);
			if (held && ufd >= 0)
				syncsynth(ufd, old.button, 0, &held, physheld);
			active = 0;
			if (strcmp(old.device, cfg.device) || old.trigger != cfg.trigger || old.button != cfg.button) {
				closedevs(&srcfd, &ufd, old.button, &held, &physheld);
				swallowed = hasnon = hasmsc = 0;
			}
		}

		if (srcfd < 0) {
			if (!strcmp(cfg.device, "auto")) {
				if (findmouse(cfg.trigger, devpath, sizeof(devpath)) < 0) {
					sleepms(1000, &origset);
					continue;
				}
			} else {
				snprintf(devpath, sizeof(devpath), "%s", cfg.device);
			}
			if ((srcfd = open(devpath, O_RDONLY | O_NONBLOCK)) < 0) {
				sleepms(1000, &origset);
				continue;
			}
			if (waitrelease(srcfd, &origset) < 0) {
				close(srcfd);
				srcfd = -1;
				continue;
			}
			if (ioctl(srcfd, EVIOCGRAB, 1) < 0) {
				close(srcfd);
				srcfd = -1;
				sleepms(1000, &origset);
				continue;
			}
			if ((ufd = setupuinput(srcfd, cfg.button)) < 0) {
				ioctl(srcfd, EVIOCGRAB, 0);
				close(srcfd);
				srcfd = -1;
				sleepms(1000, &origset);
				continue;
			}
			sleepms(100, &origset);
			if (!running || reload) {
				closedevs(&srcfd, &ufd, cfg.button, &held, &physheld);
				swallowed = hasnon = hasmsc = 0;
				continue;
			}
			drainfd(srcfd);
			swallowed = hasnon = hasmsc = 0;
		}

		ivns = (int64_t)cfg.interval * 1000000LL;
		holdns = ivns / 3;
		if (holdns < 2000000LL)
			holdns = 2000000LL;
		if (holdns > 10000000LL)
			holdns = 10000000LL;

		pfd_ev.fd = srcfd;
		pfd_ev.events = POLLIN;
		pfd_ev.revents = 0;
		tsp = NULL;
		if (active) {
			int64_t rem = nextns - nowns();

			if (rem < 0)
				rem = 0;
			ts.tv_sec = rem / 1000000000LL;
			ts.tv_nsec = rem % 1000000000LL;
			tsp = &ts;
		}

		if (ppoll(&pfd_ev, 1, tsp, &origset) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}

		if (pfd_ev.revents & (POLLERR | POLLHUP | POLLNVAL)) {
			active = 0;
			closedevs(&srcfd, &ufd, cfg.button, &held, &physheld);
			swallowed = hasnon = hasmsc = 0;
			continue;
		}

		if (pfd_ev.revents & POLLIN) {
			r = read(srcfd, ev, sizeof(ev));
			if (r <= 0) {
				if (r < 0 && errno != EAGAIN && errno != EINTR) {
					active = 0;
					closedevs(&srcfd, &ufd, cfg.button, &held, &physheld);
					swallowed = hasnon = hasmsc = 0;
				}
				continue;
			}
			n = (size_t)r / sizeof(ev[0]);
			nout = 0;
			for (i = 0; i < n; i++) {
				int pend = 0;

				if (hasmsc) {
					if (ev[i].type == EV_KEY && ev[i].code == cfg.trigger) {
						swallowed = 1;
						hasmsc = 0;
					} else {
						out[nout++] = mscev;
						hasnon = 1;
						hasmsc = 0;
					}
				}
				if (ev[i].type == EV_MSC && ev[i].code == MSC_SCAN) {
					mscev = ev[i];
					hasmsc = 1;
					continue;
				}
				if (ev[i].type == EV_KEY && ev[i].code == cfg.trigger) {
					swallowed = 1;
					if (cfg.holdmode) {
						int na = ev[i].value != 0;

						if (na != active) {
							active = na;
							if (active) {
								pend = 1;
								nextns = nowns() + holdns;
							} else if (held) {
								pend = -1;
							}
						}
					} else if (ev[i].value == 1) {
						active = !active;
						if (active) {
							pend = 1;
							nextns = nowns() + holdns;
						} else if (held) {
							pend = -1;
						}
					}
					if (pend != 0) {
						if (nout > 0) {
							if (hasnon) {
								struct input_event syn;

								memset(&syn, 0, sizeof(syn));
								syn.type = EV_SYN;
								syn.code = SYN_REPORT;
								out[nout++] = syn;
								hasnon = 0;
							}
							writeall(ufd, out, nout * sizeof(out[0]));
							nout = 0;
						}
						syncsynth(ufd, cfg.button, pend > 0 ? 1 : 0, &held, physheld);
					}
					continue;
				}
				if (ev[i].type == EV_KEY && ev[i].code == cfg.button) {
					if (ev[i].value == 1) {
						physheld = 1;
						if (held) {
							swallowed = 1;
							continue;
						}
					} else if (ev[i].value == 0) {
						physheld = 0;
						if (held) {
							swallowed = 1;
							continue;
						}
					}
				}
				if (ev[i].type == EV_SYN && ev[i].code == SYN_REPORT) {
					if (swallowed && !hasnon) {
						swallowed = 0;
						continue;
					}
					swallowed = 0;
					hasnon = 0;
					out[nout++] = ev[i];
					writeall(ufd, out, nout * sizeof(out[0]));
					nout = 0;
					continue;
				}
				hasnon = 1;
				out[nout++] = ev[i];
			}
			if (nout > 0)
				writeall(ufd, out, nout * sizeof(out[0]));
		}

		if (active && ufd >= 0) {
			now = nowns();
			if (now >= nextns) {
				if (!held) {
					syncsynth(ufd, cfg.button, 1, &held, physheld);
					nextns = now + holdns;
				} else {
					syncsynth(ufd, cfg.button, 0, &held, physheld);
					nextns = now + (ivns - holdns);
				}
			}
		}
	}

	closedevs(&srcfd, &ufd, cfg.button, &held, &physheld);
	unlink(pfile);
	close(pfd);
	return 0;
}

static void
listdevices(void)
{
	struct dirent *e;
	DIR *d;
	char path[280], name[128];
	int fd, hside, hextra, found = 0;

	if (!(d = opendir("/dev/input"))) {
		perror("opendir /dev/input");
		return;
	}
	while ((e = readdir(d))) {
		if (strncmp(e->d_name, "event", 5))
			continue;
		snprintf(path, sizeof(path), "/dev/input/%s", e->d_name);
		if ((fd = open(path, O_RDONLY | O_NONBLOCK)) < 0)
			continue;
		if (ismouse(fd, BTN_SIDE, name, sizeof(name), &hside)) {
			unsigned char kb[(KEY_CNT + 7) / 8] = { 0 };

			if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(kb)), kb) < 0)
				memset(kb, 0, sizeof(kb));
			hextra = TESTBIT(kb, BTN_EXTRA) != 0;
			printf("%s  %s%s%s\n", path, name, hside ? " [side]" : "", hextra ? " [extra]" : "");
			found = 1;
		}
		close(fd);
	}
	closedir(d);
	if (!found)
		printf("no accessible mice found\n");
}

static void
usage(void)
{
	printf(
		"usage: distro-click <command> [options]\n\n"
		"commands:\n"
		"  set [opts]    save config and reload daemon\n"
		"    -b <btn>    trigger button (side|back|extra|forward|middle|left|right|code)\n"
		"    -k <btn>    click button to emit (default: left)\n"
		"    -i <ms>     click interval in ms, 5..60000 (default: 30)\n"
		"    -m <mode>   toggle | hold (default: toggle)\n"
		"    -d <dev>    /dev/input/eventN or auto (default: auto)\n"
		"  enable        enable and start background service\n"
		"  disable       stop and disable background service\n"
		"  status        show current config and daemon status\n"
		"  devices       list detected mice\n"
		"  daemon        run daemon in foreground\n"
	);
}

int
main(int argc, char **argv)
{
	Config cfg;
	char path[512];
	pid_t pid;
	int i, b, iv;

	if (argc < 2 || !strcmp(argv[1], "help") || !strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
		usage();
		return 0;
	}
	if (!strcmp(argv[1], "daemon"))
		return rundaemon();
	if (!strcmp(argv[1], "devices")) {
		listdevices();
		return 0;
	}
	if (!strcmp(argv[1], "status")) {
		cfgload(&cfg);
		cfgpath(path, sizeof(path));
		pid = daemonpid();
		printf("daemon:   %s", pid ? "running" : "stopped");
		if (pid)
			printf(" (pid %d)", (int)pid);
		printf("\nconfig:   %s\n", path);
		printf("trigger:  %s\n", btnname(cfg.trigger));
		printf("button:   %s\n", btnname(cfg.button));
		printf("interval: %d ms\n", cfg.interval);
		printf("mode:     %s\n", cfg.holdmode ? "hold" : "toggle");
		printf("device:   %s\n", cfg.device);
		return 0;
	}
	if (!strcmp(argv[1], "enable"))
		return system("systemctl --user enable --now distro-click.service") == 0 ? 0 : 1;
	if (!strcmp(argv[1], "disable"))
		return system("systemctl --user disable --now distro-click.service") == 0 ? 0 : 1;
	if (!strcmp(argv[1], "set")) {
		cfgload(&cfg);
		for (i = 2; i < argc; i++) {
			if (!strcmp(argv[i], "-b")) {
				if (i + 1 >= argc) {
					fprintf(stderr, "missing argument for -b\n");
					return 1;
				}
				if ((b = parsebtn(argv[++i])) < 0) {
					fprintf(stderr, "invalid trigger button: %s\n", argv[i]);
					return 1;
				}
				cfg.trigger = b;
			} else if (!strcmp(argv[i], "-k")) {
				if (i + 1 >= argc) {
					fprintf(stderr, "missing argument for -k\n");
					return 1;
				}
				if ((b = parsebtn(argv[++i])) < 0) {
					fprintf(stderr, "invalid click button: %s\n", argv[i]);
					return 1;
				}
				cfg.button = b;
			} else if (!strcmp(argv[i], "-i")) {
				if (i + 1 >= argc) {
					fprintf(stderr, "missing argument for -i\n");
					return 1;
				}
				if (parseint(argv[++i], 5, 60000, &iv) < 0) {
					fprintf(stderr, "interval must be 5..60000 ms\n");
					return 1;
				}
				cfg.interval = iv;
			} else if (!strcmp(argv[i], "-m")) {
				if (i + 1 >= argc) {
					fprintf(stderr, "missing argument for -m\n");
					return 1;
				}
				i++;
				if (!strcasecmp(argv[i], "toggle"))
					cfg.holdmode = 0;
				else if (!strcasecmp(argv[i], "hold"))
					cfg.holdmode = 1;
				else {
					fprintf(stderr, "mode must be toggle or hold\n");
					return 1;
				}
			} else if (!strcmp(argv[i], "-d")) {
				if (i + 1 >= argc) {
					fprintf(stderr, "missing argument for -d\n");
					return 1;
				}
				if (!validdevice(argv[++i])) {
					fprintf(stderr, "invalid device: %s\n", argv[i]);
					return 1;
				}
				snprintf(cfg.device, sizeof(cfg.device), "%s", argv[i]);
			} else {
				fprintf(stderr, "unknown option: %s\n", argv[i]);
				return 1;
			}
		}
		if (cfgsave(&cfg) < 0) {
			perror("save config");
			return 1;
		}
		if ((pid = daemonpid()) > 0)
			kill(pid, SIGHUP);
		return 0;
	}
	usage();
	return 1;
}
