#include <X11/Xlib.h>
#include <X11/extensions/Xfixes.h>
#include <stdio.h>

int
main(void)
{
	Display *dpy;
	XEvent ev;
	int base, err, maj = 4, min = 0;

	if (!(dpy = XOpenDisplay(NULL)))
		return 1;
	if (!XFixesQueryExtension(dpy, &base, &err) || !XFixesQueryVersion(dpy, &maj, &min)) {
		XCloseDisplay(dpy);
		return 1;
	}
	XFixesSelectSelectionInput(dpy, DefaultRootWindow(dpy), XInternAtom(dpy, "CLIPBOARD", False),
	                           XFixesSetSelectionOwnerNotifyMask | XFixesSelectionWindowDestroyNotifyMask |
	                           XFixesSelectionClientCloseNotifyMask);
	for (;;) {
		XFixesSelectionNotifyEvent *sev;

		XNextEvent(dpy, &ev);
		if (ev.type != base + XFixesSelectionNotify)
			continue;
		sev = (XFixesSelectionNotifyEvent *)&ev;
		if (puts(sev->subtype == XFixesSetSelectionOwnerNotify && sev->owner != None ? "set" : "gone") == EOF ||
		    fflush(stdout) == EOF || ferror(stdout))
			break;
	}
	XCloseDisplay(dpy);
	return 0;
}
