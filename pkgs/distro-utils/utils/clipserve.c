#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define MAXT 8
#define MAXINCR 16

typedef struct {
	Atom atom;
	char *data;
	size_t len;
} Target;

typedef struct {
	Window win;
	Atom prop;
	Atom type;
	const char *data;
	size_t len;
	size_t off;
	int active;
} Incr;

static Target targets[MAXT];
static int ntargets;
static Incr incrs[MAXINCR];
static size_t maxchunk;
static Time owntime;

static void
die(const char *msg)
{
	fprintf(stderr, "distro-clipserve: %s\n", msg);
	exit(1);
}

static int
xerr(Display *dpy, XErrorEvent *ee)
{
	(void)dpy;
	(void)ee;
	return 0;
}

static char *
slurp(const char *path, size_t *len)
{
	FILE *fp = fopen(path, "rb");
	char *buf, *nbuf;
	size_t cap = 4096, n = 0, r;

	if (!fp)
		die("cannot open input file");
	if (!(buf = malloc(cap)))
		die("out of memory");
	for (;;) {
		if (n == cap) {
			if (cap > (size_t)-1 / 2)
				die("input too large");
			cap *= 2;
			if (!(nbuf = realloc(buf, cap)))
				die("out of memory");
			buf = nbuf;
		}
		r = fread(buf + n, 1, cap - n, fp);
		n += r;
		if (r == 0) {
			if (ferror(fp))
				die("cannot read input file");
			break;
		}
	}
	fclose(fp);
	*len = n;
	return buf;
}

static Time
gettimestamp(Display *dpy, Window win, Atom prop)
{
	XEvent ev;
	unsigned char dummy = 0;

	XSelectInput(dpy, win, PropertyChangeMask);
	XChangeProperty(dpy, win, prop, XA_INTEGER, 8, PropModeReplace, &dummy, 1);
	for (;;) {
		XNextEvent(dpy, &ev);
		if (ev.type == PropertyNotify && ev.xproperty.window == win && ev.xproperty.atom == prop)
			return ev.xproperty.time;
	}
}

static int
startincr(Display *dpy, Window win, Atom prop, const Target *t, Atom aincr)
{
	unsigned long total = (unsigned long)t->len;
	int i, slot = -1;

	for (i = 0; i < MAXINCR; i++) {
		if (incrs[i].active && incrs[i].win == win && incrs[i].prop == prop) {
			slot = i;
			break;
		}
		if (!incrs[i].active && slot < 0)
			slot = i;
	}
	if (slot < 0)
		return 0;
	XSelectInput(dpy, win, PropertyChangeMask | StructureNotifyMask);
	XChangeProperty(dpy, win, prop, aincr, 32, PropModeReplace, (unsigned char *)&total, 1);
	incrs[slot].win = win;
	incrs[slot].prop = prop;
	incrs[slot].type = t->atom;
	incrs[slot].data = t->data;
	incrs[slot].len = t->len;
	incrs[slot].off = 0;
	incrs[slot].active = 1;
	return 1;
}

static void
stepincr(Display *dpy, Window win, Atom prop)
{
	int i;

	for (i = 0; i < MAXINCR; i++) {
		size_t n;

		if (!incrs[i].active || incrs[i].win != win || incrs[i].prop != prop)
			continue;
		if (incrs[i].off < incrs[i].len) {
			n = incrs[i].len - incrs[i].off;
			if (n > maxchunk)
				n = maxchunk;
			XChangeProperty(dpy, win, prop, incrs[i].type, 8, PropModeReplace,
			                (unsigned char *)(incrs[i].data + incrs[i].off), (int)n);
			incrs[i].off += n;
		} else {
			XChangeProperty(dpy, win, prop, incrs[i].type, 8, PropModeReplace, NULL, 0);
			incrs[i].active = 0;
		}
		break;
	}
}

static void
dropincr(Window win)
{
	int i;

	for (i = 0; i < MAXINCR; i++)
		if (incrs[i].active && incrs[i].win == win)
			incrs[i].active = 0;
}

static void
reply(Display *dpy, XSelectionRequestEvent *req, Atom atargets, Atom atimestamp, Atom aincr)
{
	XSelectionEvent ev = { 0 };
	Atom prop = req->property != None ? req->property : req->target;
	Atom list[MAXT + 2];
	int i;

	ev.type = SelectionNotify;
	ev.requestor = req->requestor;
	ev.selection = req->selection;
	ev.target = req->target;
	ev.time = req->time;
	ev.property = None;
	if (req->target == atargets) {
		list[0] = atargets;
		list[1] = atimestamp;
		for (i = 0; i < ntargets; i++)
			list[i + 2] = targets[i].atom;
		XChangeProperty(dpy, req->requestor, prop, XA_ATOM, 32, PropModeReplace,
		                (unsigned char *)list, ntargets + 2);
		ev.property = prop;
	} else if (req->target == atimestamp) {
		XChangeProperty(dpy, req->requestor, prop, XA_INTEGER, 32, PropModeReplace,
		                (unsigned char *)&owntime, 1);
		ev.property = prop;
	} else {
		for (i = 0; i < ntargets; i++) {
			if (targets[i].atom != req->target)
				continue;
			if (targets[i].len > maxchunk) {
				if (startincr(dpy, req->requestor, prop, &targets[i], aincr))
					ev.property = prop;
			} else {
				XChangeProperty(dpy, req->requestor, prop, targets[i].atom, 8, PropModeReplace,
				                (unsigned char *)targets[i].data, (int)targets[i].len);
				ev.property = prop;
			}
			break;
		}
	}
	XSendEvent(dpy, req->requestor, False, 0, (XEvent *)&ev);
}

int
main(int argc, char *argv[])
{
	Display *dpy;
	Window win;
	Atom clipboard, atargets, atimestamp, aincr;
	XEvent ev;
	pid_t pid;
	int pfd[2], devnull, i;
	unsigned char ready = 1;
	long mreq;

	if (argc < 3 || argc % 2 == 0 || (argc - 1) / 2 > MAXT)
		die("usage: distro-clipserve TARGET FILE [TARGET FILE ...]");
	for (i = 1; i < argc; i += 2) {
		targets[ntargets].data = slurp(argv[i + 1], &targets[ntargets].len);
		ntargets++;
	}
	if (pipe(pfd) < 0)
		die("cannot create pipe");
	if ((pid = fork()) < 0)
		die("cannot fork");
	if (pid > 0) {
		ssize_t r;

		close(pfd[1]);
		r = read(pfd[0], &ready, 1);
		close(pfd[0]);
		if (r == 1 && ready == 0)
			return 0;
		waitpid(pid, NULL, 0);
		return 1;
	}
	close(pfd[0]);
	setsid();
	if (!(dpy = XOpenDisplay(NULL))) {
		if (write(pfd[1], &ready, 1) < 0) {
		}
		close(pfd[1]);
		die("cannot open display");
	}
	XSetErrorHandler(xerr);
	mreq = XMaxRequestSize(dpy);
	maxchunk = mreq > 0 ? (size_t)mreq * 2 : 65536;
	if (maxchunk > 262144)
		maxchunk = 262144;
	for (i = 0; i < ntargets; i++)
		targets[i].atom = XInternAtom(dpy, argv[1 + 2 * i], False);
	clipboard = XInternAtom(dpy, "CLIPBOARD", False);
	atargets = XInternAtom(dpy, "TARGETS", False);
	atimestamp = XInternAtom(dpy, "TIMESTAMP", False);
	aincr = XInternAtom(dpy, "INCR", False);
	win = XCreateSimpleWindow(dpy, DefaultRootWindow(dpy), 0, 0, 1, 1, 0, 0, 0);
	owntime = gettimestamp(dpy, win, atimestamp);
	XSetSelectionOwner(dpy, clipboard, win, owntime);
	if (XGetSelectionOwner(dpy, clipboard) != win) {
		if (write(pfd[1], &ready, 1) < 0) {
		}
		close(pfd[1]);
		XCloseDisplay(dpy);
		die("cannot own clipboard");
	}
	if ((devnull = open("/dev/null", O_RDWR)) >= 0) {
		dup2(devnull, STDIN_FILENO);
		dup2(devnull, STDOUT_FILENO);
		dup2(devnull, STDERR_FILENO);
		if (devnull > STDERR_FILENO)
			close(devnull);
	}
	ready = 0;
	if (write(pfd[1], &ready, 1) < 0) {
	}
	close(pfd[1]);
	for (;;) {
		XNextEvent(dpy, &ev);
		if (ev.type == SelectionRequest)
			reply(dpy, &ev.xselectionrequest, atargets, atimestamp, aincr);
		else if (ev.type == PropertyNotify && ev.xproperty.state == PropertyDelete)
			stepincr(dpy, ev.xproperty.window, ev.xproperty.atom);
		else if (ev.type == DestroyNotify)
			dropincr(ev.xdestroywindow.window);
		else if (ev.type == SelectionClear)
			break;
	}
	XCloseDisplay(dpy);
	return 0;
}
