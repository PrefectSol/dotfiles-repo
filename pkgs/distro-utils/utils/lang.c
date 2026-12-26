#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static Atom rulesatom = None;

static void
label(Display *dpy, char *out, size_t n)
{
	XkbStateRec st = { 0 };
	Atom type;
	unsigned char *data = NULL;
	unsigned long items, after;
	char *layouts = "us", *p, *s;
	int fmt, i, len;

	if (XkbGetState(dpy, XkbUseCoreKbd, &st) != Success) {
		snprintf(out, n, "??");
		return;
	}
	if (rulesatom == None)
		rulesatom = XInternAtom(dpy, "_XKB_RULES_NAMES", False);
	if (XGetWindowProperty(dpy, DefaultRootWindow(dpy), rulesatom, 0, 1024, False, XA_STRING,
	                       &type, &fmt, &items, &after, &data) == Success &&
	    data && type == XA_STRING && fmt == 8) {
		for (p = (char *)data, i = 0; i < 2 && p < (char *)data + items; i++)
			p += strlen(p) + 1;
		if (p < (char *)data + items && *p)
			layouts = p;
	}
	for (s = layouts, i = 0; i < st.group; i++) {
		if (!(p = strchr(s, ','))) {
			s = "";
			break;
		}
		s = p + 1;
	}
	len = (int)strcspn(s, ",(");
	if ((len == 2 && !strncmp(s, "us", 2)) || (len == 2 && !strncmp(s, "gb", 2)))
		snprintf(out, n, "en");
	else
		snprintf(out, n, "%.2s", len >= 2 ? s : "??");
	if (st.locked_mods & LockMask)
		for (p = out; *p; p++)
			*p = (char)toupper((unsigned char)*p);
	if (data)
		XFree(data);
}

static void
notify(int sig)
{
	char path[300], pdir[300], comm[32];
	struct stat pst;
	struct dirent *e;
	uid_t uid = getuid();
	FILE *fp;
	DIR *d;

	if (!(d = opendir("/proc")))
		return;
	while ((e = readdir(d))) {
		if (!isdigit((unsigned char)e->d_name[0]))
			continue;
		snprintf(pdir, sizeof(pdir), "/proc/%s", e->d_name);
		if (stat(pdir, &pst) < 0 || pst.st_uid != uid)
			continue;
		snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
		if (!(fp = fopen(path, "r")))
			continue;
		if (fgets(comm, sizeof(comm), fp) && !strcmp(comm, "dwmblocks\n"))
			kill((pid_t)atoi(e->d_name), SIGRTMIN + sig);
		fclose(fp);
	}
	closedir(d);
}

int
main(int argc, char *argv[])
{
	Display *dpy;
	XEvent ev;
	char cur[8], last[8] = "";
	int base, op, err, maj = XkbMajorVersion, min = XkbMinorVersion, sig = 3;

	if (!(dpy = XkbOpenDisplay(NULL, &base, &err, &maj, &min, &op))) {
		fputs("distro-lang: cannot open display\n", stderr);
		return 1;
	}
	if (argc < 2 || strcmp(argv[1], "-w")) {
		label(dpy, cur, sizeof(cur));
		puts(cur);
		XCloseDisplay(dpy);
		return 0;
	}
	if (argc > 2) {
		char *end;
		long v;

		errno = 0;
		v = strtol(argv[2], &end, 10);
		if (errno != 0 || end == argv[2] || *end != '\0' || v < 0 || v > SIGRTMAX - SIGRTMIN) {
			fprintf(stderr, "distro-lang: invalid signal offset: %s\n", argv[2]);
			XCloseDisplay(dpy);
			return 1;
		}
		sig = (int)v;
	}
	XkbSelectEventDetails(dpy, XkbUseCoreKbd, XkbStateNotify,
	                      XkbGroupStateMask | XkbModifierLockMask, XkbGroupStateMask | XkbModifierLockMask);
	XkbSelectEvents(dpy, XkbUseCoreKbd, XkbNewKeyboardNotifyMask | XkbMapNotifyMask,
	                XkbNewKeyboardNotifyMask | XkbMapNotifyMask);
	label(dpy, last, sizeof(last));
	for (;;) {
		int xtype;

		XNextEvent(dpy, &ev);
		if (ev.type != base)
			continue;
		xtype = ((XkbEvent *)&ev)->any.xkb_type;
		if (xtype != XkbStateNotify && xtype != XkbNewKeyboardNotify && xtype != XkbMapNotify)
			continue;
		label(dpy, cur, sizeof(cur));
		if (strcmp(cur, last)) {
			strcpy(last, cur);
			notify(sig);
		}
	}
}
