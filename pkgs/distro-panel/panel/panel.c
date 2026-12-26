#include <X11/Xlib.h>
#include <X11/XKBlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <X11/Xft/Xft.h>
#include <X11/extensions/Xinerama.h>
#include <X11/extensions/XTest.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <pulse/pulseaudio.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "config.h"
#include "colors.h"

#define SINK "@DEFAULT_AUDIO_SINK@"
#define SOURCE "@DEFAULT_AUDIO_SOURCE@"
#define STR_(x) #x
#define STR(x) STR_(x)
#define ARRLEN(a) (sizeof(a) / sizeof((a)[0]))

#define MAXFONTS 16
#define MAXMISS 64
#define MAXLANGS 4
#define MAXCPUS 65
#define MAXNODES 8
#define MAXSTREAMS 12
#define MAXSTREAMIDS 16
#define MAXRAWSTREAMS 32
#define MAXDEVS 16
#define MAXPEAKSLOTS 48
#define MAXDISKS 20
#define MAXNETIFS 8
#define MAXCMDS 16

enum { CBg, CSel, CFg, CFgSel, CDim, CAccent, CHead, COk, CErr, CWarn, CMag, CLast };
enum { RTabs, RCal, RLang, RCaps, RIn, RMic, ROut, RVol, RApp };
#define RDev (RApp + MAXSTREAMS)
enum { PVitals, PSound, PDatesys, PDevices, PLast };
enum { CMD_VOL_NODE, CMD_MUTE_NODE, CMD_VOL_ID, CMD_MUTE_ID, CMD_SETDEF };

_Static_assert(ARRLEN(colors) == CLast, "colors size mismatch");
_Static_assert(ARRLEN(pagecols) == PLast, "pagecols size mismatch");

typedef struct {
	int x, y, w, h;
} Rect;

typedef struct {
	const char *node;
	float vol, peak;
	int muted, valid;
	Rect label, bar, val;
} Audio;

typedef struct {
	Rect row, prev, next;
} Picker;

typedef struct {
	Rect row, prev, next, item[PLast];
} Opts;

typedef struct {
	int id, def;
	char name[96];
} Node;

typedef struct {
	int id, ids[MAXSTREAMIDS], nids, capture, muted, valid;
	float vol, peak;
	char name[64];
	Rect label, bar, val;
} Stream;

typedef struct {
	char dev[64], name[64], size[16], fstype[16], target[160], mnt[128];
	int mounted, busy;
	Rect row, act;
} Device;

typedef struct {
	Node sinks[MAXNODES], sources[MAXNODES];
	Stream streams[MAXSTREAMS];
	Device devs[MAXDEVS];
	int nsinks, nsources, nstreams, ndevs;
	Audio sink, source;
	char gpuname[96], netname[128];
	int gpuutil, gpumemused, gpumemtotal, gputemp, gpuclock, gpuclockmax, aurpkgs;
} Poll;

typedef struct {
	int pwid, capture, active;
	uint32_t paidx;
	float peak;
	pa_stream *st;
} PeakSlot;

typedef struct {
	char label[64];
	double used, total;
} DiskInfo;

typedef struct {
	char iface[32];
	char addr[INET6_ADDRSTRLEN];
} NetIf;

typedef struct {
	int procs, threads;
	unsigned long long mt, ma, st, sf;
	DiskInfo disks[MAXDISKS];
	int ndisks;
	NetIf ifs[MAXNETIFS];
	int nifs;
	int valid;
} Vitals;

typedef struct {
	int kind;
	int id;
	int nids;
	int ids[MAXSTREAMS * MAXSTREAMIDS];
	char node[32];
	float vol;
	int muted;
} AudioCmd;

typedef struct {
	char dev[64];
	int unmount;
} DevJob;

static Display *dpy;
static Window root, win;
static int screen;
static Pixmap buf;
static GC gc;
static XftDraw *xd;
static XftFont *font;
static XftFont *fonts[MAXFONTS];
static int nfonts;
static FcPattern *fpat;
static FcChar32 fontmiss[MAXMISS];
static int nmiss, misspos;
static XftColor col[CLast];
static int W, H, cw, lh, pad, tshift, vcol;
static volatile sig_atomic_t running = 1;
static char pidpath[256], popuppath[256], username[64];
static int calmon, calyear;
static Audio sink = { .node = SINK }, source = { .node = SOURCE };
static Rect rprev, rnext, rcal;
static Opts otabs;
static Picker playout, pcase, psink, psource;
static char langs[MAXLANGS][8];
static int nlang, xkbev, kbgroup, kbcaps, hasxtest;
static int sel;
static unsigned long long cputotal[MAXCPUS], cpuidle[MAXCPUS];
static int cpupct[MAXCPUS], ncpu;
static int painting = 1, page = PDatesys, closing, replay, replayx, replayy;
static int monx, mony, monw, monh, bary, boty, bartop, rightx, winy, winx, winy_cur;
static int hx = -1, hy = -1, last_hover = -1;
static unsigned long long netrx, nettx;
static double nett, rxrate, txrate;
static struct utsname sysuname;
static int hasuname;
static Vitals vitals;

static Node sinks[MAXNODES], sources[MAXNODES];
static int nsinks, nsources;
static Stream streams[MAXSTREAMS];
static int nstreams;
static Device devs[MAXDEVS];
static int ndevs;
static char busydev[64], deverrdev[64], deverrmsg[96];
static time_t deverrts;
static Audio *dragaudio;
static int dragid = -1;
static char gpuname[96], netname[128];
static int gpuutil = -1, gpumemused, gpumemtotal, gputemp, gpuclock, gpuclockmax, aurpkgs = -1;

static Poll ready;
static pthread_mutex_t plock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pcond;
static pthread_t poller_th, dev_th, cmd_th;
static int poller_started, poller_stop, poll_page = PDatesys;
static int dev_running, dev_done, dev_changed;
static char p_deverrdev[64], p_deverrmsg[96];
static time_t p_deverrts;
static int pfd[2] = { -1, -1 }, mfd[2] = { -1, -1 }, sfd[2] = { -1, -1 };
static int fresh, kicked, regrab, shot, shotticks, handing;

static AudioCmd cmdq[MAXCMDS];
static int cmd_head, cmd_tail, cmd_count, cmd_busy, cmd_stop, cmd_started;
static pthread_mutex_t cmd_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cmd_cond = PTHREAD_COND_INITIALIZER;

static pa_threaded_mainloop *paml;
static pa_context *pactx;
static pa_stream *pasink, *pasrc;
static float sinkpeak, srcpeak;
static PeakSlot pslots[MAXPEAKSLOTS];
static int npslots, peakon;
static pthread_mutex_t mlock = PTHREAD_MUTEX_INITIALIZER;

static void place(int *x, int *y);
static void meterapply(void);
static int physical(const char *iface);
static void samplevitals(void);

static void pidunlink(const char *path);
static void publish(void);

static void
die(const char *msg)
{
	pidunlink(pidpath);
	fprintf(stderr, "distro-panel: %s\n", msg);
	exit(1);
}

static void
onsignal(int sig)
{
	int saved = errno;
	char b = 0;

	(void)sig;
	running = 0;
	if (sfd[1] >= 0) {
		ssize_t r = write(sfd[1], &b, 1);
		(void)r;
	}
	errno = saved;
}

static time_t
monosec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

static int
inrect(Rect r, int x, int y)
{
	return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static int
hovered(Rect r)
{
	return hx >= 0 && inrect(r, hx, hy);
}

static float
clampvol(float v)
{
	if (!isfinite(v) || v < 0.0f)
		return 0.0f;
	if (v > (float)VOLMAX)
		return (float)VOLMAX;
	return v;
}

static int
utf8dec(const char *s, FcChar32 *cp)
{
	unsigned char c0 = (unsigned char)s[0], c1, c2, c3;
	FcChar32 v;

	if (c0 < 0x80) {
		*cp = c0;
		return 1;
	}
	if ((c0 & 0xE0) == 0xC0) {
		c1 = (unsigned char)s[1];
		if ((c1 & 0xC0) == 0x80) {
			v = ((FcChar32)(c0 & 0x1F) << 6) | (c1 & 0x3F);
			if (v >= 0x80) {
				*cp = v;
				return 2;
			}
		}
	} else if ((c0 & 0xF0) == 0xE0) {
		c1 = (unsigned char)s[1];
		c2 = (unsigned char)s[2];
		if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80) {
			v = ((FcChar32)(c0 & 0x0F) << 12) | ((FcChar32)(c1 & 0x3F) << 6) | (c2 & 0x3F);
			if (v >= 0x800 && (v < 0xD800 || v > 0xDFFF)) {
				*cp = v;
				return 3;
			}
		}
	} else if ((c0 & 0xF8) == 0xF0) {
		c1 = (unsigned char)s[1];
		c2 = (unsigned char)s[2];
		c3 = (unsigned char)s[3];
		if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80 && (c3 & 0xC0) == 0x80) {
			v = ((FcChar32)(c0 & 0x07) << 18) | ((FcChar32)(c1 & 0x3F) << 12) |
			    ((FcChar32)(c2 & 0x3F) << 6) | (c3 & 0x3F);
			if (v >= 0x10000 && v <= 0x10FFFF) {
				*cp = v;
				return 4;
			}
		}
	}
	*cp = 0xFFFD;
	return 1;
}

static void
addfontmiss(FcChar32 cp)
{
	fontmiss[misspos] = cp;
	misspos = (misspos + 1) % MAXMISS;
	if (nmiss < MAXMISS)
		nmiss++;
}

static XftFont *
glyphfont(FcChar32 cp)
{
	FcPattern *pat, *match;
	FcCharSet *cs;
	FcResult res;
	XftFont *f;
	int i;

	for (i = 0; i < nfonts; i++)
		if (XftCharExists(dpy, fonts[i], cp))
			return fonts[i];
	for (i = 0; i < nmiss; i++)
		if (fontmiss[i] == cp)
			return font;
	if (!fpat || nfonts >= MAXFONTS)
		return font;
	pat = FcPatternDuplicate(fpat);
	if (!pat)
		return font;
	cs = FcCharSetCreate();
	if (!cs) {
		FcPatternDestroy(pat);
		return font;
	}
	FcCharSetAddChar(cs, cp);
	FcPatternAddCharSet(pat, FC_CHARSET, cs);
	FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
	FcConfigSubstitute(NULL, pat, FcMatchPattern);
	FcDefaultSubstitute(pat);
	match = XftFontMatch(dpy, screen, pat, &res);
	FcCharSetDestroy(cs);
	FcPatternDestroy(pat);
	if (!match) {
		addfontmiss(cp);
		return font;
	}
	f = XftFontOpenPattern(dpy, match);
	if (!f) {
		FcPatternDestroy(match);
		addfontmiss(cp);
		return font;
	}
	if (XftCharExists(dpy, f, cp)) {
		fonts[nfonts++] = f;
		return f;
	}
	XftFontClose(dpy, f);
	addfontmiss(cp);
	return font;
}

static int
textw(const char *s)
{
	XGlyphInfo ext;
	XftFont *cur = NULL, *f;
	const char *p = s, *run = s;
	FcChar32 cp;
	int w = 0, len;

	while (*p) {
		len = utf8dec(p, &cp);
		f = glyphfont(cp);
		if (cur && f != cur) {
			XftTextExtentsUtf8(dpy, cur, (const FcChar8 *)run, (int)(p - run), &ext);
			w += ext.xOff;
			run = p;
		}
		cur = f;
		p += len;
	}
	if (cur && p > run) {
		XftTextExtentsUtf8(dpy, cur, (const FcChar8 *)run, (int)(p - run), &ext);
		w += ext.xOff;
	}
	return w;
}

static void
text(int x, int y, int c, const char *s)
{
	XGlyphInfo ext;
	XftFont *cur = NULL, *f;
	const char *p = s, *run = s;
	FcChar32 cp;
	int fh = font->ascent + font->descent;
	int by = y + (lh - fh) / 2 + font->ascent - tshift, len;

	if (!painting)
		return;
	while (*p) {
		len = utf8dec(p, &cp);
		f = glyphfont(cp);
		if (cur && f != cur) {
			XftDrawStringUtf8(xd, &col[c], cur, x, by, (const FcChar8 *)run, (int)(p - run));
			XftTextExtentsUtf8(dpy, cur, (const FcChar8 *)run, (int)(p - run), &ext);
			x += ext.xOff;
			run = p;
		}
		cur = f;
		p += len;
	}
	if (cur && p > run)
		XftDrawStringUtf8(xd, &col[c], cur, x, by, (const FcChar8 *)run, (int)(p - run));
}

static void
textr(int xr, int y, int c, const char *s)
{
	text(xr - textw(s), y, c, s);
}

static void
fill(int x, int y, int w, int h, int c)
{
	if (!painting || w <= 0 || h <= 0)
		return;
	XftDrawRect(xd, &col[c], x, y, (unsigned int)w, (unsigned int)h);
}

static size_t
utf8nth(const char *s, size_t n)
{
	size_t i = 0, c = 0;

	while (s[i] && c < n) {
		FcChar32 cp;
		i += (size_t)utf8dec(s + i, &cp);
		c++;
	}
	return i;
}

static void
fit(char *s, size_t cap, int maxw)
{
	size_t n, lo, hi, ncp = 0, off = 0, b;
	int ew;

	if (!cap)
		return;
	if (maxw <= 0) {
		s[0] = '\0';
		return;
	}
	if (textw(s) <= maxw)
		return;
	ew = textw("…");
	if (cap < 4 || maxw < ew) {
		s[0] = '\0';
		return;
	}
	n = strlen(s);
	while (off < n) {
		FcChar32 cp;
		size_t step = (size_t)utf8dec(s + off, &cp);
		if (off + step + 3 >= cap)
			break;
		off += step;
		ncp++;
	}
	lo = 0;
	hi = ncp;
	while (lo < hi) {
		size_t mid = lo + (hi - lo + 1) / 2;
		char saved;
		int w;

		b = utf8nth(s, mid);
		saved = s[b];
		s[b] = '\0';
		w = textw(s);
		s[b] = saved;
		if (w + ew <= maxw)
			lo = mid;
		else
			hi = mid - 1;
	}
	b = utf8nth(s, lo);
	if (b + 3 < cap)
		memcpy(s + b, "…", 4);
	else
		s[0] = '\0';
}

static FILE *
spawnpipe(char *const argv[], pid_t *pidp, int merge_err)
{
	int fds[2];
	posix_spawn_file_actions_t fa;
	pid_t pid;
	FILE *fp;

	if (pipe2(fds, O_CLOEXEC) < 0)
		return NULL;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
	if (merge_err)
		posix_spawn_file_actions_adddup2(&fa, fds[1], 2);
	else
		posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addclose(&fa, fds[0]);
	if (fds[1] != 1 && (!merge_err || fds[1] != 2))
		posix_spawn_file_actions_addclose(&fa, fds[1]);
	if (posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ) != 0) {
		posix_spawn_file_actions_destroy(&fa);
		close(fds[0]);
		close(fds[1]);
		return NULL;
	}
	posix_spawn_file_actions_destroy(&fa);
	close(fds[1]);
	if (!(fp = fdopen(fds[0], "r"))) {
		int st;
		close(fds[0]);
		while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
			;
		return NULL;
	}
	*pidp = pid;
	return fp;
}

static int
closepipe(FILE *fp, pid_t pid)
{
	int st = 0;

	fclose(fp);
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int
spawnwait(char *const argv[])
{
	posix_spawn_file_actions_t fa;
	pid_t pid;
	int st = 0;

	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	if (posix_spawnp(&pid, argv[0], &fa, NULL, argv, environ) != 0) {
		posix_spawn_file_actions_destroy(&fa);
		return -1;
	}
	posix_spawn_file_actions_destroy(&fa);
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void
cleanstr(char *s, const char *const *junk, size_t njunk)
{
	char *q;
	size_t i, k;

	for (i = 0; i < njunk; i++)
		while ((q = strstr(s, junk[i])))
			memmove(q, q + strlen(junk[i]), strlen(q + strlen(junk[i])) + 1);
	for (q = s, k = 0; *q; q++)
		if (*q != ' ' || (k && s[k - 1] != ' '))
			s[k++] = *q;
	while (k && s[k - 1] == ' ')
		k--;
	s[k] = '\0';
}

static int
volread(const char *node, float *vol, int *muted)
{
	char *argv[] = { "wpctl", "get-volume", (char *)node, NULL };
	char line[256];
	FILE *fp;
	pid_t pid;
	float v = 0;
	int ok = 0;

	if (!(fp = spawnpipe(argv, &pid, 0)))
		return 0;
	if (fgets(line, sizeof(line), fp) && sscanf(line, "Volume: %f", &v) == 1 && isfinite(v)) {
		*vol = clampvol(v);
		*muted = strstr(line, "MUTED") != NULL;
		ok = 1;
	}
	closepipe(fp, pid);
	return ok;
}

static void
audioread(Audio *a)
{
	a->valid = volread(a->node, &a->vol, &a->muted);
}

static int
inspectval(const char *line, const char *key, char *dst, size_t n)
{
	char pat[48];
	const char *p, *q;
	size_t len;

	snprintf(pat, sizeof(pat), "%s = \"", key);
	if (!(p = strstr(line, pat)))
		return 0;
	p += strlen(pat);
	if (!(q = strrchr(p, '"')) || q < p)
		return 0;
	len = (size_t)(q - p);
	if (len >= n)
		len = n - 1;
	memcpy(dst, p, len);
	dst[len] = '\0';
	while (len > 0 && (dst[len - 1] == ' ' || dst[len - 1] == '\t'))
		dst[--len] = '\0';
	return len > 0;
}

static int
genericname(const char *s)
{
	static const char *const exact[] = {
		"audio", "stream", "input", "output", "sdl application",
		"wine", "wine-preloader", "wine64-preloader", "unknown",
	};
	static const char *const prefix[] = {
		"audiostream", "audio stream", "playback", "record",
		"playstream", "recstream", "capture", "alsa ",
	};
	size_t i;

	if (!s[0])
		return 1;
	for (i = 0; i < ARRLEN(exact); i++)
		if (!strcasecmp(s, exact[i]))
			return 1;
	for (i = 0; i < ARRLEN(prefix); i++)
		if (!strncasecmp(s, prefix[i], strlen(prefix[i])))
			return 1;
	return 0;
}

static void
medianame(Stream *st)
{
	char idbuf[16], line[512], media[96] = "", app[96] = "", bin[96] = "", desc[96] = "";
	char *argv[] = { "wpctl", "inspect", idbuf, NULL };
	const char *pick = NULL, *slash;
	size_t len;
	FILE *fp;
	pid_t pid;

	snprintf(idbuf, sizeof(idbuf), "%d", st->id);
	if (!(fp = spawnpipe(argv, &pid, 0)))
		return;
	while (fgets(line, sizeof(line), fp)) {
		inspectval(line, "media.name", media, sizeof(media));
		inspectval(line, "application.name", app, sizeof(app));
		inspectval(line, "application.process.binary", bin, sizeof(bin));
		inspectval(line, "node.description", desc, sizeof(desc));
	}
	closepipe(fp, pid);
	if (bin[0]) {
		if ((slash = strrchr(bin, '/')))
			memmove(bin, slash + 1, strlen(slash + 1) + 1);
		len = strlen(bin);
		if (len > 4 && !strcasecmp(bin + len - 4, ".exe"))
			bin[len - 4] = '\0';
	}
	if (!genericname(media))
		pick = media;
	else if (!genericname(app))
		pick = app;
	else if (!genericname(bin))
		pick = bin;
	else if (!genericname(desc))
		pick = desc;
	if (pick)
		snprintf(st->name, sizeof(st->name), "%s", pick);
}

static void
audiostatus(Poll *d)
{
	char *argv[] = { "wpctl", "status", NULL };
	char line[512], *p, *q, *e;
	FILE *fp;
	pid_t pid;
	Stream raw[MAXRAWSTREAMS];
	int nraw = 0, active[MAXRAWSTREAMS] = { 0 }, section = 0, inaudio = 0, indent, top = -1, i, j, k, skip = 0;
	Node *n;

	d->nsinks = d->nsources = d->nstreams = 0;
	if (!(fp = spawnpipe(argv, &pid, 0)))
		return;
	while (fgets(line, sizeof(line), fp)) {
		if (!strncmp(line, "Audio", 5)) {
			inaudio = 1;
			continue;
		}
		if (inaudio && (line[0] >= 'A' && line[0] <= 'Z'))
			break;
		if (!inaudio)
			continue;
		if (strstr(line, "Sinks:")) {
			section = 1;
			continue;
		} else if (strstr(line, "Sources:")) {
			section = 2;
			continue;
		} else if (strstr(line, "Streams:")) {
			section = 3;
			top = -1;
			skip = 0;
			continue;
		} else if (strstr(line, "Devices:") || strstr(line, "Filters:")) {
			section = 0;
			continue;
		}
		if (!section)
			continue;
		for (p = line; *p && !(*p >= '0' && *p <= '9'); p++)
			;
		if (!*p || !(q = strstr(p, ". ")))
			continue;
		indent = (int)(p - line);
		for (e = line; e < p; e++)
			if (*e == '*')
				break;
		if (section == 3) {
			if (top >= 0 && indent > top) {
				if (!skip && nraw) {
					if (strstr(q, " < "))
						raw[nraw - 1].capture = 1;
					if (strstr(q, "[active]") || strstr(q, "[paused]"))
						active[nraw - 1] = 1;
				}
				continue;
			}
			top = indent;
			skip = 0;
			q += 2;
			while (*q == ' ')
				q++;
			if (!strncmp(q, "distro-panel", 12)) {
				skip = 1;
				continue;
			}
			if (nraw >= MAXRAWSTREAMS) {
				skip = 1;
				continue;
			}
			memset(&raw[nraw], 0, sizeof(raw[nraw]));
			raw[nraw].id = atoi(p);
			raw[nraw].ids[0] = raw[nraw].id;
			raw[nraw].nids = 1;
			active[nraw] = 0;
			snprintf(raw[nraw].name, sizeof(raw[nraw].name), "%s", q);
			for (i = (int)strlen(raw[nraw].name) - 1; i >= 0 && (raw[nraw].name[i] == ' ' || raw[nraw].name[i] == '\n'); i--)
				raw[nraw].name[i] = '\0';
			nraw++;
			continue;
		}
		if (section == 1 && d->nsinks < MAXNODES)
			n = &d->sinks[d->nsinks++];
		else if (section == 2 && d->nsources < MAXNODES)
			n = &d->sources[d->nsources++];
		else
			continue;
		memset(n, 0, sizeof(*n));
		n->id = atoi(p);
		n->def = e < p;
		q += 2;
		while (*q == ' ')
			q++;
		if ((e = strstr(q, "[vol:")))
			*e = '\0';
		snprintf(n->name, sizeof(n->name), "%s", q);
		for (i = (int)strlen(n->name) - 1; i >= 0 && (n->name[i] == ' ' || n->name[i] == '\n'); i--)
			n->name[i] = '\0';
	}
	closepipe(fp, pid);
	for (i = 0, j = 0; i < nraw; i++) {
		if (!active[i])
			continue;
		if (j != i)
			raw[j] = raw[i];
		j++;
	}
	nraw = j;
	for (i = 0; i < nraw; i++) {
		char id[16];

		medianame(&raw[i]);
		snprintf(id, sizeof(id), "%d", raw[i].id);
		raw[i].valid = volread(id, &raw[i].vol, &raw[i].muted);
	}
	for (k = 0; k < 2; k++) {
		for (i = 0; i < nraw; i++) {
			if (raw[i].capture != k)
				continue;
			for (j = 0; j < d->nstreams; j++)
				if (d->streams[j].capture == raw[i].capture && !strcmp(d->streams[j].name, raw[i].name))
					break;
			if (j < d->nstreams) {
				Stream *dst = &d->streams[j];

				if (dst->nids < MAXSTREAMIDS)
					dst->ids[dst->nids++] = raw[i].id;
				if (raw[i].valid) {
					if (!dst->valid) {
						dst->vol = raw[i].vol;
						dst->muted = raw[i].muted;
						dst->valid = 1;
					} else if (dst->muted && !raw[i].muted) {
						dst->vol = raw[i].vol;
						dst->muted = 0;
					} else if (!dst->muted && raw[i].muted) {
						;
					} else if (raw[i].vol > dst->vol) {
						dst->vol = raw[i].vol;
					}
				}
			} else if (d->nstreams < MAXSTREAMS) {
				d->streams[d->nstreams++] = raw[i];
			}
		}
	}
}

static void
gpuread(Poll *d)
{
	char *argv[] = {
		"nvidia-smi",
		"--query-gpu=name,utilization.gpu,memory.used,memory.total,temperature.gpu,clocks.gr,clocks.max.gr",
		"--format=csv,noheader,nounits",
		NULL
	};
	char line[256], name[96];
	int util = 0, used = 0, total = 0, clock = 0, clockmax = 0;
	float temp = 0;
	FILE *fp;
	pid_t pid;

	d->gpuname[0] = '\0';
	d->gpuutil = -1;
	if (access("/usr/bin/nvidia-smi", X_OK))
		return;
	if (!(fp = spawnpipe(argv, &pid, 0)))
		return;
	if (fgets(line, sizeof(line), fp) &&
	    sscanf(line, "%95[^,], %d, %d, %d, %f, %d, %d", name, &util, &used, &total, &temp, &clock, &clockmax) == 7) {
		snprintf(d->gpuname, sizeof(d->gpuname), "%s", name);
		d->gpuutil = util;
		d->gpuclock = clock;
		d->gpuclockmax = clockmax;
		d->gpumemused = used;
		d->gpumemtotal = total;
		d->gputemp = (int)(temp + 0.5f);
	}
	closepipe(fp, pid);
}

static void
unescape(char *dst, size_t n, const char *s)
{
	size_t i = 0;
	unsigned v;

	while (*s && i + 1 < n) {
		if (s[0] == '\\' && s[1] == 'x' && isxdigit((unsigned char)s[2]) && isxdigit((unsigned char)s[3])) {
			sscanf(s + 2, "%2x", &v);
			dst[i++] = (char)v;
			s += 4;
		} else {
			dst[i++] = *s++;
		}
	}
	dst[i] = '\0';
}

static int
syspart(const char *pt)
{
	static const char *const skip[] = {
		"c12a7328-f81f-11d2-ba4b-00a0c93ec93b",
		"e3c9e316-0b5c-4db8-817d-f92df00215ae",
		"de94bba4-06d1-4240-a16a-bfd50179d6ac",
	};
	size_t i;

	for (i = 0; i < ARRLEN(skip); i++)
		if (!strcasecmp(pt, skip[i]))
			return 1;
	return 0;
}

static int
sysmount(const char *m)
{
	return !strcmp(m, "/") || !strcmp(m, "/boot") || !strcmp(m, "/boot/efi") ||
	       !strcmp(m, "/efi") || !strcmp(m, "/home") || !strcmp(m, "[SWAP]");
}

static void
devread(Poll *d)
{
	char *argv[] = { "lsblk", "-rnpo", "NAME,SIZE,FSTYPE,LABEL,UUID,MOUNTPOINT,PARTTYPE", NULL };
	char line[512], *f[7], *p, *q, lbl[64], mnt[128];
	const char *base, *id;
	FILE *fp;
	pid_t pid;
	int i;

	d->ndevs = 0;
	if (!(fp = spawnpipe(argv, &pid, 0)))
		return;
	while (fgets(line, sizeof(line), fp) && d->ndevs < MAXDEVS) {
		line[strcspn(line, "\n")] = '\0';
		p = line;
		for (i = 0; i < 6; i++) {
			f[i] = p;
			if ((q = strchr(p, ' '))) {
				*q = '\0';
				p = q + 1;
			} else {
				p += strlen(p);
			}
		}
		f[6] = p;
		if (!f[0][0] || !f[2][0] || !strcmp(f[2], "swap") ||
		    !strcmp(f[2], "linux_raid_member") || !strcmp(f[2], "LVM2_member") ||
		    syspart(f[6]))
			continue;
		unescape(lbl, sizeof(lbl), f[3]);
		unescape(mnt, sizeof(mnt), f[5]);
		if (mnt[0] && sysmount(mnt))
			continue;
		Device *dv = &d->devs[d->ndevs++];
		memset(dv, 0, sizeof(*dv));
		snprintf(dv->dev, sizeof(dv->dev), "%s", f[0]);
		base = strrchr(f[0], '/');
		base = base ? base + 1 : f[0];
		snprintf(dv->name, sizeof(dv->name), "%s", base);
		snprintf(dv->size, sizeof(dv->size), "%s", f[1]);
		snprintf(dv->fstype, sizeof(dv->fstype), "%s", f[2]);
		snprintf(dv->mnt, sizeof(dv->mnt), "%s", mnt);
		dv->mounted = mnt[0] != '\0';
		id = lbl[0] ? lbl : f[4][0] ? f[4] : base;
		snprintf(dv->target, sizeof(dv->target), "/run/media/%s/%.63s", username, id);
	}
	closepipe(fp, pid);
}

static void
readaur(Poll *d)
{
	char *argv[] = { "pacman", "-Qm", NULL };
	FILE *fp;
	pid_t pid;
	char line[256];
	int m = 0;

	if ((fp = spawnpipe(argv, &pid, 0))) {
		while (fgets(line, sizeof(line), fp))
			if (line[0] && line[0] != '\n')
				m++;
		closepipe(fp, pid);
	}
	d->aurpkgs = m;
}

static int
validbdf(const char *s)
{
	size_t n = strlen(s), i;
	int colons = 0, dots = 0;

	if (n < 7 || n > 16 || s[0] == '-')
		return 0;
	for (i = 0; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if (c == ':')
			colons++;
		else if (c == '.')
			dots++;
		else if (!isxdigit(c))
			return 0;
	}
	return (colons == 1 || colons == 2) && dots == 1;
}

static void
readnetname(Poll *d)
{
	static const char *const junk[] = { "Semiconductor Co., Ltd.", "Corporation", "Controller", "Inc." };
	char path[320], link[256], line[256], *slot, *p, *q;
	struct dirent *e;
	DIR *dir;
	FILE *fp;
	pid_t pid;
	ssize_t r;

	d->netname[0] = '\0';
	if (!(dir = opendir("/sys/class/net")))
		return;
	while ((e = readdir(dir))) {
		if (e->d_name[0] == '.' || !physical(e->d_name))
			continue;
		snprintf(path, sizeof(path), "/sys/class/net/%s/device", e->d_name);
		if ((r = readlink(path, link, sizeof(link) - 1)) <= 0)
			continue;
		link[r] = '\0';
		slot = strrchr(link, '/');
		slot = slot ? slot + 1 : link;
		if (!validbdf(slot))
			continue;
		{
			char *argv[] = { "lspci", "-s", slot, NULL };
			if ((fp = spawnpipe(argv, &pid, 0))) {
				if (fgets(line, sizeof(line), fp)) {
					line[strcspn(line, "\n")] = '\0';
					p = strstr(line, ": ");
					if (p && (q = strstr(p + 2, ": ")))
						p = q + 2;
					else if (p)
						p += 2;
					else
						p = line;
					if ((q = strstr(p, " (rev ")))
						*q = '\0';
					cleanstr(p, junk, ARRLEN(junk));
					snprintf(d->netname, sizeof(d->netname), "%.127s", p);
				}
				closepipe(fp, pid);
			}
		}
		if (d->netname[0])
			break;
	}
	closedir(dir);
}

static int
pollchanged(const Poll *a, const Poll *b, int p)
{
	if (p == PSound) {
		if (a->nsinks != b->nsinks || a->nsources != b->nsources || a->nstreams != b->nstreams)
			return 1;
		if (memcmp(&a->sink, &b->sink, sizeof(a->sink)) ||
		    memcmp(&a->source, &b->source, sizeof(a->source)))
			return 1;
		if (a->nsinks && memcmp(a->sinks, b->sinks, (size_t)a->nsinks * sizeof(Node)))
			return 1;
		if (a->nsources && memcmp(a->sources, b->sources, (size_t)a->nsources * sizeof(Node)))
			return 1;
		if (a->nstreams && memcmp(a->streams, b->streams, (size_t)a->nstreams * sizeof(Stream)))
			return 1;
		return 0;
	}
	if (p == PDevices) {
		if (a->ndevs != b->ndevs)
			return 1;
		return a->ndevs && memcmp(a->devs, b->devs, (size_t)a->ndevs * sizeof(Device)) != 0;
	}
	if (p == PVitals) {
		if (a->ndevs != b->ndevs || a->gpuutil != b->gpuutil ||
		    a->gpumemused != b->gpumemused || a->gpumemtotal != b->gpumemtotal ||
		    a->gputemp != b->gputemp || a->gpuclock != b->gpuclock ||
		    a->gpuclockmax != b->gpuclockmax || strcmp(a->gpuname, b->gpuname) ||
		    strcmp(a->netname, b->netname))
			return 1;
		return a->ndevs && memcmp(a->devs, b->devs, (size_t)a->ndevs * sizeof(Device)) != 0;
	}
	return a->aurpkgs != b->aurpkgs;
}

static void *
poller(void *arg)
{
	static Poll w;
	struct timespec ts;
	int gpun = 0, seeded_static = 0, seeded_audio = 0, seeded_devs = 0, seeded_gpu = 0;

	(void)arg;
	memset(&w, 0, sizeof(w));
	w.sink.node = SINK;
	w.source.node = SOURCE;
	w.gpuutil = -1;
	w.aurpkgs = -1;
	for (;;) {
		int p, stop, was_kicked, changed, wake;

		pthread_mutex_lock(&plock);
		if (!kicked && !poller_stop) {
			clock_gettime(CLOCK_MONOTONIC, &ts);
			ts.tv_sec += 1;
			pthread_cond_timedwait(&pcond, &plock, &ts);
		}
		was_kicked = kicked;
		kicked = 0;
		p = poll_page;
		stop = poller_stop;
		pthread_mutex_unlock(&plock);
		if (stop)
			break;
		if (!seeded_static) {
			readaur(&w);
			readnetname(&w);
			seeded_static = 1;
		}
		if (p == PSound || !seeded_audio) {
			audioread(&w.sink);
			audioread(&w.source);
			audiostatus(&w);
			seeded_audio = 1;
		}
		if (p == PDevices || p == PVitals || !seeded_devs) {
			devread(&w);
			seeded_devs = 1;
		}
		if ((p == PVitals && (gpun++ % 2 == 0)) || !seeded_gpu) {
			gpuread(&w);
			seeded_gpu = 1;
		}
		pthread_mutex_lock(&plock);
		if (poller_stop) {
			pthread_mutex_unlock(&plock);
			break;
		}
		changed = memcmp(&w, &ready, sizeof(w)) != 0;
		wake = was_kicked || pollchanged(&w, &ready, poll_page) || dev_changed;
		if (changed || was_kicked) {
			ready = w;
			fresh = 1;
		}
		pthread_mutex_unlock(&plock);
		if (wake) {
			char b = 0;
			ssize_t r = write(pfd[1], &b, 1);
			(void)r;
		}
	}
	return NULL;
}

static void
kick(void)
{
	pthread_mutex_lock(&plock);
	kicked = 1;
	pthread_cond_signal(&pcond);
	pthread_mutex_unlock(&plock);
}

static void
cmdenqueue(const AudioCmd *c)
{
	int i;

	pthread_mutex_lock(&cmd_lock);
	if (c->kind == CMD_VOL_NODE) {
		for (i = cmd_count - 1; i >= 0; i--) {
			int idx = (cmd_head + i) % MAXCMDS;
			if (cmdq[idx].kind == CMD_VOL_NODE && !strcmp(cmdq[idx].node, c->node)) {
				cmdq[idx].vol = c->vol;
				pthread_cond_signal(&cmd_cond);
				pthread_mutex_unlock(&cmd_lock);
				return;
			}
			if (cmdq[idx].kind == CMD_MUTE_NODE && !strcmp(cmdq[idx].node, c->node))
				break;
			if (cmdq[idx].kind == CMD_SETDEF)
				break;
		}
	} else if (c->kind == CMD_VOL_ID) {
		for (i = cmd_count - 1; i >= 0; i--) {
			int idx = (cmd_head + i) % MAXCMDS;
			if (cmdq[idx].kind == CMD_VOL_ID && cmdq[idx].id == c->id) {
				cmdq[idx] = *c;
				pthread_cond_signal(&cmd_cond);
				pthread_mutex_unlock(&cmd_lock);
				return;
			}
			if ((cmdq[idx].kind == CMD_MUTE_ID && cmdq[idx].id == c->id) ||
			    cmdq[idx].kind == CMD_SETDEF)
				break;
		}
	}
	if (cmd_count == MAXCMDS) {
		cmd_head = (cmd_head + 1) % MAXCMDS;
		cmd_count--;
	}
	cmdq[cmd_tail] = *c;
	cmd_tail = (cmd_tail + 1) % MAXCMDS;
	cmd_count++;
	pthread_cond_signal(&cmd_cond);
	pthread_mutex_unlock(&cmd_lock);
}

static void *
cmdworker(void *arg)
{
	(void)arg;
	for (;;) {
		AudioCmd c;
		char vbuf[16], idbuf[16];
		int k, done = 0;

		pthread_mutex_lock(&cmd_lock);
		while (!cmd_count && !cmd_stop)
			pthread_cond_wait(&cmd_cond, &cmd_lock);
		if (!cmd_count && cmd_stop) {
			pthread_mutex_unlock(&cmd_lock);
			break;
		}
		c = cmdq[cmd_head];
		cmd_head = (cmd_head + 1) % MAXCMDS;
		cmd_count--;
		cmd_busy = 1;
		pthread_mutex_unlock(&cmd_lock);

		switch (c.kind) {
		case CMD_VOL_NODE: {
			char *argv[] = { "wpctl", "set-volume", "-l", STR(VOLMAX), c.node, vbuf, NULL };
			snprintf(vbuf, sizeof(vbuf), "%.2f", c.vol);
			spawnwait(argv);
			break;
		}
		case CMD_MUTE_NODE: {
			char *argv[] = { "wpctl", "set-mute", c.node, c.muted ? "1" : "0", NULL };
			spawnwait(argv);
			break;
		}
		case CMD_VOL_ID:
			snprintf(vbuf, sizeof(vbuf), "%.2f", c.vol);
			for (k = 0; k < c.nids; k++) {
				char *argv[] = { "wpctl", "set-volume", "-l", STR(VOLMAX), idbuf, vbuf, NULL };
				snprintf(idbuf, sizeof(idbuf), "%d", c.ids[k]);
				spawnwait(argv);
			}
			break;
		case CMD_MUTE_ID:
			for (k = 0; k < c.nids; k++) {
				char *argv[] = { "wpctl", "set-mute", idbuf, c.muted ? "1" : "0", NULL };
				snprintf(idbuf, sizeof(idbuf), "%d", c.ids[k]);
				spawnwait(argv);
			}
			break;
		case CMD_SETDEF: {
			char *argv[] = { "wpctl", "set-default", idbuf, NULL };
			snprintf(idbuf, sizeof(idbuf), "%d", c.id);
			spawnwait(argv);
			for (k = 0; k < c.nids; k++) {
				char *a1[] = { "pw-metadata", "-d", idbuf, "target.object", NULL };
				char *a2[] = { "pw-metadata", "-d", idbuf, "target.node", NULL };
				snprintf(idbuf, sizeof(idbuf), "%d", c.ids[k]);
				spawnwait(a1);
				spawnwait(a2);
			}
			break;
		}
		}

		pthread_mutex_lock(&cmd_lock);
		if (!cmd_count) {
			cmd_busy = 0;
			done = !cmd_stop;
		}
		pthread_mutex_unlock(&cmd_lock);
		if (done)
			kick();
	}
	return NULL;
}

static void
paclosestream(pa_stream **sp)
{
	pa_stream *s = *sp;

	if (!s)
		return;
	*sp = NULL;
	pa_stream_set_read_callback(s, NULL, NULL);
	pa_stream_set_state_callback(s, NULL, NULL);
	pa_stream_disconnect(s);
	pa_stream_unref(s);
}

static void
pareadcb(pa_stream *s, size_t nbytes, void *ud)
{
	const void *data = NULL;
	size_t len = 0;
	float *dst = ud, v = 0, old, cur, diff;

	(void)nbytes;
	if (pa_stream_peek(s, &data, &len) < 0)
		return;
	if (data && len >= sizeof(float)) {
		const float *samples = data;
		size_t i, count = len / sizeof(float);

		for (i = 0; i < count; i++) {
			float x = samples[i];

			if (!isfinite(x))
				continue;
			if (x < 0)
				x = -x;
			if (x > 1.0f)
				x = 1.0f;
			if (x > v)
				v = x;
		}
	}
	if (len > 0)
		pa_stream_drop(s);
	pthread_mutex_lock(&mlock);
	old = isfinite(*dst) ? *dst : 0.0f;
	cur = v >= old ? v : old * 0.65f + v * 0.35f;
	if (!isfinite(cur) || cur < 0.0002f)
		cur = 0.0f;
	*dst = cur;
	pthread_mutex_unlock(&mlock);
	diff = cur - old;
	if (diff < 0)
		diff = -diff;
	if (diff > 0.0005f || ((old > 0) != (cur > 0))) {
		char b = 0;
		ssize_t r = write(mfd[1], &b, 1);
		(void)r;
	}
}

static void
pastreamstatecb(pa_stream *s, void *ud)
{
	pa_stream_state_t st = pa_stream_get_state(s);
	float *dst = ud;
	int i, wake = 0;

	if (st != PA_STREAM_FAILED && st != PA_STREAM_TERMINATED)
		return;
	pthread_mutex_lock(&mlock);
	if (dst && *dst > 0) {
		*dst = 0;
		wake = 1;
	}
	if (pasink == s) {
		pasink = NULL;
	} else if (pasrc == s) {
		pasrc = NULL;
	} else {
		for (i = 0; i < npslots; i++) {
			if (pslots[i].st == s) {
				pslots[i].st = NULL;
				pslots[i].active = 0;
				pslots[i].pwid = 0;
				pslots[i].paidx = PA_INVALID_INDEX;
				pslots[i].peak = 0;
				break;
			}
		}
	}
	pthread_mutex_unlock(&mlock);
	pa_stream_set_read_callback(s, NULL, NULL);
	pa_stream_set_state_callback(s, NULL, NULL);
	pa_stream_unref(s);
	if (wake) {
		char b = 0;
		ssize_t r = write(mfd[1], &b, 1);
		(void)r;
	}
}

static pa_stream *
paopenmon(pa_context *c, const char *dev, uint32_t monidx, float *dst)
{
	static const pa_sample_spec ss = { PA_SAMPLE_FLOAT32, 25, 1 };
	pa_buffer_attr attr = { (uint32_t)-1, (uint32_t)-1, (uint32_t)-1, (uint32_t)-1, sizeof(float) };
	pa_stream_flags_t flags = PA_STREAM_PEAK_DETECT | PA_STREAM_ADJUST_LATENCY | PA_STREAM_DONT_INHIBIT_AUTO_SUSPEND;
	pa_stream *s;

	if (!(s = pa_stream_new(c, "distro-panel-peak", &ss, NULL)))
		return NULL;
	if (monidx != PA_INVALID_INDEX)
		pa_stream_set_monitor_stream(s, monidx);
	pa_stream_set_read_callback(s, pareadcb, dst);
	pa_stream_set_state_callback(s, pastreamstatecb, dst);
	if (pa_stream_connect_record(s, dev, &attr, flags) < 0) {
		pa_stream_set_read_callback(s, NULL, NULL);
		pa_stream_set_state_callback(s, NULL, NULL);
		pa_stream_unref(s);
		return NULL;
	}
	return s;
}

static void
paslotclear(uint32_t paidx, int capture)
{
	pa_stream *old = NULL;
	int i, wake = 0;

	pthread_mutex_lock(&mlock);
	for (i = 0; i < npslots; i++) {
		if (pslots[i].active && pslots[i].capture == capture && pslots[i].paidx == paidx) {
			old = pslots[i].st;
			if (pslots[i].peak > 0 || (capture && srcpeak > 0))
				wake = 1;
			pslots[i].st = NULL;
			pslots[i].active = 0;
			pslots[i].pwid = 0;
			pslots[i].paidx = PA_INVALID_INDEX;
			pslots[i].peak = 0;
			break;
		}
	}
	pthread_mutex_unlock(&mlock);
	paclosestream(&old);
	if (wake) {
		char b = 0;
		ssize_t r = write(mfd[1], &b, 1);
		(void)r;
	}
}

static void
pasicb(pa_context *c, const pa_sink_input_info *info, int eol, void *ud)
{
	const char *oid;
	pa_stream *s;
	int pwid, i, slot = -1;

	(void)ud;
	if (eol || !info)
		return;
	if (info->corked) {
		paslotclear(info->index, 0);
		return;
	}
	oid = pa_proplist_gets(info->proplist, "object.id");
	if (!oid || (pwid = atoi(oid)) <= 0)
		return;
	pthread_mutex_lock(&mlock);
	for (i = 0; i < npslots; i++) {
		if (pslots[i].active && !pslots[i].capture && pslots[i].paidx == info->index) {
			pslots[i].pwid = pwid;
			if (pslots[i].st) {
				pthread_mutex_unlock(&mlock);
				return;
			}
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		for (i = 0; i < npslots; i++) {
			if (!pslots[i].active) {
				slot = i;
				break;
			}
		}
		if (slot < 0) {
			if (npslots >= MAXPEAKSLOTS) {
				pthread_mutex_unlock(&mlock);
				return;
			}
			slot = npslots;
		}
		pslots[slot].pwid = pwid;
		pslots[slot].capture = 0;
		pslots[slot].paidx = info->index;
		pslots[slot].peak = 0;
		pslots[slot].st = NULL;
		pslots[slot].active = 1;
		if (slot == npslots)
			npslots++;
	}
	pthread_mutex_unlock(&mlock);

	s = paopenmon(c, NULL, info->index, &pslots[slot].peak);

	pthread_mutex_lock(&mlock);
	if (s && pslots[slot].active && !pslots[slot].capture && pslots[slot].paidx == info->index) {
		pslots[slot].st = s;
		s = NULL;
	} else if (!s) {
		pslots[slot].active = 0;
		pslots[slot].pwid = 0;
		pslots[slot].paidx = PA_INVALID_INDEX;
		pslots[slot].peak = 0;
	}
	pthread_mutex_unlock(&mlock);
	if (s)
		paclosestream(&s);
}

static void
pasocb(pa_context *c, const pa_source_output_info *info, int eol, void *ud)
{
	const char *oid;
	int pwid, i, slot = -1;

	(void)c;
	(void)ud;
	if (eol || !info)
		return;
	if (info->corked) {
		paslotclear(info->index, 1);
		return;
	}
	oid = pa_proplist_gets(info->proplist, "object.id");
	if (!oid || (pwid = atoi(oid)) <= 0)
		return;
	pthread_mutex_lock(&mlock);
	for (i = 0; i < npslots; i++) {
		if (pslots[i].active && pslots[i].capture && pslots[i].paidx == info->index) {
			pslots[i].pwid = pwid;
			pthread_mutex_unlock(&mlock);
			return;
		}
	}
	for (i = 0; i < npslots; i++) {
		if (!pslots[i].active) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		if (npslots >= MAXPEAKSLOTS) {
			pthread_mutex_unlock(&mlock);
			return;
		}
		slot = npslots;
	}
	pslots[slot].pwid = pwid;
	pslots[slot].capture = 1;
	pslots[slot].paidx = info->index;
	pslots[slot].peak = 0;
	pslots[slot].st = NULL;
	pslots[slot].active = 1;
	if (slot == npslots)
		npslots++;
	pthread_mutex_unlock(&mlock);
}

static void
pasubcb(pa_context *c, pa_subscription_event_type_t t, uint32_t idx, void *ud)
{
	pa_subscription_event_type_t fac = t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
	pa_subscription_event_type_t op = t & PA_SUBSCRIPTION_EVENT_TYPE_MASK;

	(void)ud;
	if (fac == PA_SUBSCRIPTION_EVENT_SINK_INPUT) {
		if (op == PA_SUBSCRIPTION_EVENT_NEW || op == PA_SUBSCRIPTION_EVENT_CHANGE) {
			pa_operation *o = pa_context_get_sink_input_info(c, idx, pasicb, NULL);
			if (o)
				pa_operation_unref(o);
		} else if (op == PA_SUBSCRIPTION_EVENT_REMOVE) {
			paslotclear(idx, 0);
		}
	} else if (fac == PA_SUBSCRIPTION_EVENT_SOURCE_OUTPUT) {
		if (op == PA_SUBSCRIPTION_EVENT_NEW || op == PA_SUBSCRIPTION_EVENT_CHANGE) {
			pa_operation *o = pa_context_get_source_output_info(c, idx, pasocb, NULL);
			if (o)
				pa_operation_unref(o);
		} else if (op == PA_SUBSCRIPTION_EVENT_REMOVE) {
			paslotclear(idx, 1);
		}
	}
}

static void
pateardownstreams(void)
{
	pa_stream *to_close[MAXPEAKSLOTS + 2];
	int i, nc = 0;

	pthread_mutex_lock(&mlock);
	if (pasink) {
		to_close[nc++] = pasink;
		pasink = NULL;
	}
	if (pasrc) {
		to_close[nc++] = pasrc;
		pasrc = NULL;
	}
	for (i = 0; i < npslots; i++) {
		if (pslots[i].st)
			to_close[nc++] = pslots[i].st;
	}
	npslots = 0;
	sinkpeak = srcpeak = 0;
	memset(pslots, 0, sizeof(pslots));
	pthread_mutex_unlock(&mlock);
	for (i = 0; i < nc; i++)
		paclosestream(&to_close[i]);
}

static void
pastatecb(pa_context *c, void *ud)
{
	pa_context_state_t st = pa_context_get_state(c);
	pa_operation *o;

	(void)ud;
	if (st == PA_CONTEXT_FAILED || st == PA_CONTEXT_TERMINATED) {
		char b = 0;
		pateardownstreams();
		ssize_t r = write(mfd[1], &b, 1);
		(void)r;
		return;
	}
	if (st != PA_CONTEXT_READY)
		return;
	if (!pasink) {
		pa_stream *s = paopenmon(c, "@DEFAULT_MONITOR@", PA_INVALID_INDEX, &sinkpeak);
		pthread_mutex_lock(&mlock);
		pasink = s;
		pthread_mutex_unlock(&mlock);
	}
	if (!pasrc) {
		pa_stream *s = paopenmon(c, "@DEFAULT_SOURCE@", PA_INVALID_INDEX, &srcpeak);
		pthread_mutex_lock(&mlock);
		pasrc = s;
		pthread_mutex_unlock(&mlock);
	}
	pa_context_set_subscribe_callback(c, pasubcb, NULL);
	if ((o = pa_context_subscribe(c, PA_SUBSCRIPTION_MASK_SINK_INPUT | PA_SUBSCRIPTION_MASK_SOURCE_OUTPUT, NULL, NULL)))
		pa_operation_unref(o);
	if ((o = pa_context_get_sink_input_info_list(c, pasicb, NULL)))
		pa_operation_unref(o);
	if ((o = pa_context_get_source_output_info_list(c, pasocb, NULL)))
		pa_operation_unref(o);
}

static void
meterstart(void)
{
	pa_mainloop_api *api;

	if (peakon)
		return;
	if (!(paml = pa_threaded_mainloop_new()))
		return;
	api = pa_threaded_mainloop_get_api(paml);
	if (!(pactx = pa_context_new(api, "distro-panel"))) {
		pa_threaded_mainloop_free(paml);
		paml = NULL;
		return;
	}
	pa_context_set_state_callback(pactx, pastatecb, NULL);
	if (pa_context_connect(pactx, NULL, PA_CONTEXT_NOFAIL, NULL) < 0) {
		pa_context_set_state_callback(pactx, NULL, NULL);
		pa_context_unref(pactx);
		pa_threaded_mainloop_free(paml);
		pactx = NULL;
		paml = NULL;
		return;
	}
	if (pa_threaded_mainloop_start(paml) < 0) {
		pa_context_set_state_callback(pactx, NULL, NULL);
		pa_context_disconnect(pactx);
		pa_context_unref(pactx);
		pa_threaded_mainloop_free(paml);
		pactx = NULL;
		paml = NULL;
		return;
	}
	peakon = 1;
}

static void
meterstop(void)
{
	int i;

	if (!peakon)
		return;
	peakon = 0;
	pa_threaded_mainloop_lock(paml);
	pateardownstreams();
	if (pactx) {
		pa_context_set_state_callback(pactx, NULL, NULL);
		pa_context_set_subscribe_callback(pactx, NULL, NULL);
		pa_context_disconnect(pactx);
		pa_context_unref(pactx);
		pactx = NULL;
	}
	pa_threaded_mainloop_unlock(paml);
	pa_threaded_mainloop_stop(paml);
	pa_threaded_mainloop_free(paml);
	paml = NULL;
	sink.peak = source.peak = 0;
	for (i = 0; i < nstreams; i++)
		streams[i].peak = 0;
}

static void
meterapply(void)
{
	char c[32];
	int i, j, k;

	while (read(mfd[0], c, sizeof(c)) > 0)
		;
	pthread_mutex_lock(&mlock);
	sink.peak = sinkpeak;
	source.peak = srcpeak;
	for (i = 0; i < nstreams; i++) {
		float pk = 0;

		for (k = 0; k < streams[i].nids; k++) {
			for (j = 0; j < npslots; j++) {
				if (!pslots[j].active || pslots[j].pwid != streams[i].ids[k])
					continue;
				if (streams[i].capture && pslots[j].capture) {
					if (srcpeak > pk)
						pk = srcpeak;
				} else if (!streams[i].capture && !pslots[j].capture && pslots[j].st && pslots[j].peak > pk) {
					pk = pslots[j].peak;
				}
			}
		}
		streams[i].peak = pk;
	}
	pthread_mutex_unlock(&mlock);
}

static void
publish(void)
{
	char c[16];
	int audio_locked, devs_changed = 0;

	while (read(pfd[0], c, sizeof(c)) > 0)
		;
	pthread_mutex_lock(&cmd_lock);
	audio_locked = dragaudio != NULL || dragid >= 0 || cmd_busy || cmd_count > 0;
	pthread_mutex_unlock(&cmd_lock);

	pthread_mutex_lock(&plock);
	if (dev_done && dev_running) {
		pthread_t th = dev_th;
		dev_done = 0;
		dev_running = 0;
		pthread_mutex_unlock(&plock);
		pthread_join(th, NULL);
		pthread_mutex_lock(&plock);
	}
	if (dev_changed) {
		dev_changed = 0;
		snprintf(deverrdev, sizeof(deverrdev), "%s", p_deverrdev);
		snprintf(deverrmsg, sizeof(deverrmsg), "%s", p_deverrmsg);
		deverrts = p_deverrts;
		devs_changed = 1;
	}
	if (fresh) {
		if (!audio_locked) {
			memcpy(sinks, ready.sinks, sizeof(sinks));
			memcpy(sources, ready.sources, sizeof(sources));
			memcpy(streams, ready.streams, sizeof(streams));
			nsinks = ready.nsinks;
			nsources = ready.nsources;
			nstreams = ready.nstreams;
			sink.vol = ready.sink.vol;
			sink.muted = ready.sink.muted;
			sink.valid = ready.sink.valid;
			source.vol = ready.source.vol;
			source.muted = ready.source.muted;
			source.valid = ready.source.valid;
			fresh = 0;
		}
		if (ndevs != ready.ndevs || (ndevs && memcmp(devs, ready.devs, (size_t)ndevs * sizeof(Device))))
			devs_changed = 1;
		memcpy(devs, ready.devs, sizeof(devs));
		ndevs = ready.ndevs;
		memcpy(gpuname, ready.gpuname, sizeof(gpuname));
		memcpy(netname, ready.netname, sizeof(netname));
		aurpkgs = ready.aurpkgs;
		gpuutil = ready.gpuutil;
		gpumemused = ready.gpumemused;
		gpumemtotal = ready.gpumemtotal;
		gputemp = ready.gputemp;
		gpuclock = ready.gpuclock;
		gpuclockmax = ready.gpuclockmax;
	}
	if (busydev[0]) {
		int i;

		for (i = 0; i < ndevs; i++)
			devs[i].busy = !strcmp(devs[i].dev, busydev);
	} else {
		int i;

		for (i = 0; i < ndevs; i++)
			devs[i].busy = 0;
	}
	pthread_mutex_unlock(&plock);
	if (devs_changed && page == PVitals)
		samplevitals();
	if (peakon)
		meterapply();
}

static void
cpusample(void)
{
	unsigned long long v[8], total, idle, dt, di;
	char line[256];
	FILE *fp;
	int k, n = 0;

	if (!(fp = fopen("/proc/stat", "r")))
		return;
	while (fgets(line, sizeof(line), fp) && !strncmp(line, "cpu", 3) && n < MAXCPUS) {
		memset(v, 0, sizeof(v));
		if (sscanf(line + strcspn(line, " "), "%llu %llu %llu %llu %llu %llu %llu %llu",
		           &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) < 4)
			continue;
		for (total = 0, k = 0; k < 8; k++)
			total += v[k];
		idle = v[3] + v[4];
		dt = total > cputotal[n] ? total - cputotal[n] : 0;
		di = idle >= cpuidle[n] ? idle - cpuidle[n] : 0;
		if (di > dt)
			di = dt;
		if (cputotal[n] && dt > 0) {
			int pct = (int)(100.0 * (1.0 - (double)di / (double)dt) + 0.5);
			cpupct[n] = pct < 0 ? 0 : pct > 100 ? 100 : pct;
		} else {
			cpupct[n] = -1;
		}
		cputotal[n] = total;
		cpuidle[n++] = idle;
	}
	ncpu = n > 0 ? n - 1 : 0;
	fclose(fp);
}

static int
physical(const char *iface)
{
	char path[512];

	snprintf(path, sizeof(path), "/sys/class/net/%s/device", iface);
	return access(path, F_OK) == 0;
}

static unsigned long long
netstat(const char *iface, const char *what)
{
	unsigned long long v = 0;
	char path[512];
	FILE *fp;

	snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/%s", iface, what);
	if ((fp = fopen(path, "r"))) {
		if (fscanf(fp, "%llu", &v) != 1)
			v = 0;
		fclose(fp);
	}
	return v;
}

static void
netsample(void)
{
	unsigned long long rx = 0, tx = 0;
	struct timespec ts;
	struct dirent *e;
	double t;
	DIR *d;

	if (!(d = opendir("/sys/class/net")))
		return;
	while ((e = readdir(d)))
		if (e->d_name[0] != '.' && physical(e->d_name)) {
			rx += netstat(e->d_name, "rx_bytes");
			tx += netstat(e->d_name, "tx_bytes");
		}
	closedir(d);
	clock_gettime(CLOCK_MONOTONIC, &ts);
	t = ts.tv_sec + ts.tv_nsec / 1e9;
	if (nett > 0 && t > nett && rx >= netrx && tx >= nettx) {
		rxrate = (rx - netrx) / (t - nett);
		txrate = (tx - nettx) / (t - nett);
	}
	netrx = rx;
	nettx = tx;
	nett = t;
}

static void
seed(void)
{
	const char *dir = getenv("XDG_RUNTIME_DIR");
	const char *base = (dir && *dir) ? dir : "/tmp";
	char path[256];
	double t;
	unsigned long long a, b;
	FILE *fp;

	snprintf(path, sizeof(path), "%s/sb-sys-cpu", base);
	if ((fp = fopen(path, "r"))) {
		if (fscanf(fp, "%lf %llu %llu", &t, &a, &b) == 3) {
			cputotal[0] = a;
			cpuidle[0] = b;
		}
		fclose(fp);
	}
	snprintf(path, sizeof(path), "%s/sb-sys-net", base);
	if ((fp = fopen(path, "r"))) {
		if (fscanf(fp, "%lf %llu %llu", &t, &a, &b) == 3) {
			nett = t;
			netrx = a;
			nettx = b;
		}
		fclose(fp);
	}
}

static int
processes(void)
{
	struct dirent *e;
	DIR *d;
	int n = 0;

	if (!(d = opendir("/proc")))
		return 0;
	while ((e = readdir(d)))
		if (e->d_name[0] >= '0' && e->d_name[0] <= '9')
			n++;
	closedir(d);
	return n;
}

static void
meminfo(unsigned long long *total, unsigned long long *avail, unsigned long long *swtotal, unsigned long long *swfree)
{
	unsigned long long val;
	char line[128];
	FILE *fp;

	*total = *avail = *swtotal = *swfree = 0;
	if (!(fp = fopen("/proc/meminfo", "r")))
		return;
	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "MemTotal: %llu kB", &val) == 1)
			*total = val * 1024;
		else if (sscanf(line, "MemAvailable: %llu kB", &val) == 1)
			*avail = val * 1024;
		else if (sscanf(line, "SwapTotal: %llu kB", &val) == 1)
			*swtotal = val * 1024;
		else if (sscanf(line, "SwapFree: %llu kB", &val) == 1)
			*swfree = val * 1024;
	}
	fclose(fp);
}

static void
adddisk(const char *mnt, const char *label, dev_t *seen, int *nseen)
{
	struct stat sb;
	struct statvfs fs;
	unsigned long long freeb;
	int j;

	if (vitals.ndisks >= MAXDISKS)
		return;
	if (stat(mnt, &sb) != 0)
		return;
	for (j = 0; j < *nseen; j++)
		if (seen[j] == sb.st_dev)
			return;
	if (statvfs(mnt, &fs) != 0 || !fs.f_blocks || !fs.f_frsize)
		return;
	if (*nseen < MAXDISKS)
		seen[(*nseen)++] = sb.st_dev;
	freeb = fs.f_bfree > fs.f_blocks ? fs.f_blocks : fs.f_bfree;
	snprintf(vitals.disks[vitals.ndisks].label, sizeof(vitals.disks[0].label), "%s", label);
	vitals.disks[vitals.ndisks].total = (double)fs.f_blocks * (double)fs.f_frsize;
	vitals.disks[vitals.ndisks].used = (double)(fs.f_blocks - freeb) * (double)fs.f_frsize;
	vitals.ndisks++;
}

static void
samplevitals(void)
{
	dev_t seen[MAXDISKS];
	int nseen = 0, k;
	struct ifaddrs *ifs, *i;
	FILE *fp;

	vitals.procs = processes();
	vitals.threads = 0;
	if ((fp = fopen("/proc/loadavg", "r"))) {
		if (fscanf(fp, "%*f %*f %*f %*d/%d", &vitals.threads) != 1)
			vitals.threads = 0;
		fclose(fp);
	}
	meminfo(&vitals.mt, &vitals.ma, &vitals.st, &vitals.sf);
	vitals.ndisks = 0;
	adddisk("/", "/", seen, &nseen);
	adddisk("/home", "/home", seen, &nseen);
	for (k = 0; k < ndevs; k++) {
		const char *base;

		if (!devs[k].mounted || !devs[k].mnt[0])
			continue;
		base = strrchr(devs[k].mnt, '/');
		base = (base && base[1]) ? base + 1 : devs[k].name;
		adddisk(devs[k].mnt, base, seen, &nseen);
	}
	vitals.nifs = 0;
	if (getifaddrs(&ifs) == 0) {
		for (i = ifs; i && vitals.nifs < MAXNETIFS; i = i->ifa_next) {
			if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !physical(i->ifa_name))
				continue;
			snprintf(vitals.ifs[vitals.nifs].iface, sizeof(vitals.ifs[0].iface), "%s", i->ifa_name);
			inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr,
			          vitals.ifs[vitals.nifs].addr, sizeof(vitals.ifs[0].addr));
			vitals.nifs++;
		}
		for (i = ifs; i && vitals.nifs < MAXNETIFS; i = i->ifa_next) {
			struct sockaddr_in6 *s6;
			int dup = 0;

			if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET6 || !physical(i->ifa_name))
				continue;
			s6 = (struct sockaddr_in6 *)i->ifa_addr;
			if (IN6_IS_ADDR_LINKLOCAL(&s6->sin6_addr))
				continue;
			for (k = 0; k < vitals.nifs; k++)
				if (!strcmp(vitals.ifs[k].iface, i->ifa_name))
					dup = 1;
			if (dup)
				continue;
			snprintf(vitals.ifs[vitals.nifs].iface, sizeof(vitals.ifs[0].iface), "%s", i->ifa_name);
			inet_ntop(AF_INET6, &s6->sin6_addr, vitals.ifs[vitals.nifs].addr, sizeof(vitals.ifs[0].addr));
			vitals.nifs++;
		}
		for (i = ifs; i && vitals.nifs < MAXNETIFS; i = i->ifa_next) {
			struct sockaddr_in6 *s6;
			int dup = 0;

			if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET6 || !physical(i->ifa_name))
				continue;
			s6 = (struct sockaddr_in6 *)i->ifa_addr;
			for (k = 0; k < vitals.nifs; k++)
				if (!strcmp(vitals.ifs[k].iface, i->ifa_name))
					dup = 1;
			if (dup)
				continue;
			snprintf(vitals.ifs[vitals.nifs].iface, sizeof(vitals.ifs[0].iface), "%s", i->ifa_name);
			inet_ntop(AF_INET6, &s6->sin6_addr, vitals.ifs[vitals.nifs].addr, sizeof(vitals.ifs[0].addr));
			vitals.nifs++;
		}
		freeifaddrs(ifs);
	}
	vitals.valid = 1;
}

static void
refresh(void)
{
	cpusample();
	netsample();
	if (page == PVitals)
		samplevitals();
}

static int
mdays(int y, int m)
{
	static const int d[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

	return d[m] + (m == 1 && ((y % 4 == 0 && y % 100) || y % 400 == 0));
}

static void
month(int delta)
{
	calmon += delta;
	while (calmon < 0) {
		calmon += 12;
		calyear--;
	}
	while (calmon > 11) {
		calmon -= 12;
		calyear++;
	}
}

static void
today(void)
{
	time_t now = time(NULL);
	struct tm t;

	if (localtime_r(&now, &t)) {
		calmon = t.tm_mon;
		calyear = t.tm_year + 1900;
	} else {
		calmon = 0;
		calyear = 1970;
	}
}

static void
separator(int *y)
{
	fill(pad, *y + lh / 2, W - 2 * pad, 1, CSel);
	*y += lh;
}

static void
mark(int y, int row)
{
	if (row == sel)
		fill((border + pad) / 2 - 1, y + 2, 3, lh - 4, CAccent);
}

static void
drawheader(int *y)
{
	static const char *const wd[] = { "sunday", "monday", "tuesday", "wednesday", "thursday", "friday", "saturday" };
	char tbuf[32], dbuf[32];
	time_t now = time(NULL);
	struct tm t;

	if (!localtime_r(&now, &t))
		memset(&t, 0, sizeof(t));
	strftime(tbuf, sizeof(tbuf), "%H:%M:%S", &t);
	strftime(dbuf, sizeof(dbuf), "%d/%m/%Y", &t);
	text(pad, *y, CFgSel, tbuf);
	textr(W - pad, *y, CFg, dbuf);
	textr(W - pad - textw(dbuf) - cw, *y, CFg, wd[t.tm_wday >= 0 && t.tm_wday < 7 ? t.tm_wday : 0]);
	*y += lh + lh / 2;
}

static void
drawtabs(int *y)
{
	static const char *const names[] = { "vitals", "sound", "datesys", "devices" };
	char s[16];
	int i, w, x = W - pad - cw;

	mark(*y, RTabs);
	otabs.next = (Rect){ x - cw, *y, 3 * cw, lh };
	text(x, *y, hovered(otabs.next) ? CFgSel : CDim, ">");
	x -= 2 * cw;
	for (i = PLast - 1; i >= 0; i--) {
		w = textw(names[i]) + 2 * cw;
		x -= w;
		otabs.item[i] = (Rect){ x, *y, w, lh };
		snprintf(s, sizeof(s), i == page ? "[%s]" : " %s ", names[i]);
		text(x, *y, i == page ? CFgSel : hovered(otabs.item[i]) ? CFg : CDim, s);
		x -= cw;
	}
	x -= cw;
	otabs.prev = (Rect){ x - cw, *y, 3 * cw, lh };
	text(x, *y, hovered(otabs.prev) ? CFgSel : CDim, "<");
	otabs.row = (Rect){ 0, *y, W, lh };
	*y += lh;
	separator(y);
}

static void
loadlangs(void)
{
	Atom prop = XInternAtom(dpy, "_XKB_RULES_NAMES", False), type;
	unsigned char *data = NULL;
	unsigned long items = 0, after = 0;
	const char *p, *s = "us", *end;
	int fmt = 0, i;
	size_t len;

	if (XGetWindowProperty(dpy, root, prop, 0, 1024, False, XA_STRING, &type, &fmt, &items, &after, &data) == Success &&
	    data && type == XA_STRING && fmt == 8 && items > 0) {
		end = (const char *)data + items;
		for (p = (const char *)data, i = 0; i < 2 && p < end; i++) {
			size_t step = strnlen(p, (size_t)(end - p));
			p += step + 1;
		}
		if (p < end && *p)
			s = p;
	}
	for (nlang = 0; nlang < MAXLANGS && *s; nlang++) {
		len = strcspn(s, ",(");
		if (len == 2 && (!strncmp(s, "us", 2) || !strncmp(s, "gb", 2)))
			snprintf(langs[nlang], sizeof(langs[nlang]), "en");
		else
			snprintf(langs[nlang], sizeof(langs[nlang]), "%.2s", len >= 2 ? s : "??");
		s += strcspn(s, ",");
		if (*s)
			s++;
	}
	if (!nlang)
		snprintf(langs[nlang++], sizeof(langs[0]), "en");
	if (data)
		XFree(data);
}

static void
kbrefresh(void)
{
	XkbStateRec st;

	memset(&st, 0, sizeof(st));
	if (xkbev >= 0 && XkbGetState(dpy, XkbUseCoreKbd, &st) == Success) {
		kbcaps = (st.locked_mods & LockMask) != 0;
		kbgroup = st.group;
	}
}

static void
drawcal(int *y)
{
	static const char *const months[] = {
		"january", "february", "march", "april", "may", "june", "july",
		"august", "september", "october", "november", "december"
	};
	static const char *const wd[] = { "mo", "tu", "we", "th", "fr", "sa", "su" };
	struct tm t = { .tm_mday = 1, .tm_hour = 12 }, tn;
	time_t now = time(NULL);
	char tbuf[48];
	int i, d, first, days, gx, tw, sw, xs;

	if (!localtime_r(&now, &tn))
		memset(&tn, 0, sizeof(tn));
	t.tm_year = calyear - 1900;
	t.tm_mon = calmon;
	mktime(&t);
	first = (t.tm_wday + 6) % 7;
	days = mdays(calyear, calmon);
	gx = (W - 20 * cw) / 2;

	text(pad, *y, CHead, "calendar");
	*y += lh;
	mark(*y, RCal);
	snprintf(tbuf, sizeof(tbuf), "%s %d", months[calmon], calyear);
	tw = textw(tbuf);
	sw = textw("september 0000");
	xs = W - pad - 2 * cw - sw;
	rprev = (Rect){ xs - 3 * cw, *y, 3 * cw, lh };
	rnext = (Rect){ xs + sw, *y, 3 * cw, lh };
	rcal = (Rect){ 0, *y, W, 8 * lh };
	text(xs - 2 * cw, *y, hovered(rprev) ? CFgSel : CDim, "<");
	text(xs + (sw - tw) / 2, *y, CFg, tbuf);
	text(xs + sw + cw, *y, hovered(rnext) ? CFgSel : CDim, ">");
	*y += lh;

	for (i = 0; i < 7; i++)
		text(gx + i * 3 * cw, *y, CDim, wd[i]);
	*y += lh;
	for (d = 1; d <= days; d++) {
		int cell = first + d - 1, c = cell % 7;
		int x = gx + c * 3 * cw, yy = *y + (cell / 7) * lh;

		snprintf(tbuf, sizeof(tbuf), "%2d", d);
		if (d == tn.tm_mday && calmon == tn.tm_mon && calyear == tn.tm_year + 1900) {
			fill(x - cw / 2, yy + 2, 3 * cw, lh - 4, CSel);
			text(x, yy, CAccent, tbuf);
		} else {
			text(x, yy, c >= 5 ? CDim : CFg, tbuf);
		}
	}
	*y += 6 * lh;
}

static void
volbar(int x, int y, int w, float vol, float peak, int muted)
{
	int h = lh / 4 > 6 ? lh / 4 : 6;
	int one, vw, ow, ph;
	float v = clampvol(vol);

	if (w <= 0)
		return;
	one = (int)(w / VOLMAX + 0.5);
	if (one < 1)
		one = 1;
	if (one > w)
		one = w;
	y += (lh - h) / 2;
	fill(x, y, w, h, CSel);
	vw = (int)((v > 1.0f ? 1.0f : v) * one + 0.5f);
	if (vw > one)
		vw = one;
	if (vw > 0)
		fill(x, y, vw, h, muted ? CDim : CAccent);
	if (v > 1.0f) {
		ow = (int)((v - 1.0f) * one + 0.5f);
		if (ow > w - one)
			ow = w - one;
		if (ow > 0)
			fill(x + one, y, ow, h, muted ? CDim : CWarn);
	}
	if (one < w && (v <= 1.0f || muted))
		fill(x + one, y, 1, h, v > 1.0f ? CBg : CDim);
	if (!muted && isfinite(peak) && peak > 0.0005f) {
		float p = cbrtf(peak > 1.0f ? 1.0f : peak);
		int pw = (int)(p * one + 0.5f);

		if (pw > one)
			pw = one;
		ph = h >= 6 ? h / 2 : 2;
		if (pw > 0)
			fill(x, y + h - ph, pw, ph, COk);
	}
}

static void
drawaudio(int *y, Audio *a, const char *label, int row)
{
	char pct[16];
	int bx = vcol, bw = W - pad - bx - textw("muted") - cw;

	mark(*y, row);
	a->label = (Rect){ 0, *y, bx, lh };
	a->bar = (Rect){ 0 };
	a->val = (Rect){ 0 };
	text(pad, *y, row == sel || (a->valid && hovered(a->label)) ? CFgSel : CDim, label);
	if (a->valid) {
		a->bar = (Rect){ bx, *y, bw > 0 ? bw : 0, lh };
		a->val = (Rect){ bx + (bw > 0 ? bw : 0), *y, W - (bx + (bw > 0 ? bw : 0)), lh };
		volbar(bx, *y, bw, a->vol, a->peak, a->muted);
		snprintf(pct, sizeof(pct), "%d%%", (int)(clampvol(a->vol) * 100.0f + 0.5f));
		textr(W - pad, *y, hovered(a->val) ? CFgSel : a->muted ? CDim : CFg, a->muted ? "muted" : pct);
	} else {
		text(bx, *y, CDim, "unavailable");
	}
	*y += lh;
}

static void
drawchoice(int *y, const char *label, const char *value, int w, int active, int row, Picker *p)
{
	char name[128];
	int x = vcol, xr = x + w + 4 * cw;

	mark(*y, row);
	text(pad, *y, row == sel ? CFgSel : CDim, label);
	snprintf(name, sizeof(name), "%s", value);
	fit(name, sizeof(name), w);
	p->prev = (Rect){ x - cw, *y, 3 * cw, lh };
	p->next = (Rect){ xr - 2 * cw, *y, 3 * cw, lh };
	p->row = (Rect){ 0, *y, W, lh };
	text(x, *y, hovered(p->prev) ? CFgSel : CDim, "<");
	text(x + 2 * cw + (w - textw(name)) / 2, *y, active ? CFg : CDim, name);
	textr(xr, *y, hovered(p->next) ? CFgSel : CDim, ">");
	*y += lh;
}

static void
drawpicker(int *y, Node *nodes, int n, const char *label, int row, Picker *p)
{
	const char *name = "none";
	int i;

	for (i = 0; i < n; i++)
		if (nodes[i].def)
			name = nodes[i].name;
	drawchoice(y, label, name, W - pad - vcol - 4 * cw, n > 0, row, p);
}

static void
drawlang(int *y)
{
	int i, w = textw("abc");

	for (i = 0; i < nlang; i++)
		if (textw(langs[i]) > w)
			w = textw(langs[i]);
	text(pad, *y, CHead, "language");
	*y += lh;
	drawchoice(y, "layout", kbgroup >= 0 && kbgroup < nlang ? langs[kbgroup] : "??", w, 1, RLang, &playout);
	drawchoice(y, "case", kbcaps ? "ABC" : "abc", w, 1, RCaps, &pcase);
}

static void
drawstreams(int *y)
{
	char name[96], pct[16];
	int i, nw = 33 * cw, bx = pad + 34 * cw, bw = W - pad - bx - textw("muted") - cw;

	if (!nstreams)
		return;
	separator(y);
	text(pad, *y, CHead, "applications");
	*y += lh;
	for (i = 0; i < nstreams; i++) {
		Stream *st = &streams[i];

		snprintf(name, sizeof(name), "%s%s", st->capture ? "in: " : "", st->name);
		fit(name, sizeof(name), nw);
		st->label = (Rect){ 0, *y, bx, lh };
		st->bar = (Rect){ bx, *y, bw > 0 ? bw : 0, lh };
		st->val = (Rect){ bx + (bw > 0 ? bw : 0), *y, W - (bx + (bw > 0 ? bw : 0)), lh };
		mark(*y, RApp + i);
		text(pad, *y, RApp + i == sel || (st->valid && hovered(st->label)) ? CFgSel : st->muted ? CDim : CFg, name);
		volbar(bx, *y, bw, st->valid ? st->vol : 0, st->peak, st->muted);
		if (st->valid) {
			snprintf(pct, sizeof(pct), "%d%%", (int)(clampvol(st->vol) * 100.0f + 0.5f));
			textr(W - pad, *y, hovered(st->val) ? CFgSel : st->muted ? CDim : CFg, st->muted ? "muted" : pct);
		}
		*y += lh;
	}
}

static void
row(int *y, const char *label, const char *value)
{
	text(pad, *y, CDim, label);
	text(vcol, *y, CFg, value);
	*y += lh;
}

static void
human(char *b, size_t n, double v, const char *suffix)
{
	static const char *const u[] = { "B", "KB", "MB", "GB", "TB" };
	int i = 0;

	if (!isfinite(v) || v < 0)
		v = 0;
	while (v >= 1024 && i < 4) {
		v /= 1024;
		i++;
	}
	snprintf(b, n, i && v < 10 ? "%.1f %s%s" : "%.0f %s%s", v, u[i], suffix);
}

static void
meter(int *y, const char *label, double frac, int c, const char *right, const char *reserve)
{
	int bx = vcol, bw = W - pad - bx - textw(reserve ? reserve : right) - cw, bh = lh / 5 > 4 ? lh / 5 : 4;

	text(pad, *y, CDim, label);
	if (bw > 0) {
		fill(bx, *y + (lh - bh) / 2, bw, bh, CSel);
		if (isfinite(frac) && frac > 0) {
			double f = frac > 1.0 ? 1.0 : frac;
			int fw = (int)(bw * f + 0.5);
			if (fw > bw)
				fw = bw;
			if (fw > 0)
				fill(bx, *y + (lh - bh) / 2, fw, bh, c);
		}
	}
	textr(W - pad, *y, CFg, right);
	*y += lh;
}

static double
uptime(char *v, size_t n)
{
	double up = 0;
	FILE *fp;

	if ((fp = fopen("/proc/uptime", "r"))) {
		if (fscanf(fp, "%lf", &up) != 1 || !isfinite(up) || up < 0)
			up = 0;
		fclose(fp);
	}
	if (up >= 86400)
		snprintf(v, n, "%dd %dh %dm", (int)up / 86400, (int)up % 86400 / 3600, (int)up % 3600 / 60);
	else
		snprintf(v, n, "%dh %dm", (int)up / 3600, (int)up % 3600 / 60);
	return up;
}

static int
packages(void)
{
	static int cached = -1;
	struct dirent *e;
	DIR *d;
	int n = 0;

	if (cached >= 0)
		return cached;
	if (!(d = opendir("/var/lib/pacman/local")))
		return 0;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.')
			continue;
		if (e->d_type == DT_DIR) {
			n++;
		} else if (e->d_type == DT_UNKNOWN) {
			struct stat sb;
			char path[512];

			snprintf(path, sizeof(path), "/var/lib/pacman/local/%s", e->d_name);
			if (lstat(path, &sb) == 0 && S_ISDIR(sb.st_mode))
				n++;
		}
	}
	closedir(d);
	return cached = n;
}

static void
cpumodel(char *b, size_t n)
{
	static char cached[128];
	static const char *const junk[] = { "(R)", "(TM)", "(tm)" };
	char line[256], *p;
	FILE *fp;

	if (cached[0]) {
		snprintf(b, n, "%s", cached);
		return;
	}
	snprintf(cached, sizeof(cached), "cpu");
	if ((fp = fopen("/proc/cpuinfo", "r"))) {
		while (fgets(line, sizeof(line), fp)) {
			if (!strncmp(line, "model name", 10) && (p = strchr(line, ':'))) {
				p++;
				p[strcspn(p, "\n")] = '\0';
				cleanstr(p, junk, ARRLEN(junk));
				snprintf(cached, sizeof(cached), "%s", p);
				break;
			}
		}
		fclose(fp);
	}
	snprintf(b, n, "%s", cached);
}

static void
row2(int *y, const char *l1, const char *v1, const char *l2, const char *v2)
{
	int mid = pad + 20 * cw;

	text(pad, *y, CDim, l1);
	text(vcol, *y, CFg, v1);
	text(mid, *y, CDim, l2);
	text(mid + 9 * cw, *y, CFg, v2);
	*y += lh;
}

static void
drawsystem(int *y)
{
	char v[128];
	int total;

	text(pad, *y, CHead, "system");
	*y += lh;
	row(y, "host", hasuname ? sysuname.nodename : "unknown");
	row(y, "kernel", hasuname ? sysuname.release : "unknown");
	uptime(v, sizeof(v));
	row(y, "uptime", v);
	total = packages();
	if (aurpkgs > 0) {
		int repo = total > aurpkgs ? total - aurpkgs : 0;
		snprintf(v, sizeof(v), "%d (pacman) %d (aur)", repo, aurpkgs);
	} else {
		snprintf(v, sizeof(v), "%d (pacman)", total);
	}
	row(y, "packages", v);
}

static int
layoutsys(int y)
{
	char v[128], a[32], b[32], lbl[64];
	unsigned long long msu, swu;
	int k, cols4, gw, bh = lh / 5 > 4 ? lh / 5 : 4;

	if (!vitals.valid)
		samplevitals();
	text(pad, y, CHead, "cpu");
	cpumodel(v, sizeof(v));
	fit(v, sizeof(v), W - 2 * pad - 4 * cw);
	textr(W - pad, y, CDim, v);
	y += lh;
	snprintf(v, sizeof(v), "%d%%", cpupct[0] < 0 ? 0 : cpupct[0]);
	meter(&y, "usage", cpupct[0] < 0 ? 0 : cpupct[0] / 100.0, CAccent, v, "100%");
	cols4 = 4;
	gw = (W - 2 * pad - 10 * cw - (cols4 - 1) * cw) / cols4;
	text(pad, y, CDim, "cores");
	for (k = 0; k < ncpu; k++) {
		int cx = vcol + (k % cols4) * (gw + cw), cy = y + (k / cols4) * (lh / 2);
		double f = cpupct[k + 1] < 0 ? 0 : cpupct[k + 1] / 100.0;

		if (gw > 0) {
			fill(cx, cy + (lh - bh) / 2, gw, bh, CSel);
			fill(cx, cy + (lh - bh) / 2, (int)(gw * f + 0.5), bh, f > 0.85 ? CErr : CAccent);
		}
	}
	y += lh + (ncpu > cols4 ? (ncpu - 1) / cols4 * (lh / 2) : 0);
	snprintf(a, sizeof(a), "%d", vitals.procs);
	snprintf(b, sizeof(b), "%d", vitals.threads);
	row2(&y, "tasks", a, "threads", b);
	separator(&y);

	text(pad, y, CHead, "memory");
	y += lh;
	msu = vitals.mt >= vitals.ma ? vitals.mt - vitals.ma : 0;
	human(a, sizeof(a), (double)msu, "");
	human(b, sizeof(b), (double)vitals.mt, "");
	snprintf(v, sizeof(v), "%s / %s", a, b);
	meter(&y, "ram", vitals.mt ? (double)msu / (double)vitals.mt : 0, CAccent, v, NULL);
	if (vitals.st) {
		swu = vitals.st >= vitals.sf ? vitals.st - vitals.sf : 0;
		human(a, sizeof(a), (double)swu, "");
		human(b, sizeof(b), (double)vitals.st, "");
		snprintf(v, sizeof(v), "%s / %s", a, b);
		meter(&y, "swap", (double)swu / (double)vitals.st, CMag, v, NULL);
	}
	separator(&y);

	text(pad, y, CHead, "disk");
	y += lh;
	for (k = 0; k < vitals.ndisks; k++) {
		double frac = vitals.disks[k].total > 0 ? vitals.disks[k].used / vitals.disks[k].total : 0;

		snprintf(lbl, sizeof(lbl), "%s", vitals.disks[k].label);
		fit(lbl, sizeof(lbl), vcol - pad - cw);
		human(a, sizeof(a), vitals.disks[k].used, "");
		human(b, sizeof(b), vitals.disks[k].total, "");
		snprintf(v, sizeof(v), "%s / %s", a, b);
		meter(&y, lbl, frac, frac > 0.9 ? CErr : CAccent, v, NULL);
	}
	separator(&y);

	text(pad, y, CHead, "gpu");
	if (gpuutil >= 0) {
		snprintf(v, sizeof(v), "%s", gpuname);
		fit(v, sizeof(v), W - 2 * pad - 6 * cw);
		textr(W - pad, y, CDim, v);
		y += lh;
		snprintf(v, sizeof(v), "%d%%", gpuutil);
		meter(&y, "usage", gpuutil / 100.0, CAccent, v, "0000 MHz");
		snprintf(v, sizeof(v), "%d MHz", gpuclock);
		meter(&y, "clock", gpuclockmax > 0 ? (double)gpuclock / gpuclockmax : 0, CAccent, v, "0000 MHz");
		snprintf(v, sizeof(v), "%.1f / %.1f GiB", gpumemused / 1024.0, gpumemtotal / 1024.0);
		meter(&y, "vram", gpumemtotal > 0 ? (double)gpumemused / gpumemtotal : 0, CMag, v, NULL);
		snprintf(v, sizeof(v), "%d°C", gputemp);
		row(&y, "temp", v);
	} else {
		textr(W - pad, y, CDim, "none");
		y += lh;
	}
	separator(&y);

	text(pad, y, CHead, "net");
	if (netname[0]) {
		snprintf(v, sizeof(v), "%s", netname);
		fit(v, sizeof(v), W - 2 * pad - 5 * cw);
		textr(W - pad, y, CDim, v);
	}
	y += lh;
	if (!vitals.nifs) {
		row(&y, "link", "offline");
	} else {
		for (k = 0; k < vitals.nifs; k++) {
			snprintf(lbl, sizeof(lbl), "%s", vitals.ifs[k].iface);
			fit(lbl, sizeof(lbl), vcol - pad - cw);
			snprintf(v, sizeof(v), "%s", vitals.ifs[k].addr);
			fit(v, sizeof(v), W - pad - vcol);
			row(&y, lbl, v);
		}
	}
	human(a, sizeof(a), rxrate, "/s");
	human(b, sizeof(b), txrate, "/s");
	row2(&y, "download", a, "upload", b);
	human(a, sizeof(a), (double)netrx, "");
	human(b, sizeof(b), (double)nettx, "");
	row2(&y, "received", a, "sent", b);
	return y + pad - lh / 2;
}

static void
drawdevices(int *y)
{
	char name[64], meta[48], path[160];
	const char *act;
	int i, actw, ac, maxw, nw;
	time_t now = monosec();

	text(pad, *y, CHead, "devices");
	*y += lh;
	if (!ndevs) {
		text(pad, *y, CDim, "none");
		*y += lh;
		return;
	}
	for (i = 0; i < ndevs; i++) {
		Device *d = &devs[i];
		int haserr = deverrdev[0] && !strcmp(deverrdev, d->dev) && (now - deverrts) < 5;

		if (i)
			*y += lh / 2;
		mark(*y, RDev + i);
		act = d->busy ? "[...]" : d->mounted ? "[unmount]" : "[mount]";
		ac = d->busy ? CDim : d->mounted ? CErr : CAccent;
		actw = textw(act);
		maxw = W - 2 * pad - actw - 2 * cw;
		snprintf(meta, sizeof(meta), "  %s %s", d->size, d->fstype);
		snprintf(name, sizeof(name), "%s", d->name);
		fit(name, sizeof(name), maxw - textw(meta) > 6 * cw ? maxw - textw(meta) : maxw);
		d->row = (Rect){ 0, *y, W, 2 * lh };
		d->act = (Rect){ W - pad - actw - cw, *y, actw + 2 * cw, lh };
		text(pad, *y, RDev + i == sel || hovered(d->row) ? CFgSel : CFg, name);
		nw = textw(name);
		if (nw + textw(meta) <= maxw)
			text(pad + nw, *y, CDim, meta);
		if (!d->busy && hovered(d->act)) {
			fill(d->act.x, d->act.y + 1, d->act.w, lh - 2, CSel);
			ac = d->mounted ? CErr : CFgSel;
		}
		textr(W - pad, *y, ac, act);
		if (haserr) {
			text(pad + cw, *y + lh, CErr, "error");
			snprintf(path, sizeof(path), "%s", deverrmsg);
			fit(path, sizeof(path), W - 2 * pad - 10 * cw);
			text(pad + 10 * cw, *y + lh, CErr, path);
		} else {
			text(pad + cw, *y + lh, CDim, d->mounted ? "mounted" : "target");
			snprintf(path, sizeof(path), "%s", d->mounted ? d->mnt : d->target);
			fit(path, sizeof(path), W - 2 * pad - 10 * cw);
			text(pad + 10 * cw, *y + lh, d->mounted ? COk : CDim, path);
		}
		*y += 2 * lh;
	}
}

static int
rowok(int r)
{
	if (r == RTabs)
		return 1;
	if (page == PDatesys)
		return r >= RCal && r <= RCaps;
	if (page == PDevices)
		return r >= RDev && r < RDev + ndevs;
	return page == PSound && r >= RIn && r < RApp + nstreams;
}

static void
nextrow(int dir)
{
	int r, maxr = page == PDevices ? RDev + ndevs : RApp + nstreams;

	for (r = sel + dir; r >= RTabs && r < maxr; r += dir)
		if (rowok(r)) {
			sel = r;
			return;
		}
}

static int
layout(void)
{
	int y = pad;

	if (page == PSound && sel >= RApp + nstreams)
		sel = RApp + nstreams - 1;
	if (page == PDevices && sel >= RDev + ndevs)
		sel = ndevs ? RDev + ndevs - 1 : RTabs;
	if (!rowok(sel))
		sel = RTabs;
	drawtabs(&y);
	if (page == PVitals)
		return layoutsys(y);
	if (page == PDevices) {
		drawdevices(&y);
	} else if (page == PSound) {
		text(pad, y, CHead, "audio");
		y += lh;
		drawpicker(&y, sources, nsources, "input", RIn, &psource);
		drawaudio(&y, &source, "microphone", RMic);
		drawpicker(&y, sinks, nsinks, "output", ROut, &psink);
		drawaudio(&y, &sink, "volume", RVol);
		drawstreams(&y);
	} else {
		drawheader(&y);
		drawcal(&y);
		separator(&y);
		drawlang(&y);
		separator(&y);
		drawsystem(&y);
	}
	return y + pad - lh / 2;
}

static int
hoverid(int x, int y)
{
	int i;

	if (x < 0 || y < 0 || x >= W || y >= H)
		return 0;
	if (inrect(otabs.prev, x, y))
		return 1;
	if (inrect(otabs.next, x, y))
		return 2;
	for (i = 0; i < PLast; i++)
		if (inrect(otabs.item[i], x, y))
			return 10 + i;
	if (page == PDatesys) {
		if (inrect(rprev, x, y))
			return 20;
		if (inrect(rnext, x, y))
			return 21;
		if (inrect(playout.prev, x, y))
			return 22;
		if (inrect(playout.next, x, y))
			return 23;
		if (inrect(pcase.prev, x, y))
			return 24;
		if (inrect(pcase.next, x, y))
			return 25;
		return 0;
	}
	if (page == PSound) {
		if (inrect(psource.prev, x, y))
			return 30;
		if (inrect(psource.next, x, y))
			return 31;
		if (source.valid && inrect(source.label, x, y))
			return 32;
		if (source.valid && inrect(source.val, x, y))
			return 33;
		if (inrect(psink.prev, x, y))
			return 34;
		if (inrect(psink.next, x, y))
			return 35;
		if (sink.valid && inrect(sink.label, x, y))
			return 36;
		if (sink.valid && inrect(sink.val, x, y))
			return 37;
		for (i = 0; i < nstreams; i++) {
			if (!streams[i].valid)
				continue;
			if (inrect(streams[i].label, x, y))
				return 100 + i * 2;
			if (inrect(streams[i].val, x, y))
				return 100 + i * 2 + 1;
		}
		return 0;
	}
	if (page == PDevices) {
		for (i = 0; i < ndevs; i++) {
			if (!devs[i].busy && inrect(devs[i].act, x, y))
				return 200 + i * 2;
			if (inrect(devs[i].row, x, y))
				return 200 + i * 2 + 1;
		}
	}
	return 0;
}

static void
clamppos(int *x, int *y)
{
	int nx = rightx - W;
	int ny = (!bartop && boty < mony + monh) ? boty - gap - inset - H : winy;
	int maxx = monx + monw - gap - W;
	int minx = monx + gap;
	int maxy = boty - gap - H;
	int miny = bartop ? bary + gap : mony + gap;

	if (nx > maxx)
		nx = maxx;
	if (nx < minx)
		nx = minx;
	if (nx < monx)
		nx = monx;
	if (ny > maxy)
		ny = maxy;
	if (ny < miny)
		ny = miny;
	if (ny < mony)
		ny = mony;
	*x = nx;
	*y = ny;
}

static void
draw(void)
{
	int w = pagecols[page] * cw + 2 * pad, h, ow = W, oh = H, nx, ny, moved;

	W = w;
	vcol = pad + (page == PVitals ? 10 : 14) * cw;
	painting = 0;
	h = layout();
	painting = 1;
	H = h;
	clamppos(&nx, &ny);
	moved = (h != oh || w != ow || nx != winx || ny != winy_cur);
	if (hx >= 0) {
		hx += winx - nx;
		hy += winy_cur - ny;
		if (hx < 0 || hy < 0 || hx >= W || hy >= H)
			hx = hy = -1;
	}
	if (h != oh || w != ow) {
		XftDrawDestroy(xd);
		XFreePixmap(dpy, buf);
		buf = XCreatePixmap(dpy, win, (unsigned int)W, (unsigned int)H, (unsigned int)DefaultDepth(dpy, screen));
		xd = XftDrawCreate(dpy, buf, DefaultVisual(dpy, screen), DefaultColormap(dpy, screen));
	}
	fill(0, 0, W, H, CAccent);
	fill(border, border, W - 2 * border, H - 2 * border, CBg);
	layout();
	if (moved) {
		winx = nx;
		winy_cur = ny;
		XMoveResizeWindow(dpy, win, winx, winy_cur, (unsigned int)W, (unsigned int)H);
	}
	XCopyArea(dpy, buf, win, gc, 0, 0, (unsigned int)W, (unsigned int)H, 0, 0);
	XFlush(dpy);
	last_hover = hoverid(hx, hy);
}

static void
setvolume(Audio *a, int delta)
{
	AudioCmd c;

	if (!a->valid)
		return;
	if (a->muted) {
		a->muted = 0;
		memset(&c, 0, sizeof(c));
		c.kind = CMD_MUTE_NODE;
		snprintf(c.node, sizeof(c.node), "%s", a->node);
		c.muted = 0;
		cmdenqueue(&c);
	}
	a->vol = clampvol(a->vol + delta * 0.05f);
	memset(&c, 0, sizeof(c));
	c.kind = CMD_VOL_NODE;
	snprintf(c.node, sizeof(c.node), "%s", a->node);
	c.vol = a->vol;
	cmdenqueue(&c);
}

static void
togglemute(Audio *a)
{
	AudioCmd c;

	if (!a->valid)
		return;
	a->muted = !a->muted;
	memset(&c, 0, sizeof(c));
	c.kind = CMD_MUTE_NODE;
	snprintf(c.node, sizeof(c.node), "%s", a->node);
	c.muted = a->muted;
	cmdenqueue(&c);
}

static void
setstreamvol(Stream *st, int delta)
{
	AudioCmd c;

	if (!st->valid)
		return;
	if (st->muted) {
		st->muted = 0;
		memset(&c, 0, sizeof(c));
		c.kind = CMD_MUTE_ID;
		c.id = st->id;
		c.nids = st->nids;
		memcpy(c.ids, st->ids, (size_t)st->nids * sizeof(int));
		c.muted = 0;
		cmdenqueue(&c);
	}
	st->vol = clampvol(st->vol + delta * 0.05f);
	memset(&c, 0, sizeof(c));
	c.kind = CMD_VOL_ID;
	c.id = st->id;
	c.nids = st->nids;
	memcpy(c.ids, st->ids, (size_t)st->nids * sizeof(int));
	c.vol = st->vol;
	cmdenqueue(&c);
}

static void
togglestreammute(Stream *st)
{
	AudioCmd c;

	if (!st->valid)
		return;
	st->muted = !st->muted;
	memset(&c, 0, sizeof(c));
	c.kind = CMD_MUTE_ID;
	c.id = st->id;
	c.nids = st->nids;
	memcpy(c.ids, st->ids, (size_t)st->nids * sizeof(int));
	c.muted = st->muted;
	cmdenqueue(&c);
}

static double
barfrac(Rect r, int x)
{
	double v;

	if (r.w <= 0)
		return 0;
	v = (double)(x - r.x) / r.w;
	return v < 0 ? 0 : v > 1 ? 1 : v;
}

static void
drag(int x)
{
	AudioCmd c;
	int i;

	if (dragaudio) {
		if (!dragaudio->valid)
			return;
		if (dragaudio->muted) {
			dragaudio->muted = 0;
			memset(&c, 0, sizeof(c));
			c.kind = CMD_MUTE_NODE;
			snprintf(c.node, sizeof(c.node), "%s", dragaudio->node);
			c.muted = 0;
			cmdenqueue(&c);
		}
		dragaudio->vol = clampvol((float)(barfrac(dragaudio->bar, x) * VOLMAX));
		memset(&c, 0, sizeof(c));
		c.kind = CMD_VOL_NODE;
		snprintf(c.node, sizeof(c.node), "%s", dragaudio->node);
		c.vol = dragaudio->vol;
		cmdenqueue(&c);
		return;
	}
	for (i = 0; i < nstreams; i++) {
		if (streams[i].id == dragid) {
			if (!streams[i].valid)
				return;
			if (streams[i].muted) {
				streams[i].muted = 0;
				memset(&c, 0, sizeof(c));
				c.kind = CMD_MUTE_ID;
				c.id = streams[i].id;
				c.nids = streams[i].nids;
				memcpy(c.ids, streams[i].ids, (size_t)streams[i].nids * sizeof(int));
				c.muted = 0;
				cmdenqueue(&c);
			}
			streams[i].vol = clampvol((float)(barfrac(streams[i].bar, x) * VOLMAX));
			memset(&c, 0, sizeof(c));
			c.kind = CMD_VOL_ID;
			c.id = streams[i].id;
			c.nids = streams[i].nids;
			memcpy(c.ids, streams[i].ids, (size_t)streams[i].nids * sizeof(int));
			c.vol = streams[i].vol;
			cmdenqueue(&c);
		}
	}
}

static void
dragend(void)
{
	dragaudio = NULL;
	dragid = -1;
	kick();
}

static void
setdefault(Node *nodes, int n, int delta, int capture)
{
	AudioCmd c;
	int i, k, cur = 0;

	if (n < 2)
		return;
	for (i = 0; i < n; i++)
		if (nodes[i].def)
			cur = i;
	nodes[cur].def = 0;
	cur = (cur + delta + n) % n;
	nodes[cur].def = 1;
	memset(&c, 0, sizeof(c));
	c.kind = CMD_SETDEF;
	c.id = nodes[cur].id;
	for (i = 0; i < nstreams; i++)
		if (streams[i].capture == capture)
			for (k = 0; k < streams[i].nids && c.nids < (int)ARRLEN(c.ids); k++)
				c.ids[c.nids++] = streams[i].ids[k];
	cmdenqueue(&c);
}

static void
setpage(int p)
{
	page = (p + PLast) % PLast;
	sel = RTabs;
	pthread_mutex_lock(&plock);
	poll_page = page;
	pthread_mutex_unlock(&plock);
	publish();
	if (page == PSound)
		meterstart();
	else
		meterstop();
	if (page == PVitals)
		samplevitals();
	kick();
}

static void
setgroup(int g)
{
	kbgroup = g;
	XkbLockGroup(dpy, XkbUseCoreKbd, (unsigned int)g);
}

static void
setcaps(int on)
{
	kbcaps = on;
	XkbLockModifiers(dpy, XkbUseCoreKbd, LockMask, on ? LockMask : 0);
}

static void *
devworker(void *arg)
{
	DevJob *job = arg;
	char *argv[] = {
		"udisksctl",
		job->unmount ? "unmount" : "mount",
		"--no-user-interaction",
		"-b",
		job->dev,
		NULL
	};
	char line[256], last[256] = "";
	FILE *fp;
	pid_t pid;
	int rc = -1;

	if ((fp = spawnpipe(argv, &pid, 1))) {
		while (fgets(line, sizeof(line), fp)) {
			line[strcspn(line, "\r\n")] = '\0';
			if (line[0])
				snprintf(last, sizeof(last), "%s", line);
		}
		rc = closepipe(fp, pid);
	}
	pthread_mutex_lock(&plock);
	if (!strcmp(busydev, job->dev))
		busydev[0] = '\0';
	if (rc != 0) {
		const char *msg = last;
		char *colon;

		if (strstr(last, "target is busy"))
			msg = "target is busy";
		else if ((colon = strrchr(last, ':'))) {
			msg = colon + 1;
			while (*msg == ' ')
				msg++;
		}
		if (!*msg)
			msg = job->unmount ? "unmount failed" : "mount failed";
		snprintf(p_deverrdev, sizeof(p_deverrdev), "%s", job->dev);
		snprintf(p_deverrmsg, sizeof(p_deverrmsg), "%s", msg);
		p_deverrts = monosec();
	} else if (!strcmp(p_deverrdev, job->dev)) {
		p_deverrdev[0] = '\0';
		p_deverrmsg[0] = '\0';
	}
	dev_changed = 1;
	dev_done = 1;
	pthread_mutex_unlock(&plock);
	free(job);
	kick();
	return NULL;
}

static void
devtoggle(int idx)
{
	DevJob *job;
	pthread_t old;
	int need_join = 0;

	if (idx < 0 || idx >= ndevs || devs[idx].busy)
		return;
	pthread_mutex_lock(&plock);
	if (busydev[0]) {
		pthread_mutex_unlock(&plock);
		return;
	}
	if (dev_done && dev_running) {
		old = dev_th;
		dev_done = 0;
		dev_running = 0;
		need_join = 1;
	}
	pthread_mutex_unlock(&plock);
	if (need_join)
		pthread_join(old, NULL);

	if (!(job = malloc(sizeof(*job))))
		return;
	snprintf(job->dev, sizeof(job->dev), "%s", devs[idx].dev);
	job->unmount = devs[idx].mounted;

	pthread_mutex_lock(&plock);
	if (busydev[0] || dev_running) {
		pthread_mutex_unlock(&plock);
		free(job);
		return;
	}
	snprintf(busydev, sizeof(busydev), "%s", devs[idx].dev);
	if (!strcmp(p_deverrdev, devs[idx].dev)) {
		p_deverrdev[0] = '\0';
		p_deverrmsg[0] = '\0';
	}
	if (pthread_create(&dev_th, NULL, devworker, job) == 0) {
		dev_running = 1;
		devs[idx].busy = 1;
		if (!strcmp(deverrdev, devs[idx].dev)) {
			deverrdev[0] = '\0';
			deverrmsg[0] = '\0';
		}
	} else {
		busydev[0] = '\0';
		free(job);
	}
	pthread_mutex_unlock(&plock);
}

static void
adjust(int delta)
{
	switch (sel) {
	case RTabs:
		setpage(page + delta);
		break;
	case RCal:
		month(delta);
		break;
	case RLang:
		setgroup((kbgroup + delta + nlang) % nlang);
		break;
	case RCaps:
		setcaps(!kbcaps);
		break;
	case RVol:
		setvolume(&sink, delta);
		break;
	case ROut:
		setdefault(sinks, nsinks, delta, 0);
		break;
	case RMic:
		setvolume(&source, delta);
		break;
	case RIn:
		setdefault(sources, nsources, delta, 1);
		break;
	default:
		if (sel >= RApp && sel < RApp + nstreams)
			setstreamvol(&streams[sel - RApp], delta);
	}
}

static void
mute(void)
{
	if (page != PSound || sel < RIn)
		return;
	if (sel < RApp) {
		togglemute(sel >= ROut ? &sink : &source);
		return;
	}
	if (sel < RApp + nstreams)
		togglestreammute(&streams[sel - RApp]);
}

static int
audioclick(Audio *a, int row, int b, int x, int y)
{
	if (!inrect(a->label, x, y) && !inrect(a->bar, x, y) && !inrect(a->val, x, y))
		return 0;
	sel = row;
	if (!a->valid)
		return 1;
	if (b == Button4)
		setvolume(a, 1);
	else if (b == Button5)
		setvolume(a, -1);
	else if (b == Button3 || (b == Button1 && (inrect(a->label, x, y) || inrect(a->val, x, y))))
		togglemute(a);
	else if (b == Button1 && inrect(a->bar, x, y)) {
		dragaudio = a;
		drag(x);
	}
	return 1;
}

static int
choicedelta(Picker *p, int b, int x, int y)
{
	if (b == Button4 || (b == Button1 && inrect(p->prev, x, y)))
		return -1;
	if (b == Button5 || (b == Button1 && inrect(p->next, x, y)))
		return 1;
	return 0;
}

static int
pickerclick(Picker *p, Node *nodes, int n, int row, int b, int x, int y)
{
	int d;

	if (!inrect(p->row, x, y))
		return 0;
	sel = row;
	if ((d = choicedelta(p, b, x, y)))
		setdefault(nodes, n, d, row == RIn);
	return 1;
}

static int
streamclick(int b, int x, int y)
{
	int i;

	for (i = 0; i < nstreams; i++) {
		Stream *st = &streams[i];

		if (!inrect(st->label, x, y) && !inrect(st->bar, x, y) && !inrect(st->val, x, y))
			continue;
		sel = RApp + i;
		if (!st->valid)
			return 1;
		if (b == Button4)
			setstreamvol(st, 1);
		else if (b == Button5)
			setstreamvol(st, -1);
		else if (b == Button3 || (b == Button1 && (inrect(st->label, x, y) || inrect(st->val, x, y))))
			togglestreammute(st);
		else if (b == Button1 && inrect(st->bar, x, y)) {
			dragid = st->id;
			drag(x);
		}
		return 1;
	}
	return 0;
}

static int
inbar(int rx, int ry)
{
	if (rx < monx || rx >= monx + monw)
		return 0;
	if (bartop)
		return ry >= mony && ry < bary;
	if (boty < mony + monh)
		return ry >= boty && ry < mony + monh;
	return 0;
}

static int
statusarea(int x, int y)
{
	static Atom prop;
	Atom type;
	unsigned long n = 0, after = 0, i;
	unsigned char *data = NULL;
	int fmt = 0, hit = 0;
	long *v;

	if (!inbar(x, y))
		return 0;
	if (!prop)
		prop = XInternAtom(dpy, "_DWM_BLOCKS", False);
	if (XGetWindowProperty(dpy, root, prop, 0, 96, False, XA_CARDINAL, &type, &fmt,
	                       &n, &after, &data) != Success || !data)
		return 0;
	if (type == XA_CARDINAL && fmt == 32 && n >= 3 && n % 3 == 0) {
		v = (long *)data;
		hit = x >= v[0] && x < v[n - 3] + v[n - 2];
		for (i = 0; i + 2 < n; i += 3)
			hit |= x >= v[i] && x < v[i] + v[i + 1];
	}
	XFree(data);
	return hit;
}

static int
optclick(Opts *o, int n, int cur, int b, int x, int y)
{
	int i;

	if (!inrect(o->row, x, y))
		return -1;
	if (b == Button4 || (b == Button1 && inrect(o->prev, x, y)))
		return (cur + n - 1) % n;
	if (b == Button5 || (b == Button1 && inrect(o->next, x, y)))
		return (cur + 1) % n;
	for (i = 0; b == Button1 && i < n; i++)
		if (inrect(o->item[i], x, y))
			return i;
	return cur;
}

static void
buttonpress(XButtonEvent *e)
{
	int x = e->x, y = e->y, b = e->button, i;

	if (x < 0 || y < 0 || x >= W || y >= H) {
		if (b <= Button3 && !statusarea(e->x_root, e->y_root)) {
			closing = b;
			replay = inbar(e->x_root, e->y_root);
			replayx = e->x_root;
			replayy = e->y_root;
		}
		return;
	}
	if ((i = optclick(&otabs, PLast, page, b, x, y)) >= 0) {
		setpage(i);
		return;
	}
	if (page == PVitals)
		return;
	if (page == PDevices) {
		for (i = 0; i < ndevs; i++)
			if (inrect(devs[i].row, x, y)) {
				sel = RDev + i;
				if (b == Button1 && inrect(devs[i].act, x, y))
					devtoggle(i);
				return;
			}
		return;
	}
	if (page == PSound) {
		if (audioclick(&sink, RVol, b, x, y) || audioclick(&source, RMic, b, x, y) || streamclick(b, x, y))
			return;
		if (!pickerclick(&psink, sinks, nsinks, ROut, b, x, y))
			pickerclick(&psource, sources, nsources, RIn, b, x, y);
		return;
	}
	if (inrect(playout.row, x, y) || inrect(pcase.row, x, y)) {
		sel = inrect(playout.row, x, y) ? RLang : RCaps;
		if ((i = choicedelta(sel == RLang ? &playout : &pcase, b, x, y)))
			adjust(i);
		return;
	}
	if (b == Button1 && inrect(rprev, x, y))
		month(-1);
	else if (b == Button1 && inrect(rnext, x, y))
		month(1);
	else if (b == Button4 && inrect(rcal, x, y))
		month(-1);
	else if (b == Button5 && inrect(rcal, x, y))
		month(1);
	else
		return;
	sel = RCal;
}

static int
xerror(Display *d, XErrorEvent *e)
{
	(void)d;
	(void)e;
	return 0;
}

static int
foreachwin(int (*fn)(const XWindowAttributes *, const XClassHint *, void *), void *ud)
{
	Window r, p, *c = NULL;
	XWindowAttributes a;
	XClassHint h;
	unsigned int n, i;
	int stop = 0;

	if (!XQueryTree(dpy, root, &r, &p, &c, &n))
		return 0;
	for (i = 0; i < n && !stop; i++) {
		if (!XGetWindowAttributes(dpy, c[i], &a) || a.map_state != IsViewable || !XGetClassHint(dpy, c[i], &h))
			continue;
		stop = fn(&a, &h, ud);
		XFree(h.res_name);
		XFree(h.res_class);
	}
	if (c)
		XFree(c);
	return stop;
}

static int
shotcb(const XWindowAttributes *a, const XClassHint *h, void *ud)
{
	(void)a;
	(void)ud;
	return h->res_class && !strcmp(h->res_class, shotclass);
}

static int
shotwindow(void)
{
	return foreachwin(shotcb, NULL);
}

static void
passkey(XKeyEvent *e, int close)
{
	XUngrabKeyboard(dpy, CurrentTime);
	if (close)
		XUngrabPointer(dpy, CurrentTime);
	if (hasxtest) {
		XTestFakeKeyEvent(dpy, e->keycode, False, CurrentTime);
		XTestFakeKeyEvent(dpy, e->keycode, True, CurrentTime);
		XSync(dpy, False);
	}
	if (close == 2)
		handing = 7;
	else if (close)
		running = 0;
	else
		regrab = 1;
}

static int
ispopupkey(KeySym k)
{
	return k == XK_space || k == XK_v || k == XK_l;
}

static void
keypress(XKeyEvent *e)
{
	KeySym k = XLookupKeysym(e, 0);

	if (k >= 0x1008ff00 && k <= 0x1008ffff) {
		passkey(e, 0);
		return;
	}
	if (k == XK_Print) {
		if (dragaudio || dragid >= 0)
			dragend();
		XUngrabPointer(dpy, CurrentTime);
		passkey(e, 0);
		regrab = 0;
		shot = 1;
		shotticks = 0;
		return;
	}
	if (e->state & Mod4Mask) {
		if (k == panelkey)
			running = 0;
		else if (k >= XK_F1 && k <= XK_F12)
			passkey(e, 0);
		else if (ispopupkey(k))
			passkey(e, 2);
		else if (!IsModifierKey(k))
			passkey(e, 1);
		return;
	}
	if (k == XK_Escape || k == XK_q) {
		running = 0;
		return;
	}
	switch (k) {
	case XK_Left:
	case XK_h:
		adjust(-1);
		break;
	case XK_Right:
	case XK_l:
		adjust(1);
		break;
	case XK_Home:
	case XK_t:
		if (page == PDatesys)
			today();
		break;
	case XK_Up:
	case XK_k:
		nextrow(-1);
		break;
	case XK_Down:
	case XK_j:
		nextrow(1);
		break;
	case XK_Return:
	case XK_space:
		if (page == PDevices && sel >= RDev && sel < RDev + ndevs)
			devtoggle(sel - RDev);
		break;
	case XK_m:
		mute();
		break;
	}
}

static int
grab(void)
{
	struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000000 };
	int i, kb = 0, ptr = 0;

	for (i = 0; i < 1000 && running; i++) {
		if (XGrabKeyboard(dpy, win, True, GrabModeAsync, GrabModeAsync, CurrentTime) == GrabSuccess) {
			kb = 1;
			break;
		}
		nanosleep(&ts, NULL);
	}
	if (!kb)
		return 0;
	for (i = 0; i < 1000 && running; i++) {
		if (XGrabPointer(dpy, win, False, ButtonPressMask | ButtonReleaseMask | PointerMotionMask, GrabModeAsync, GrabModeAsync,
		                 None, None, CurrentTime) == GrabSuccess) {
			ptr = 1;
			break;
		}
		nanosleep(&ts, NULL);
	}
	if (!ptr) {
		XUngrabKeyboard(dpy, CurrentTime);
		return 0;
	}
	return 1;
}

static int
pidcomm(int pid, const char *name)
{
	char path[64], comm[32];
	FILE *fp;
	size_t n = strlen(name);
	int ok = 0;

	if (pid <= 0 || pid == getpid())
		return 0;
	snprintf(path, sizeof(path), "/proc/%d/comm", pid);
	if ((fp = fopen(path, "r"))) {
		if (fgets(comm, sizeof(comm), fp))
			ok = !strncmp(comm, name, n);
		fclose(fp);
	}
	return ok;
}

static void
pidunlink(const char *path)
{
	char pbuf[32];
	int fd;
	ssize_t r;

	if (!path[0])
		return;
	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return;
	if (flock(fd, LOCK_EX) == 0) {
		if ((r = read(fd, pbuf, sizeof(pbuf) - 1)) > 0) {
			pbuf[r] = '\0';
			if (atoi(pbuf) == (int)getpid())
				unlink(path);
		}
		flock(fd, LOCK_UN);
	}
	close(fd);
}

static void
toggle(void)
{
	const char *dir = getenv("XDG_RUNTIME_DIR");
	char pbuf[32];
	int fd, pid = 0;
	ssize_t r;

	snprintf(pidpath, sizeof(pidpath), "%s/distro-panel.pid", dir && *dir ? dir : "/tmp");
	fd = open(pidpath, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0)
		return;
	if (flock(fd, LOCK_EX) < 0) {
		close(fd);
		return;
	}
	if ((r = read(fd, pbuf, sizeof(pbuf) - 1)) > 0) {
		pbuf[r] = '\0';
		pid = atoi(pbuf);
	}
	if (pidcomm(pid, "distro-panel") && kill(pid, SIGTERM) == 0) {
		flock(fd, LOCK_UN);
		close(fd);
		exit(0);
	}
	if (ftruncate(fd, 0) == 0 && lseek(fd, 0, SEEK_SET) == 0) {
		int len = snprintf(pbuf, sizeof(pbuf), "%d\n", (int)getpid());
		if (len > 0) {
			ssize_t w = write(fd, pbuf, (size_t)len);
			(void)w;
		}
	}
	flock(fd, LOCK_UN);
	close(fd);
}

static void
claim(void)
{
	const char *dir = getenv("XDG_RUNTIME_DIR");
	char pbuf[32];
	int fd, pid = 0;
	ssize_t r;

	snprintf(popuppath, sizeof(popuppath), "%s/distro-popup.pid", dir && *dir ? dir : "/tmp");
	fd = open(popuppath, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0)
		return;
	if (flock(fd, LOCK_EX) == 0) {
		if ((r = read(fd, pbuf, sizeof(pbuf) - 1)) > 0) {
			pbuf[r] = '\0';
			pid = atoi(pbuf);
		}
		if (ftruncate(fd, 0) == 0 && lseek(fd, 0, SEEK_SET) == 0) {
			int len = snprintf(pbuf, sizeof(pbuf), "%d\n", (int)getpid());
			if (len > 0) {
				ssize_t w = write(fd, pbuf, (size_t)len);
				(void)w;
			}
		}
		flock(fd, LOCK_UN);
	}
	close(fd);
	if (pidcomm(pid, "dmenu") || pidcomm(pid, "distro-panel"))
		kill(pid, SIGTERM);
}

typedef struct {
	int mx, my, mw, mh;
	int topbot, bottop, hastop;
} BarScan;

static int
barcb(const XWindowAttributes *a, const XClassHint *h, void *ud)
{
	BarScan *b = ud;

	if (!h->res_class || strcmp(h->res_class, "dwm"))
		return 0;
	if (a->x < b->mx || a->x >= b->mx + b->mw || a->y < b->my || a->y >= b->my + b->mh)
		return 0;
	if (a->y < b->my + b->mh / 2) {
		if (a->y + a->height > b->topbot)
			b->topbot = a->y + a->height;
		b->hastop = 1;
	} else if (a->y < b->bottop) {
		b->bottop = a->y;
	}
	return 0;
}

static void
place(int *x, int *y)
{
	XineramaScreenInfo *info;
	BarScan bs;
	Window dw;
	int n, i, px = 0, py = 0, di;
	unsigned int du;

	monx = 0;
	mony = 0;
	monw = DisplayWidth(dpy, screen);
	monh = DisplayHeight(dpy, screen);
	XQueryPointer(dpy, root, &dw, &dw, &px, &py, &di, &di, &du);
	if ((info = XineramaQueryScreens(dpy, &n))) {
		for (i = 0; i < n; i++) {
			if (px >= info[i].x_org && px < info[i].x_org + info[i].width &&
			    py >= info[i].y_org && py < info[i].y_org + info[i].height) {
				monx = info[i].x_org;
				mony = info[i].y_org;
				monw = info[i].width;
				monh = info[i].height;
				break;
			}
		}
		XFree(info);
	}
	bs = (BarScan){ .mx = monx, .my = mony, .mw = monw, .mh = monh, .topbot = mony, .bottop = mony + monh, .hastop = 0 };
	foreachwin(barcb, &bs);
	bartop = bs.hastop;
	bary = bs.topbot;
	boty = bs.bottop;
	rightx = monx + monw - gap - inset;
	winy = bartop ? bary + gap + inset : mony + gap + inset;
	clamppos(x, y);
	winx = *x;
	winy_cur = *y;
}

static void
inituser(void)
{
	const char *u = getenv("USER");

	if (u && *u) {
		snprintf(username, sizeof(username), "%s", u);
		return;
	}
	{
		struct passwd pwd, *res = NULL;
		char ubuf[1024];

		if (getpwuid_r(getuid(), &pwd, ubuf, sizeof(ubuf), &res) == 0 && res && res->pw_name)
			snprintf(username, sizeof(username), "%s", res->pw_name);
		else
			snprintf(username, sizeof(username), "user");
	}
}

int
main(void)
{
	XSetWindowAttributes wa;
	XClassHint ch = { "distro-panel", "distro-panel" };
	Visual *vis;
	Colormap cmap;
	XEvent ev;
	int i, x, y, fd, depth;
	sigset_t mask;
	struct timespec now;
	time_t tick;
	pthread_condattr_t cattr;

	sigemptyset(&mask);
	sigprocmask(SIG_SETMASK, &mask, NULL);
	if (pipe2(sfd, O_NONBLOCK | O_CLOEXEC) < 0 ||
	    pipe2(pfd, O_NONBLOCK | O_CLOEXEC) < 0 ||
	    pipe2(mfd, O_NONBLOCK | O_CLOEXEC) < 0)
		die("cannot create pipe");
	{
		struct sigaction sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = onsignal;
		sigemptyset(&sa.sa_mask);
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
	}
	toggle();
	if (!running) {
		pidunlink(pidpath);
		return 0;
	}
	inituser();
	hasuname = uname(&sysuname) == 0;
	if (!(dpy = XOpenDisplay(NULL))) {
		pidunlink(pidpath);
		die("cannot open display");
	}
	XSetErrorHandler(xerror);
	screen = DefaultScreen(dpy);
	root = RootWindow(dpy, screen);
	vis = DefaultVisual(dpy, screen);
	cmap = DefaultColormap(dpy, screen);
	depth = DefaultDepth(dpy, screen);
	if (!(font = XftFontOpenName(dpy, screen, fontname))) {
		XCloseDisplay(dpy);
		pidunlink(pidpath);
		die("cannot load font");
	}
	fpat = FcNameParse((const FcChar8 *)fontname);
	fonts[nfonts++] = font;
	for (i = 0; i < CLast; i++)
		if (!XftColorAllocName(dpy, vis, cmap, colors[i], &col[i]))
			die("cannot allocate color");

	{
		XGlyphInfo gh, gx;

		XftTextExtentsUtf8(dpy, font, (const FcChar8 *)"H", 1, &gh);
		XftTextExtentsUtf8(dpy, font, (const FcChar8 *)"x", 1, &gx);
		tshift = (gh.y - gx.y) / 2;
	}
	{
		int op, err, maj = XkbMajorVersion, min = XkbMinorVersion;

		if (XkbQueryExtension(dpy, &op, &xkbev, &err, &maj, &min))
			XkbSelectEventDetails(dpy, XkbUseCoreKbd, XkbStateNotify, XkbAllStateComponentsMask,
			                      XkbGroupLockMask | XkbModifierLockMask);
		else
			xkbev = -1;
	}
	{
		int evb, errb, maj, min;
		hasxtest = XTestQueryExtension(dpy, &evb, &errb, &maj, &min) != False;
	}
	loadlangs();
	kbrefresh();
	cw = textw("0");
	lh = font->ascent + font->descent + 8;
	pad = 2 * cw;
	vcol = pad + 14 * cw;
	W = pagecols[page] * cw + 2 * pad;
	today();
	seed();
	refresh();

	pthread_condattr_init(&cattr);
	pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
	pthread_cond_init(&pcond, &cattr);
	pthread_condattr_destroy(&cattr);

	painting = 0;
	H = layout();
	painting = 1;
	place(&x, &y);

	wa.override_redirect = True;
	wa.background_pixmap = None;
	wa.bit_gravity = NorthWestGravity;
	wa.event_mask = ExposureMask | KeyPressMask | ButtonPressMask | PointerMotionMask;
	win = XCreateWindow(dpy, root, x, y, (unsigned int)W, (unsigned int)H, 0, depth, CopyFromParent, vis,
	                    CWOverrideRedirect | CWBackPixmap | CWBitGravity | CWEventMask, &wa);
	XSetClassHint(dpy, win, &ch);
	buf = XCreatePixmap(dpy, win, (unsigned int)W, (unsigned int)H, (unsigned int)depth);
	xd = XftDrawCreate(dpy, buf, vis, cmap);
	gc = XCreateGC(dpy, win, 0, NULL);

	draw();
	XMapRaised(dpy, win);
	XSync(dpy, False);
	claim();
	if (!grab())
		running = 0;
	if (running) {
		if (pthread_create(&cmd_th, NULL, cmdworker, NULL) == 0)
			cmd_started = 1;
		if (pthread_create(&poller_th, NULL, poller, NULL) == 0)
			poller_started = 1;
		else
			running = 0;
	}
	if (running)
		kick();

	fd = ConnectionNumber(dpy);
	clock_gettime(CLOCK_REALTIME, &now);
	tick = now.tv_sec;
	while (running) {
		struct pollfd pfds[4];
		int ms;

		while (running && XPending(dpy)) {
			XNextEvent(dpy, &ev);
			if (ev.type == Expose) {
				XCopyArea(dpy, buf, win, gc, 0, 0, (unsigned int)W, (unsigned int)H, 0, 0);
				continue;
			} else if (ev.type == KeyPress) {
				keypress(&ev.xkey);
			} else if (ev.type == ButtonPress) {
				buttonpress(&ev.xbutton);
			} else if (ev.type == MotionNotify) {
				while (XCheckTypedEvent(dpy, MotionNotify, &ev))
					;
				if (dragaudio || dragid >= 0) {
					drag(ev.xmotion.x);
				} else {
					int nx = ev.xmotion.x, ny = ev.xmotion.y, nid;

					if (nx < 0 || ny < 0 || nx >= W || ny >= H)
						nx = ny = -1;
					hx = nx;
					hy = ny;
					nid = hoverid(nx, ny);
					if (nid == last_hover)
						continue;
					last_hover = nid;
				}
			} else if (ev.type == ButtonRelease && ev.xbutton.button == Button1 && (dragaudio || dragid >= 0)) {
				dragend();
			} else if (ev.type == ButtonRelease && closing && ev.xbutton.button == (unsigned)closing) {
				int b = closing;

				running = 0;
				closing = 0;
				if (replay && hasxtest) {
					XUngrabPointer(dpy, CurrentTime);
					XTestFakeMotionEvent(dpy, screen, replayx, replayy, CurrentTime);
					XTestFakeButtonEvent(dpy, (unsigned int)b, True, CurrentTime);
					XTestFakeButtonEvent(dpy, (unsigned int)b, False, CurrentTime);
					XSync(dpy, False);
				}
				continue;
			} else if (ev.type == xkbev) {
				kbrefresh();
			} else {
				continue;
			}
			if (running)
				draw();
		}
		if (!running)
			break;
		if (regrab && XGrabKeyboard(dpy, win, True, GrabModeAsync, GrabModeAsync, CurrentTime) == GrabSuccess) {
			regrab = 0;
			kick();
		}
		if (handing && --handing == 0)
			running = 0;
		if (!running)
			break;
		if (shot) {
			if (shotwindow())
				shot = 2;
			else if (shot == 2 || ++shotticks > 60) {
				shot = 0;
				if (!grab()) {
					running = 0;
					break;
				}
			}
		}
		clock_gettime(CLOCK_REALTIME, &now);
		if (now.tv_sec != tick) {
			int need_draw = (page == PDatesys || page == PVitals);

			tick = now.tv_sec;
			refresh();
			if (page == PDevices && deverrdev[0] && (monosec() - deverrts) >= 5) {
				deverrdev[0] = '\0';
				deverrmsg[0] = '\0';
				need_draw = 1;
			}
			if (need_draw)
				draw();
		}
		if (regrab || shot || handing) {
			ms = 50;
		} else {
			long rem = (1000000000L - now.tv_nsec + 999999L) / 1000000L;
			ms = rem < 1 ? 1 : rem > 1000 ? 1000 : (int)rem;
		}
		pfds[0] = (struct pollfd){ .fd = fd, .events = POLLIN };
		pfds[1] = (struct pollfd){ .fd = pfd[0], .events = POLLIN };
		pfds[2] = (struct pollfd){ .fd = mfd[0], .events = POLLIN };
		pfds[3] = (struct pollfd){ .fd = sfd[0], .events = POLLIN };
		if (poll(pfds, 4, ms) > 0) {
			int redraw = 0;

			if (pfds[3].revents & POLLIN) {
				char c[16];
				while (read(sfd[0], c, sizeof(c)) > 0)
					;
				break;
			}
			if (pfds[1].revents & POLLIN) {
				publish();
				redraw = 1;
			}
			if (pfds[2].revents & POLLIN) {
				meterapply();
				redraw = 1;
			}
			if (redraw && running)
				draw();
		}
	}

	meterstop();
	XUngrabPointer(dpy, CurrentTime);
	XUngrabKeyboard(dpy, CurrentTime);
	XftDrawDestroy(xd);
	XFreePixmap(dpy, buf);
	XFreeGC(dpy, gc);
	for (i = 0; i < CLast; i++)
		XftColorFree(dpy, vis, cmap, &col[i]);
	for (i = 0; i < nfonts; i++)
		XftFontClose(dpy, fonts[i]);
	if (fpat)
		FcPatternDestroy(fpat);
	XDestroyWindow(dpy, win);
	XCloseDisplay(dpy);
	pidunlink(pidpath);
	pidunlink(popuppath);

	if (poller_started) {
		pthread_mutex_lock(&plock);
		poller_stop = 1;
		pthread_cond_signal(&pcond);
		pthread_mutex_unlock(&plock);
		pthread_join(poller_th, NULL);
	}
	if (cmd_started) {
		pthread_mutex_lock(&cmd_lock);
		cmd_stop = 1;
		pthread_cond_signal(&cmd_cond);
		pthread_mutex_unlock(&cmd_lock);
		pthread_join(cmd_th, NULL);
	}
	{
		pthread_t th;
		int join_dev = 0;

		pthread_mutex_lock(&plock);
		if (dev_running) {
			th = dev_th;
			dev_running = 0;
			dev_done = 0;
			join_dev = 1;
		}
		pthread_mutex_unlock(&plock);
		if (join_dev)
			pthread_join(th, NULL);
	}
	close(pfd[0]);
	close(pfd[1]);
	close(mfd[0]);
	close(mfd[1]);
	close(sfd[0]);
	close(sfd[1]);
	pthread_cond_destroy(&pcond);
	pthread_mutex_destroy(&plock);
	pthread_cond_destroy(&cmd_cond);
	pthread_mutex_destroy(&cmd_lock);
	pthread_mutex_destroy(&mlock);
	return 0;
}
