/* See LICENSE file for copyright and license details. */
#include <ctype.h>
#include <errno.h>
#include <locale.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <wctype.h>
#include <sys/select.h>
#include <sys/wait.h>

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#ifdef XINERAMA
#include <X11/extensions/Xinerama.h>
#endif
#include <X11/Xft/Xft.h>
#include <X11/extensions/XTest.h>
#include <Imlib2.h>

#include "drw.h"
#include "util.h"

/* macros */
#define INTERSECT(x,y,w,h,r)  (MAX(0, MIN((x)+(w),(r).x_org+(r).width)  - MAX((x),(r).x_org)) \
                             * MAX(0, MIN((y)+(h),(r).y_org+(r).height) - MAX((y),(r).y_org)))
#define TEXTW(X)              (drw_fontset_getwidth(drw, (X)) + lrpad)

/* enums */
enum { SchemeNorm, SchemeSel, SchemeOut, SchemeNormHl, SchemeSelHl, SchemeHover, SchemeHoverHl, SchemeSep, SchemeDim, SchemeLast };

struct item {
	char *text;
	struct item *left, *right;
	char *path;
	int out, idx, gone;
	double dist;
};

static char text[BUFSIZ] = "";
static char *embed;
static int bh, mw, mh, pad, sep;
static int inputw = 0, promptw;
static int lrpad; /* sum of left and right padding */
static size_t cursor;
static struct item *items = NULL;
static struct item *matches, *matchend;
static struct item *prev, *curr, *next, *sel, *hover, *clicked;
static struct item **matchv = NULL;
static size_t matchvn = 0;
static int mon = -1, screen, preview, reqw, bary, closing, replay;
static int monx, mony, monw, monh, replayx, replayy;
static int prw_cached, gw_cached, ltw_cached, gtw_cached, ellw_cached;
static int ascii_w[128], ascii_init;
static char ppath[4096];
static char **plines;
static int pnlines, pmaxw, pfocus, psel, pscroll, phover = -1;
static char imgcached[4096];
static Imlib_Image pimg;
static int imgcw, imgch, imgboxw, imgboxh;
static KeySym togglekey = NoSymbol;
static const char *delcmd;
static volatile sig_atomic_t killed;
static sigset_t waitmask;
static char popuppath[256];

static Atom clip, utf8;
static Display *dpy;
static Window root, parentwin, win;
static XIM xim;
static XIC xic;

static Drw *drw;
static Clr *scheme[SchemeLast];
static Clr bclr;
static int bclr_alloc;

#include "config.h"

static long
nextcp(const char **s)
{
	const unsigned char *p = (const unsigned char *)*s;
	long c;
	int n, i;

	if (*p < 0x80)
		c = *p, n = 1;
	else if ((*p & 0xe0) == 0xc0)
		c = *p & 0x1f, n = 2;
	else if ((*p & 0xf0) == 0xe0)
		c = *p & 0x0f, n = 3;
	else if ((*p & 0xf8) == 0xf0)
		c = *p & 0x07, n = 4;
	else {
		*s += 1;
		return 0xFFFD;
	}
	for (i = 1; i < n && (p[i] & 0xc0) == 0x80; i++)
		c = (c << 6) | (p[i] & 0x3f);
	*s += i;
	return i == n ? (long)towlower((wint_t)c) : 0xFFFD;
}

static int
fuzzypos(const char *str, const char *pat, int *pos, int max, int *firstc, int *lastc)
{
	const char *s = str, *p = pat, *at;
	long pc;
	int k = 0, ci = 0, fc = 0, lc = 0;

	while (*p) {
		if (*p == ' ') {
			p++;
			continue;
		}
		pc = nextcp(&p);
		for (;;) {
			if (!*s)
				return -1;
			at = s;
			if (nextcp(&s) == pc) {
				if (k == 0)
					fc = ci;
				lc = ci;
				ci++;
				break;
			}
			ci++;
		}
		if (pos && k < max)
			pos[k] = (int)(at - str);
		k++;
	}
	if (firstc)
		*firstc = fc;
	if (lastc)
		*lastc = lc;
	return MIN(k, max);
}

static unsigned int
textw_clamp(const char *str, unsigned int n)
{
	unsigned int w = drw_fontset_getwidth_clamp(drw, str, n) + lrpad;
	return MIN(w, n);
}

static void
appenditem(struct item *item, struct item **list, struct item **last)
{
	if (*last)
		(*last)->right = item;
	else
		*list = item;

	item->left = *last;
	item->right = NULL;
	*last = item;
}

static void
calcoffsets(void)
{
	int i, n;

	if (lines > 0)
		n = lines * bh;
	else
		n = mw - (promptw + inputw + ltw_cached + gtw_cached);
	/* calculate which items will begin the next page and previous page */
	for (i = 0, next = curr; next; next = next->right)
		if ((i += (lines > 0) ? bh : textw_clamp(next->text, n)) > n)
			break;
	for (i = 0, prev = curr; prev && prev->left; prev = prev->left)
		if ((i += (lines > 0) ? bh : textw_clamp(prev->left->text, n)) > n)
			break;
}

static void
onsig(int sig)
{
	(void)sig;
	killed = 1;
}

static void
claimpopup(void)
{
	const char *dir = getenv("XDG_RUNTIME_DIR");
	char path[64], comm[32] = "";
	FILE *fp;
	int pid = 0;

	snprintf(popuppath, sizeof popuppath, "%s/distro-popup.pid", dir ? dir : "/tmp");
	if ((fp = fopen(popuppath, "r"))) {
		if (fscanf(fp, "%d", &pid) != 1)
			pid = 0;
		fclose(fp);
	}
	if ((fp = fopen(popuppath, "w"))) {
		fprintf(fp, "%d\n", getpid());
		fclose(fp);
	}
	if (pid <= 0 || pid == getpid())
		return;
	snprintf(path, sizeof path, "/proc/%d/comm", pid);
	if ((fp = fopen(path, "r"))) {
		if (!fgets(comm, sizeof comm, fp))
			comm[0] = '\0';
		fclose(fp);
		if (!strncmp(comm, "dmenu", 5) || !strncmp(comm, "distro-panel", 12))
			kill(pid, SIGTERM);
	}
}

static void
releasepopup(void)
{
	FILE *fp;
	int pid = 0;

	if (!popuppath[0])
		return;
	if ((fp = fopen(popuppath, "r"))) {
		if (fscanf(fp, "%d", &pid) == 1 && pid == getpid())
			unlink(popuppath);
		fclose(fp);
	}
}

static void
freepreview(void)
{
	int i;

	for (i = 0; i < pnlines; i++)
		free(plines[i]);
	free(plines);
	plines = NULL;
	pnlines = 0;
	pmaxw = 0;
	phover = -1;
	ppath[0] = '\0';
}

static void
resetpreview(void)
{
	pfocus = 0;
	psel = 0;
	pscroll = 0;
	phover = -1;
}

static void
freeimage(void)
{
	if (pimg) {
		imlib_context_set_image(pimg);
		imlib_free_image();
		pimg = NULL;
	}
	imgcached[0] = '\0';
}

static void
cleanup(void)
{
	size_t i;

	freepreview();
	freeimage();
	free(matchv);
	matchv = NULL;
	matchvn = 0;
	XUngrabPointer(dpy, CurrentTime);
	XUngrabKeyboard(dpy, CurrentTime);
	if (xic) {
		XDestroyIC(xic);
		xic = NULL;
	}
	if (xim) {
		XCloseIM(xim);
		xim = NULL;
	}
	if (win) {
		XDestroyWindow(dpy, win);
		win = 0;
	}
	if (bclr_alloc) {
		drw_clr_free(drw, &bclr);
		bclr_alloc = 0;
	}
	for (i = 0; i < SchemeLast; i++)
		drw_scm_free(drw, scheme[i], 2);
	for (i = 0; items && items[i].text; ++i)
		free(items[i].text);
	free(items);
	drw_free(drw);
	XSync(dpy, False);
	XCloseDisplay(dpy);
	releasepopup();
}

static void
drawhighlights(struct item *item, int x, int y, int w)
{
	char buf[sizeof text];
	const char *s, *p;
	int pos[64], k, i, px, cw, prevpos, overflow, limit, rem;
	size_t len;
	static Clr outhl[2];

	if (!*text || (k = fuzzypos(item->text, text, pos, LENGTH(pos), NULL, NULL)) <= 0)
		return;
	if (item == sel && !pfocus)
		drw_setscheme(drw, scheme[SchemeSelHl]);
	else if (item == hover || (item == sel && pfocus))
		drw_setscheme(drw, scheme[SchemeHoverHl]);
	else if (item->out) {
		outhl[ColFg] = scheme[SchemeSel][ColFg];
		outhl[ColBg] = scheme[SchemeOut][ColBg];
		drw_setscheme(drw, outhl);
	} else
		drw_setscheme(drw, scheme[SchemeNormHl]);
	overflow = w > lrpad / 2 &&
	           (int)drw_fontset_getwidth_clamp(drw, item->text, (unsigned int)(w - lrpad / 2 + 1)) > w - lrpad / 2;
	limit = overflow ? w - ellw_cached : w;
	px = lrpad / 2;
	prevpos = 0;
	for (i = 0; i < k; i++) {
		if (pos[i] > prevpos) {
			rem = pos[i] - prevpos;
			p = item->text + prevpos;
			while (rem > 0) {
				len = MIN((size_t)rem, sizeof buf - 1);
				if (len < (size_t)rem)
					while (len > 1 && (((unsigned char)p[len]) & 0xc0) == 0x80)
						len--;
				memcpy(buf, p, len);
				buf[len] = '\0';
				px += (int)drw_fontset_getwidth(drw, buf);
				p += len;
				rem -= (int)len;
			}
		}
		s = item->text + pos[i];
		nextcp(&s);
		len = MIN((size_t)(s - (item->text + pos[i])), sizeof buf - 1);
		memcpy(buf, item->text + pos[i], len);
		buf[len] = '\0';
		cw = (int)drw_fontset_getwidth(drw, buf);
		if (px + cw > limit)
			break;
		drw_text(drw, x + px, y, cw, bh, 0, buf, 0);
		px += cw;
		prevpos = pos[i] + (int)len;
	}
}

static int
drawitem(struct item *item, int x, int y, int w)
{
	int r;

	if (item == sel && !pfocus)
		drw_setscheme(drw, scheme[SchemeSel]);
	else if (item == hover || (item == sel && pfocus))
		drw_setscheme(drw, scheme[SchemeHover]);
	else if (item->out)
		drw_setscheme(drw, scheme[SchemeOut]);
	else
		drw_setscheme(drw, scheme[SchemeNorm]);
	r = drw_text(drw, x, y, w, bh, lrpad / 2, item->text, 0);
	if (item == sel && !pfocus) {
		drw_setscheme(drw, scheme[SchemeNormHl]);
		drw_rect(drw, x, y, 3, bh, 1, 0);
	}
	drawhighlights(item, x, y, w);
	return r;
}

static int
previeww(void)
{
	return (int)((mw - 2 * pad) * previewfrac);
}

static int
isimage(const char *path)
{
	const char *ext = path ? strrchr(path, '.') : NULL;

	return ext && (!strcasecmp(ext, ".png") || !strcasecmp(ext, ".jpg") || !strcasecmp(ext, ".jpeg"));
}

static int
pushplinen(int *cap, const char *s, size_t len)
{
	char **tmp;
	int ncap;

	if (pnlines >= *cap) {
		ncap = *cap ? *cap * 2 : 64;
		if (!(tmp = realloc(plines, ncap * sizeof *plines)))
			return 0;
		plines = tmp;
		*cap = ncap;
	}
	if (!(plines[pnlines] = strndup(s, len)))
		return 0;
	pnlines++;
	return 1;
}

static void
loadpreview(const char *path, int w)
{
	char *line = NULL, *p, *q;
	size_t lcap = 0;
	ssize_t llen;
	FILE *fp;
	int maxw = w - lrpad, cap = 0, oom = 0;

	if (!path || isimage(path) || maxw <= 0) {
		freepreview();
		return;
	}
	if (!strcmp(ppath, path) && pmaxw == w)
		return;
	freepreview();
	if (!(fp = fopen(path, "r")))
		return;
	if (!ascii_init) {
		char b[2] = { 0, 0 };
		int c;

		for (c = 32; c < 127; c++) {
			b[0] = (char)c;
			ascii_w[c] = (int)drw_fontset_getwidth(drw, b);
		}
		ascii_init = 1;
	}
	snprintf(ppath, sizeof ppath, "%s", path);
	pmaxw = w;
	psel = 0;
	pscroll = 0;
	while (pnlines < 2000 && !oom && (llen = getline(&line, &lcap, fp)) != -1) {
		while (llen > 0 && (line[llen - 1] == '\n' || line[llen - 1] == '\r'))
			line[--llen] = '\0';
		p = line;
		if (!strncmp(p, "file://", 7))
			p += 7;
		for (q = p; *q; q++)
			if ((unsigned char)*q < ' ')
				*q = ' ';
		if (!*p) {
			if (!pushplinen(&cap, "", 0))
				oom = 1;
			continue;
		}
		while (*p && pnlines < 2000) {
			size_t len = 0, clen;
			int curw = 0, cw;
			char ch[8];

			for (q = p; *q; ) {
				const char *s = q;
				if ((unsigned char)*q < 128) {
					clen = 1;
					cw = ascii_w[(unsigned char)*q];
					s = q + 1;
				} else {
					nextcp(&s);
					clen = (size_t)(s - q);
					if (clen >= sizeof ch)
						break;
					memcpy(ch, q, clen);
					ch[clen] = '\0';
					cw = (int)drw_fontset_getwidth(drw, ch);
				}
				if (len && curw + cw > maxw)
					break;
				curw += cw;
				len += clen;
				q = (char *)s;
			}
			if (!len)
				break;
			if (!pushplinen(&cap, p, len)) {
				oom = 1;
				break;
			}
			p += len;
		}
	}
	free(line);
	fclose(fp);
}

static void
previewmove(int delta)
{
	int vis = lines > 0 ? (int)lines : 1;

	if (pnlines <= 0)
		return;
	psel += delta;
	if (psel < 0)
		psel = 0;
	if (psel >= pnlines)
		psel = pnlines - 1;
	if (psel < pscroll)
		pscroll = psel;
	else if (psel >= pscroll + vis)
		pscroll = psel - vis + 1;
	if (pscroll < 0)
		pscroll = 0;
}

static void
drawtextfile(const char *path, int x, int y, int w, int h)
{
	int row, n = h / bh, idx;

	loadpreview(path, w);
	if (pnlines <= 0)
		return;
	if (psel >= pnlines)
		psel = pnlines - 1;
	if (pscroll > pnlines - n)
		pscroll = MAX(0, pnlines - n);
	for (row = 0; row < n && pscroll + row < pnlines; row++) {
		idx = pscroll + row;
		if (pfocus && idx == psel)
			drw_setscheme(drw, scheme[SchemeSel]);
		else if (idx == phover)
			drw_setscheme(drw, scheme[SchemeHover]);
		else
			drw_setscheme(drw, scheme[SchemeNorm]);
		drw_text(drw, x, y + row * bh, w, bh, lrpad / 2, plines[idx], 0);
		if (pfocus && idx == psel) {
			drw_setscheme(drw, scheme[SchemeNormHl]);
			drw_rect(drw, x, y + row * bh, 3, bh, 1, 0);
		}
	}
}

static void
drawimage(const char *path, int x, int y, int w, int h)
{
	Imlib_Image src;
	int sw, sh;

	if (w <= 0 || h <= 0)
		return;
	if (strcmp(imgcached, path) || imgboxw != w || imgboxh != h) {
		freeimage();
		snprintf(imgcached, sizeof(imgcached), "%s", path);
		imgboxw = w;
		imgboxh = h;
		if (!(src = imlib_load_image(path)))
			return;
		imlib_context_set_image(src);
		sw = imlib_image_get_width();
		sh = imlib_image_get_height();
		if (sw <= 0 || sh <= 0) {
			imlib_free_image();
			return;
		}
		imgcw = w;
		imgch = (int)((double)sh * w / sw + 0.5);
		if (imgch > h) {
			imgch = h;
			imgcw = (int)((double)sw * h / sh + 0.5);
		}
		imgcw = MAX(imgcw, 1);
		imgch = MAX(imgch, 1);
		imlib_context_set_anti_alias(1);
		pimg = imlib_create_cropped_scaled_image(0, 0, sw, sh, imgcw, imgch);
		imlib_free_image();
	}
	if (!pimg)
		return;
	imlib_context_set_image(pimg);
	imlib_context_set_drawable(drw->drawable);
	imlib_render_image_on_drawable(x + (w - imgcw) / 2, y + (h - imgch) / 2);
}

static void
drawpreview(int x, int y, int w, int h)
{
	int p = pad / 2;

	drw_setscheme(drw, scheme[SchemeSep]);
	drw_rect(drw, x, y, 1, h, 1, 0);
	if (!sel || !sel->path) {
		freepreview();
		return;
	}
	if (isimage(sel->path)) {
		freepreview();
		drawimage(sel->path, x + 1 + p, y + p, w - 1 - p, h - 2 * p);
	} else
		drawtextfile(sel->path, x + 1 + p, y, w - 1 - p, h);
}

static void
drawmenu(void)
{
	unsigned int curpos;
	struct item *item;
	int x = pad, y = pad, iw = mw - 2 * pad, w, prw = prw_cached, gw = gw_cached, ly;

	drw_setscheme(drw, scheme[SchemeNorm]);
	drw_rect(drw, 0, 0, mw, mh, 1, 1);

	if (prw) {
		drw_setscheme(drw, scheme[SchemeDim]);
		drw_text(drw, mw - pad - prw, y, prw, bh, 0, prompt, 0);
	}
	drw_setscheme(drw, scheme[SchemeNormHl]);
	drw_text(drw, x, y, gw, bh, 0, "> ", 0);
	x += gw;
	w = iw - gw - (prw ? prw + pad : 0);
	if (w < 0)
		w = 0;
	drw_setscheme(drw, scheme[SchemeNorm]);
	drw_text(drw, x, y, w, bh, 0, text, 0);

	curpos = TEXTW(text) - TEXTW(&text[cursor]);
	if ((int)curpos < w) {
		drw_setscheme(drw, scheme[SchemeNormHl]);
		drw_rect(drw, x + curpos, y + (bh - drw->fonts->h) / 2 + 2, 2, drw->fonts->h - 4, 1, 0);
	}

	if (lines > 0) {
		drw_setscheme(drw, scheme[SchemeSep]);
		drw_rect(drw, pad, y + bh + sep / 2, iw, 1, 1, 0);
		ly = y + bh + sep;
		w = preview ? iw - previeww() - pad / 2 : iw;
		for (item = curr; item != next; item = item->right, ly += bh)
			drawitem(item, pad, ly, w);
		if (preview)
			drawpreview(pad + w + pad / 2, y + bh + sep, previeww(), lines * bh);
	} else if (matches) {
		x += inputw;
		w = ltw_cached;
		if (curr->left) {
			drw_setscheme(drw, scheme[SchemeNorm]);
			drw_text(drw, x, y, w, bh, lrpad / 2, "<", 0);
		}
		x += w;
		for (item = curr; item != next; item = item->right)
			x = drawitem(item, x, y, textw_clamp(item->text, mw - pad - x - gtw_cached));
		if (next) {
			w = gtw_cached;
			drw_setscheme(drw, scheme[SchemeNorm]);
			drw_text(drw, mw - pad - w, y, w, bh, lrpad / 2, ">", 0);
		}
	}
	drw_map(drw, win, 0, 0, mw, mh);
}

static void
grabfocus(void)
{
	struct timespec ts = { .tv_sec = 0, .tv_nsec = 10000000  };
	Window focuswin;
	int i, revertwin;

	for (i = 0; i < 100; ++i) {
		XGetInputFocus(dpy, &focuswin, &revertwin);
		if (focuswin == win)
			return;
		XSetInputFocus(dpy, win, RevertToParent, CurrentTime);
		nanosleep(&ts, NULL);
	}
	die("cannot grab focus");
}

static void
grabkeyboard(void)
{
	struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000000  };
	int i;

	if (embed)
		return;
	/* try to grab keyboard, we may have to wait for another process to ungrab */
	for (i = 0; i < 1000; i++) {
		if (XGrabKeyboard(dpy, DefaultRootWindow(dpy), True, GrabModeAsync,
		                  GrabModeAsync, CurrentTime) == GrabSuccess)
			return;
		nanosleep(&ts, NULL);
	}
	die("cannot grab keyboard");
}

static int
distcmp(const void *a, const void *b)
{
	const struct item *x = *(struct item *const *)a, *y = *(struct item *const *)b;

	if (x->dist != y->dist)
		return x->dist < y->dist ? -1 : 1;
	return x->idx - y->idx;
}

static void
match(void)
{
	struct item *item;
	size_t n = 0, i;
	int m, fc, lc;

	matches = matchend = NULL;
	for (item = items; item && item->text; item++) {
		if (item->gone)
			continue;
		if (!*text) {
			appenditem(item, &matches, &matchend);
			continue;
		}
		if ((m = fuzzypos(item->text, text, NULL, 64, &fc, &lc)) < 0)
			continue;
		item->dist = m > 0 ? log(fc + 2) + (lc - fc - m + 1) : 0;
		item->idx = item - items;
		if (n == matchvn && !(matchv = realloc(matchv, (matchvn = matchvn ? matchvn * 2 : 256) * sizeof *matchv)))
			die("cannot realloc %zu bytes:", matchvn * sizeof *matchv);
		matchv[n++] = item;
	}
	if (*text) {
		qsort(matchv, n, sizeof *matchv, distcmp);
		for (i = 0; i < n; i++)
			appenditem(matchv[i], &matches, &matchend);
	}
	curr = sel = matches;
	hover = NULL;
	clicked = NULL;
	resetpreview();
	calcoffsets();
}

static void
insert(const char *str, ssize_t n)
{
	if (strlen(text) + n > sizeof text - 1)
		return;
	/* move existing text out of the way, insert new text, and update cursor */
	memmove(&text[cursor + n], &text[cursor], sizeof text - cursor - MAX(n, 0));
	if (n > 0)
		memcpy(&text[cursor], str, n);
	cursor += n;
	match();
}

static size_t
nextrune(int inc)
{
	ssize_t n;

	/* return location of next utf8 rune in the given direction (+1 or -1) */
	for (n = cursor + inc; n + inc >= 0 && (text[n] & 0xc0) == 0x80; n += inc)
		;
	return n;
}

static void
movewordedge(int dir)
{
	if (dir < 0) { /* move cursor to the start of the word*/
		while (cursor > 0 && strchr(worddelimiters, text[nextrune(-1)]))
			cursor = nextrune(-1);
		while (cursor > 0 && !strchr(worddelimiters, text[nextrune(-1)]))
			cursor = nextrune(-1);
	} else { /* move cursor to the end of the word */
		while (text[cursor] && strchr(worddelimiters, text[cursor]))
			cursor = nextrune(+1);
		while (text[cursor] && !strchr(worddelimiters, text[cursor]))
			cursor = nextrune(+1);
	}
}

static int
xerror(Display *d, XErrorEvent *e)
{
	(void)d;
	(void)e;
	return 0;
}

static int
shotwindow(void)
{
	Window r, p, *c = NULL;
	XWindowAttributes a;
	XClassHint h = { NULL, NULL };
	unsigned int n, i;
	int found = 0;

	if (!XQueryTree(dpy, DefaultRootWindow(dpy), &r, &p, &c, &n))
		return 0;
	for (i = 0; i < n && !found; i++) {
		h.res_name = h.res_class = NULL;
		if (!XGetWindowAttributes(dpy, c[i], &a) || a.map_state != IsViewable || !XGetClassHint(dpy, c[i], &h))
			continue;
		found = h.res_class && !strcmp(h.res_class, shotclass);
		if (h.res_name)
			XFree(h.res_name);
		if (h.res_class)
			XFree(h.res_class);
	}
	if (c)
		XFree(c);
	return found;
}

static void
grabpointer(void)
{
	struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000000 };
	int i;

	if (embed)
		return;
	for (i = 0; i < 1000; i++) {
		if (XGrabPointer(dpy, win, False, ButtonPressMask | ButtonReleaseMask | PointerMotionMask,
		                 GrabModeAsync, GrabModeAsync, None, None, CurrentTime) == GrabSuccess)
			return;
		nanosleep(&ts, NULL);
	}
}

static int
statusarea(int x, int y)
{
	static Atom prop;
	Atom type;
	unsigned long n, after, i;
	unsigned char *data = NULL;
	int fmt, hit = 0;
	long *v;

	if (!prop)
		prop = XInternAtom(dpy, "_DWM_BLOCKS", False);

	if (x < monx || x >= monx + monw || y < mony || y >= bary ||
	    XGetWindowProperty(dpy, root, prop, 0, 96, False, XA_CARDINAL, &type, &fmt,
	                       &n, &after, &data) != Success || !data)
		return 0;
	if (fmt == 32 && n >= 3 && n % 3 == 0) {
		v = (long *)data;
		hit = x >= v[0] && x < v[n - 3] + v[n - 2];
		for (i = 0; i < n; i += 3)
			hit |= x >= v[i] && x < v[i] + v[i + 1];
	}
	XFree(data);
	return hit;
}

static void
passkey(XKeyEvent *ev)
{
	XUngrabPointer(dpy, CurrentTime);
	XUngrabKeyboard(dpy, CurrentTime);
	XTestFakeKeyEvent(dpy, ev->keycode, False, CurrentTime);
	XTestFakeKeyEvent(dpy, ev->keycode, True, CurrentTime);
	XTestFakeKeyEvent(dpy, ev->keycode, False, CurrentTime);
	XSync(dpy, False);
}

static int
ispopupkey(KeySym k)
{
	return k == XK_space || k == XK_v || k == XK_l || k == XK_Tab;
}

static void
handoff(void)
{
	struct timespec end, now, ts;
	int fd = ConnectionNumber(dpy);
	fd_set fds;
	XEvent ev;

	clock_gettime(CLOCK_MONOTONIC, &end);
	end.tv_nsec += 350000000;
	if (end.tv_nsec >= 1000000000) {
		end.tv_sec++;
		end.tv_nsec -= 1000000000;
	}
	while (!killed) {
		while (XPending(dpy)) {
			XNextEvent(dpy, &ev);
			if (ev.type == Expose && ev.xexpose.count == 0)
				drw_map(drw, win, 0, 0, mw, mh);
		}
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (now.tv_sec > end.tv_sec || (now.tv_sec == end.tv_sec && now.tv_nsec >= end.tv_nsec))
			break;
		ts.tv_sec = end.tv_sec - now.tv_sec;
		ts.tv_nsec = end.tv_nsec - now.tv_nsec;
		if (ts.tv_nsec < 0) {
			ts.tv_sec--;
			ts.tv_nsec += 1000000000;
		}
		FD_ZERO(&fds);
		FD_SET(fd, &fds);
		pselect(fd + 1, &fds, NULL, NULL, &ts, &waitmask);
	}
	cleanup();
	exit(1);
}

static void
shotwait(int full)
{
	struct timespec ts = { .tv_sec = 0, .tv_nsec = 50000000 };
	int fd = ConnectionNumber(dpy);
	int i, seen = 0, limit = full ? 4 : 20, maxseen = 1200;
	fd_set fds;
	XEvent ev;

	for (i = 0; !killed && (seen ? i < maxseen : i < limit); i++) {
		while (XPending(dpy)) {
			XNextEvent(dpy, &ev);
			if (ev.type == Expose && ev.xexpose.count == 0)
				drw_map(drw, win, 0, 0, mw, mh);
		}
		if (shotwindow())
			seen = 1;
		else if (seen)
			break;
		FD_ZERO(&fds);
		FD_SET(fd, &fds);
		pselect(fd + 1, &fds, NULL, NULL, &ts, &waitmask);
	}
}

static void
regrab(void)
{
	struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000000 };
	int i;

	for (i = 0; i < 10000 && !killed; i++) {
		if (XGrabKeyboard(dpy, DefaultRootWindow(dpy), True, GrabModeAsync,
		                  GrabModeAsync, CurrentTime) == GrabSuccess) {
			grabpointer();
			return;
		}
		pselect(0, NULL, NULL, NULL, &ts, &waitmask);
	}
	cleanup();
	exit(1);
}

static void
removesel(void)
{
	struct item *it;
	pid_t pid;
	int pos = 0;

	if (!sel)
		return;
	if (sel->path && (pid = fork()) == 0) {
		if (dpy)
			close(ConnectionNumber(dpy));
		execl("/bin/sh", "sh", "-c", delcmd, "sh", sel->path, (char *)NULL);
		_exit(127);
	} else if (sel->path && pid > 0)
		while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
			;
	for (it = matches; it && it != sel; it = it->right)
		pos++;
	sel->gone = 1;
	freepreview();
	match();
	if (!matches) {
		cleanup();
		exit(1);
	}
	for (sel = matches; pos > 0 && sel->right; pos--) {
		sel = sel->right;
		if (sel == next) {
			curr = next;
			calcoffsets();
		}
	}
	clicked = NULL;
}

static void
keypress(XKeyEvent *ev)
{
	char buf[64];
	int len;
	KeySym ksym = NoSymbol;
	Status status;

	ksym = XLookupKeysym(ev, 0);
	if ((ksym >= 0x1008ff00 && ksym <= 0x1008ffff) || (ev->state & Mod4Mask && ksym >= XK_F1 && ksym <= XK_F12)) {
		passkey(ev);
		regrab();
		return;
	}
	if (ksym == XK_Print) {
		passkey(ev);
		shotwait((ev->state & ShiftMask) != 0);
		if (killed) {
			cleanup();
			exit(1);
		}
		regrab();
		drawmenu();
		return;
	}
	if (ev->state & Mod4Mask) {
		if (IsModifierKey(ksym))
			return;
		if (ksym != togglekey || (ev->state & (ShiftMask | ControlMask | Mod1Mask))) {
			passkey(ev);
			if (ispopupkey(ksym) && !(ev->state & (ShiftMask | ControlMask | Mod1Mask)))
				handoff();
		}
		cleanup();
		exit(1);
	}
	if (delcmd && ev->state & ControlMask && (ksym == XK_Delete || ksym == XK_KP_Delete)) {
		if (ev->state & ShiftMask) {
			cleanup();
			exit(11);
		}
		removesel();
		goto draw;
	}
	if (xic) {
		len = XmbLookupString(xic, ev, buf, sizeof buf, &ksym, &status);
		switch (status) {
		default:
			return;
		case XLookupChars:
			goto insert;
		case XLookupKeySym:
		case XLookupBoth:
			break;
		}
	} else {
		len = XLookupString(ev, buf, sizeof buf, &ksym, NULL);
	}

	if (ev->state & ControlMask) {
		switch(ksym) {
		case XK_a: ksym = XK_Home;      break;
		case XK_b: ksym = XK_Left;      break;
		case XK_c: ksym = XK_Escape;    break;
		case XK_d: ksym = XK_Delete;    break;
		case XK_e: ksym = XK_End;       break;
		case XK_f: ksym = XK_Right;     break;
		case XK_g: ksym = XK_Escape;    break;
		case XK_h: ksym = XK_BackSpace; break;
		case XK_i: ksym = XK_Tab;       break;
		case XK_j: /* fallthrough */
		case XK_J: /* fallthrough */
		case XK_m: /* fallthrough */
		case XK_M: ksym = XK_Return; ev->state &= ~ControlMask; break;
		case XK_n: ksym = XK_Down;      break;
		case XK_p: ksym = XK_Up;        break;

		case XK_k: /* delete right */
			text[cursor] = '\0';
			match();
			break;
		case XK_u: /* delete left */
			insert(NULL, 0 - cursor);
			break;
		case XK_w: /* delete word */
			while (cursor > 0 && strchr(worddelimiters, text[nextrune(-1)]))
				insert(NULL, nextrune(-1) - cursor);
			while (cursor > 0 && !strchr(worddelimiters, text[nextrune(-1)]))
				insert(NULL, nextrune(-1) - cursor);
			break;
		case XK_y: /* paste selection */
		case XK_Y:
			XConvertSelection(dpy, (ev->state & ShiftMask) ? clip : XA_PRIMARY,
			                  utf8, utf8, win, CurrentTime);
			return;
		case XK_Left:
		case XK_KP_Left:
			pfocus = 0;
			movewordedge(-1);
			goto draw;
		case XK_Right:
		case XK_KP_Right:
			pfocus = 0;
			movewordedge(+1);
			goto draw;
		case XK_Return:
		case XK_KP_Enter:
			break;
		case XK_bracketleft:
			cleanup();
			exit(1);
		default:
			return;
		}
	} else if (ev->state & Mod1Mask) {
		switch(ksym) {
		case XK_b:
			pfocus = 0;
			movewordedge(-1);
			goto draw;
		case XK_f:
			pfocus = 0;
			movewordedge(+1);
			goto draw;
		case XK_g: ksym = XK_Home;  break;
		case XK_G: ksym = XK_End;   break;
		case XK_h: ksym = XK_Up;    break;
		case XK_j: ksym = XK_Next;  break;
		case XK_k: ksym = XK_Prior; break;
		case XK_l: ksym = XK_Down;  break;
		default:
			return;
		}
	}

	if (pfocus) {
		switch (ksym) {
		case XK_Escape:
		case XK_Left:
		case XK_KP_Left:
		case XK_h:
			pfocus = 0;
			goto draw;
		case XK_Up:
		case XK_KP_Up:
		case XK_k:
			previewmove(-1);
			goto draw;
		case XK_Down:
		case XK_KP_Down:
		case XK_j:
			previewmove(+1);
			goto draw;
		case XK_Prior:
		case XK_KP_Prior:
			previewmove(-(int)(lines > 0 ? lines : 1));
			goto draw;
		case XK_Next:
		case XK_KP_Next:
			previewmove((int)(lines > 0 ? lines : 1));
			goto draw;
		case XK_Home:
		case XK_KP_Home:
			previewmove(-pnlines);
			goto draw;
		case XK_End:
		case XK_KP_End:
			previewmove(pnlines);
			goto draw;
		case XK_Return:
		case XK_KP_Enter:
			break;
		default:
			pfocus = 0;
			break;
		}
	}

	switch(ksym) {
	default:
insert:
		if (len > 0 && !iscntrl((unsigned char)*buf))
			insert(buf, len);
		break;
	case XK_Delete:
	case XK_KP_Delete:
		if (text[cursor] == '\0')
			return;
		cursor = nextrune(+1);
		/* fallthrough */
	case XK_BackSpace:
		if (cursor == 0)
			return;
		insert(NULL, nextrune(-1) - cursor);
		break;
	case XK_End:
	case XK_KP_End:
		if (text[cursor] != '\0') {
			cursor = strlen(text);
			break;
		}
		if (next) {
			/* jump to end of list and position items in reverse */
			curr = matchend;
			calcoffsets();
			curr = prev;
			calcoffsets();
			while (next && (curr = curr->right))
				calcoffsets();
		}
		sel = matchend;
		clicked = NULL;
		break;
	case XK_Escape:
		cleanup();
		exit(1);
	case XK_Home:
	case XK_KP_Home:
		if (sel == matches) {
			cursor = 0;
			break;
		}
		sel = curr = matches;
		clicked = NULL;
		calcoffsets();
		break;
	case XK_Left:
	case XK_KP_Left:
		if (cursor > 0 && (!sel || !sel->left || lines > 0)) {
			cursor = nextrune(-1);
			break;
		}
		if (lines > 0)
			return;
	case XK_Up:
	case XK_KP_Up:
		if (sel && sel->left && (sel = sel->left)->right == curr) {
			curr = prev;
			calcoffsets();
		}
		clicked = NULL;
		break;
	case XK_Next:
	case XK_KP_Next:
		if (!next)
			return;
		sel = curr = next;
		clicked = NULL;
		calcoffsets();
		break;
	case XK_Prior:
	case XK_KP_Prior:
		if (!prev)
			return;
		sel = curr = prev;
		clicked = NULL;
		calcoffsets();
		break;
	case XK_Return:
	case XK_KP_Enter:
		if (sel && !(ev->state & ShiftMask) && sel->path)
			printf("%s\t%s\n", sel->text, sel->path);
		else
			puts((sel && !(ev->state & ShiftMask)) ? sel->text : text);
		if (!(ev->state & ControlMask)) {
			cleanup();
			exit(0);
		}
		if (sel)
			sel->out = 1;
		break;
	case XK_Right:
	case XK_KP_Right:
		if (text[cursor] != '\0') {
			cursor = nextrune(+1);
			break;
		}
		if (preview && lines > 0 && sel && sel->path) {
			loadpreview(sel->path, previeww() - 1 - pad / 2);
			if (pnlines > 0) {
				pfocus = 1;
				goto draw;
			}
		}
		if (lines > 0)
			return;
	case XK_Down:
	case XK_KP_Down:
		if (sel && sel->right && (sel = sel->right) == next) {
			curr = next;
			calcoffsets();
		}
		clicked = NULL;
		break;
	case XK_Tab:
		if (!sel)
			return;
		cursor = strnlen(sel->text, sizeof text - 1);
		memcpy(text, sel->text, cursor);
		text[cursor] = '\0';
		match();
		break;
	}

draw:
	drawmenu();
}

static void
paste(void)
{
	char *p, *q;
	int di;
	unsigned long dl;
	Atom da;

	/* we have been given the current selection, now insert it into input */
	if (XGetWindowProperty(dpy, win, utf8, 0, (sizeof text / 4) + 1, False,
	                   utf8, &da, &di, &dl, &dl, (unsigned char **)&p)
	    == Success && p) {
		insert(p, (q = strchr(p, '\n')) ? q - p : (ssize_t)strlen(p));
		XFree(p);
	}
	drawmenu();
}

static void
readstdin(void)
{
	char *line = NULL;
	size_t i, itemsiz = 0, linesiz = 0;
	ssize_t len;

	/* read each line from stdin and add it to the item list */
	for (i = 0; (len = getline(&line, &linesiz, stdin)) != -1; i++) {
		if (i + 1 >= itemsiz) {
			itemsiz += 256;
			if (!(items = realloc(items, itemsiz * sizeof(*items))))
				die("cannot realloc %zu bytes:", itemsiz * sizeof(*items));
		}
		if (line[len - 1] == '\n')
			line[len - 1] = '\0';
		if (!(items[i].text = strdup(line)))
			die("strdup:");
		items[i].path = NULL;
		if (preview && (items[i].path = strchr(items[i].text, '\t')))
			*items[i].path++ = '\0';
		items[i].out = items[i].gone = 0;
	}
	free(line);
	if (items)
		items[i].text = NULL;
	if (!preview)
		lines = MIN(lines, i);
}

static void
confirm(void)
{
	if (!sel)
		return;
	if (sel->path)
		printf("%s\t%s\n", sel->text, sel->path);
	else
		puts(sel->text);
	cleanup();
	exit(0);
}

static int
updatehover(int x, int y)
{
	struct item *item, *nh = NULL;
	int iw = mw - 2 * pad, lw, ly = pad + bh + sep, r, nph = -1;

	if (lines > 0 && y >= ly && y < ly + (int)lines * bh) {
		lw = preview ? iw - previeww() - pad / 2 : iw;
		r = (y - ly) / bh;
		if (x >= pad && x < pad + lw) {
			for (item = curr; item && item != next && r > 0; item = item->right, r--)
				;
			if (item && item != next)
				nh = item;
		} else if (preview && pnlines > 0 && x >= pad + lw + pad / 2 && x < mw - pad) {
			if (pscroll + r < pnlines)
				nph = pscroll + r;
		}
	}
	if (nh != hover || nph != phover) {
		hover = nh;
		phover = nph;
		return 1;
	}
	return 0;
}

static void
motionnotify(XMotionEvent *ev)
{
	XEvent e;

	while (XCheckTypedEvent(dpy, MotionNotify, &e))
		*ev = e.xmotion;
	if (updatehover(ev->x, ev->y))
		drawmenu();
}

static void
buttonpress(XButtonEvent *ev)
{
	struct item *item;
	int x = ev->x, y = ev->y, b = ev->button, iw = mw - 2 * pad, lw, ly = pad + bh + sep, r, idx;

	if (x < 0 || y < 0 || x >= mw || y >= mh) {
		if (b <= Button3) {
			closing = b;
			replay = ev->x_root >= monx && ev->x_root < monx + monw &&
			         ev->y_root >= mony && ev->y_root < bary;
			replayx = ev->x_root;
			replayy = ev->y_root;
		}
		return;
	}
	lw = preview ? iw - previeww() - pad / 2 : iw;
	if (b == Button4 || b == Button5) {
		int delta = b == Button4 ? -1 : +1;
		int inpreview = preview && pnlines > 0 && x >= pad + lw + pad / 2 && x < mw - pad;

		if (inpreview) {
			if (pfocus) {
				previewmove(delta);
			} else {
				int vis = lines > 0 ? (int)lines : 1;
				int maxsc = MAX(0, pnlines - vis);
				pscroll = MAX(0, MIN(maxsc, pscroll + delta));
				if (psel < pscroll)
					psel = pscroll;
				else if (psel >= pscroll + vis)
					psel = pscroll + vis - 1;
			}
			updatehover(x, y);
			drawmenu();
			return;
		}
		if (delta < 0) {
			if (sel && sel->left && (sel = sel->left)->right == curr) {
				curr = prev;
				calcoffsets();
			}
		} else if (sel && sel->right && (sel = sel->right) == next) {
			curr = next;
			calcoffsets();
		}
		clicked = NULL;
		resetpreview();
		updatehover(x, y);
		drawmenu();
		return;
	}
	if (b != Button1 || lines <= 0 || y < ly || y >= ly + (int)lines * bh)
		return;
	r = (y - ly) / bh;
	if (x >= pad && x < pad + lw) {
		for (item = curr; item && item != next && r > 0; item = item->right, r--)
			;
		if (!item || item == next)
			return;
		if (item == sel && item == clicked && !pfocus)
			confirm();
		sel = item;
		clicked = item;
		resetpreview();
		drawmenu();
		return;
	}
	if (preview && x >= pad + lw + pad / 2 && x < mw - pad) {
		if (sel && sel->path)
			loadpreview(sel->path, previeww() - 1 - pad / 2);
		idx = pscroll + r;
		if (pnlines <= 0 || idx >= pnlines)
			return;
		if (pfocus && idx == psel)
			confirm();
		pfocus = 1;
		psel = idx;
		drawmenu();
	}
}

static void
buttonrelease(XButtonEvent *ev)
{
	int b = closing, onstatus;

	if (!b || ev->button != (unsigned)b)
		return;
	closing = 0;
	if (replay) {
		onstatus = statusarea(replayx, replayy);
		XUngrabPointer(dpy, CurrentTime);
		XUngrabKeyboard(dpy, CurrentTime);
		XWarpPointer(dpy, None, root, 0, 0, 0, 0, replayx, replayy);
		XTestFakeButtonEvent(dpy, b, True, CurrentTime);
		XTestFakeButtonEvent(dpy, b, False, CurrentTime);
		XSync(dpy, False);
		if (onstatus)
			handoff();
	}
	cleanup();
	exit(1);
}

static void
run(void)
{
	XEvent ev;
	int fd = ConnectionNumber(dpy);
	fd_set fds;

	while (!killed) {
		while (!killed && XPending(dpy)) {
			XNextEvent(dpy, &ev);
			if (XFilterEvent(&ev, win))
				continue;
			switch(ev.type) {
			case DestroyNotify:
				if (ev.xdestroywindow.window != win)
					break;
				cleanup();
				exit(1);
			case Expose:
				if (ev.xexpose.count == 0)
					drw_map(drw, win, 0, 0, mw, mh);
				break;
			case FocusIn:
				if (ev.xfocus.window != win)
					grabfocus();
				break;
			case KeyPress:
				keypress(&ev.xkey);
				break;
			case ButtonPress:
				buttonpress(&ev.xbutton);
				break;
			case ButtonRelease:
				buttonrelease(&ev.xbutton);
				break;
			case MotionNotify:
				motionnotify(&ev.xmotion);
				break;
			case SelectionNotify:
				if (ev.xselection.property == utf8)
					paste();
				break;
			case VisibilityNotify:
				if (ev.xvisibility.state != VisibilityUnobscured)
					XRaiseWindow(dpy, win);
				break;
			}
		}
		if (killed)
			break;
		FD_ZERO(&fds);
		FD_SET(fd, &fds);
		pselect(fd + 1, &fds, NULL, NULL, NULL, &waitmask);
	}
	cleanup();
	exit(1);
}

static int
barbottom(int mx, int my, int mw, int mh)
{
	Window r, p, *c = NULL;
	XWindowAttributes a;
	XClassHint h = { NULL, NULL };
	unsigned int n, i;
	int bottom = my;

	if (!XQueryTree(dpy, root, &r, &p, &c, &n))
		return bottom;
	for (i = 0; i < n; i++) {
		h.res_name = h.res_class = NULL;
		if (!XGetWindowAttributes(dpy, c[i], &a) || a.map_state != IsViewable || !XGetClassHint(dpy, c[i], &h))
			continue;
		if (h.res_class && !strcmp(h.res_class, "dwm") &&
		    a.x >= mx && a.x < mx + mw && a.y >= my && a.y < my + mh / 2 && a.y + a.height > bottom)
			bottom = a.y + a.height;
		if (h.res_name)
			XFree(h.res_name);
		if (h.res_class)
			XFree(h.res_class);
	}
	if (c)
		XFree(c);
	return bottom;
}

static void
setup(void)
{
	int x, y, i, j;
	unsigned int du;
	XSetWindowAttributes swa;
	Window w, dw, *dws;
	XWindowAttributes wa;
	XClassHint ch = {"dmenu", "dmenu"};
#ifdef XINERAMA
	XineramaScreenInfo *info = NULL;
	Window pw;
	int a, di, n = 0, area = 0;
#endif
	for (j = 0; j < SchemeLast; j++)
		scheme[j] = drw_scm_create(drw, colors[j], 2);

	clip = XInternAtom(dpy, "CLIPBOARD",   False);
	utf8 = XInternAtom(dpy, "UTF8_STRING", False);

	bh = drw->fonts->h + barpad;
	pad = 2 * drw_fontset_getwidth(drw, "0");
	sep = bh / 2;
	mh = 2 * pad + bh + (lines > 0 ? sep + lines * bh : 0);
	prw_cached = (prompt && *prompt) ? (int)drw_fontset_getwidth(drw, prompt) : 0;
	gw_cached = (int)drw_fontset_getwidth(drw, "> ");
	ltw_cached = (int)TEXTW("<");
	gtw_cached = (int)TEXTW(">");
	ellw_cached = (int)drw_fontset_getwidth(drw, "...");
#ifdef XINERAMA
	i = 0;
	if (parentwin == root && (info = XineramaQueryScreens(dpy, &n)) && n > 0) {
		XGetInputFocus(dpy, &w, &di);
		if (mon >= 0 && mon < n)
			i = mon;
		else if (w != root && w != PointerRoot && w != None) {
			do {
				if (XQueryTree(dpy, (pw = w), &dw, &w, &dws, &du) && dws)
					XFree(dws);
			} while (w != root && w != pw);
			if (XGetWindowAttributes(dpy, pw, &wa))
				for (j = 0; j < n; j++)
					if ((a = INTERSECT(wa.x, wa.y, wa.width, wa.height, info[j])) > area) {
						area = a;
						i = j;
					}
		}
		if (mon < 0 && !area && XQueryPointer(dpy, root, &dw, &dw, &x, &y, &di, &di, &du)) {
			for (i = 0; i < n; i++)
				if (INTERSECT(x, y, 1, 1, info[i]) != 0)
					break;
			if (i == n)
				i = 0;
		}

		monw = info[i].width;
		monh = info[i].height;
		monx = info[i].x_org;
		mony = info[i].y_org;

		mw = MIN(monw - 2 * (gap + inset) - 2 * border, reqw > 0 ? reqw : maxwidth);
		bary = barbottom(monx, mony, monw, monh);
		x = monx + gap + inset;
		y = topbar ? bary + gap + inset : mony + monh - mh - gap - inset - 2 * border;
		XFree(info);
	} else
#endif
	{
#ifdef XINERAMA
		if (info)
			XFree(info);
#endif
		if (!XGetWindowAttributes(dpy, parentwin, &wa))
			die("could not get embedding window attributes: 0x%lx",
			    parentwin);
		monx = 0;
		mony = 0;
		monw = wa.width;
		monh = wa.height;
		mw = MIN(wa.width - 2 * (gap + inset) - 2 * border, reqw > 0 ? reqw : maxwidth);
		bary = barbottom(0, 0, wa.width, wa.height);
		x = gap + inset;
		y = topbar ? bary + gap + inset : wa.height - mh - gap - inset - 2 * border;
	}
	if (mw < 1)
		mw = 1;
	promptw = prw_cached ? MAX(prw_cached + lrpad, (int)(promptchars * drw_fontset_getwidth(drw, "0")) + lrpad) : 0;
	inputw = mw / 3;
	match();

	swa.override_redirect = True;
	swa.background_pixel = scheme[SchemeNorm][ColBg].pixel;
	swa.event_mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask | VisibilityChangeMask;
	win = XCreateWindow(dpy, root, x, y, mw, mh, embed ? 0 : border,
	                    CopyFromParent, CopyFromParent, CopyFromParent,
	                    CWOverrideRedirect | CWBackPixel | CWEventMask, &swa);
	drw_clr_create(drw, &bclr, bordercolor);
	bclr_alloc = 1;
	XSetWindowBorder(dpy, win, bclr.pixel);
	XSetClassHint(dpy, win, &ch);

	if ((xim = XOpenIM(dpy, NULL, NULL, NULL)))
		xic = XCreateIC(xim, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
		                XNClientWindow, win, XNFocusWindow, win, NULL);

	imlib_context_set_display(dpy);
	imlib_context_set_visual(DefaultVisual(dpy, screen));
	imlib_context_set_colormap(DefaultColormap(dpy, screen));
	drw_resize(drw, mw, mh);
	drawmenu();
	XMapRaised(dpy, win);
	XSync(dpy, False);
	grabpointer();
	if (embed) {
		XReparentWindow(dpy, win, parentwin, x, y);
		XSelectInput(dpy, parentwin, FocusChangeMask | SubstructureNotifyMask);
		if (XQueryTree(dpy, parentwin, &dw, &w, &dws, &du) && dws) {
			for (i = 0; i < du && dws[i] != win; ++i)
				XSelectInput(dpy, dws[i], FocusChangeMask);
			XFree(dws);
		}
		grabfocus();
	}
}

static void
usage(void)
{
	die("usage: dmenu [-bfiPv] [-l lines] [-p prompt] [-fn font] [-m monitor]\n"
	    "             [-nb color] [-nf color] [-sb color] [-sf color] [-w windowid]\n"
	    "             [-W width] [-K togglekey] [-d deletecmd]");
}

int
main(int argc, char *argv[])
{
	XWindowAttributes wa;
	int i, fast = 0;

	for (i = 1; i < argc; i++)
		if (!strcmp(argv[i], "-v")) {
			puts("dmenu-"VERSION);
			exit(0);
		} else if (!strcmp(argv[i], "-b"))
			topbar = 0;
		else if (!strcmp(argv[i], "-f"))
			fast = 1;
		else if (!strcmp(argv[i], "-i"))
			;
		else if (!strcmp(argv[i], "-P"))
			preview = 1;
		else if (i + 1 == argc)
			usage();
		else if (!strcmp(argv[i], "-l")) {
			long v = strtol(argv[++i], NULL, 10);
			lines = v > 0 ? (unsigned int)v : 0;
		} else if (!strcmp(argv[i], "-m"))
			mon = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-p"))
			prompt = argv[++i];
		else if (!strcmp(argv[i], "-fn"))
			fonts[0] = argv[++i];
		else if (!strcmp(argv[i], "-nb"))
			colors[SchemeNorm][ColBg] = argv[++i];
		else if (!strcmp(argv[i], "-nf"))
			colors[SchemeNorm][ColFg] = argv[++i];
		else if (!strcmp(argv[i], "-sb"))
			colors[SchemeSel][ColBg] = argv[++i];
		else if (!strcmp(argv[i], "-sf"))
			colors[SchemeSel][ColFg] = argv[++i];
		else if (!strcmp(argv[i], "-w"))
			embed = argv[++i];
		else if (!strcmp(argv[i], "-K"))
			togglekey = XStringToKeysym(argv[++i]);
		else if (!strcmp(argv[i], "-W"))
			reqw = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-d"))
			delcmd = argv[++i];
		else
			usage();

	if (!setlocale(LC_CTYPE, "") || !XSupportsLocale())
		fputs("warning: no locale support\n", stderr);
	if (!(dpy = XOpenDisplay(NULL)))
		die("cannot open display");
	XSetErrorHandler(xerror);
	screen = DefaultScreen(dpy);
	root = RootWindow(dpy, screen);
	if (!embed || !(parentwin = strtol(embed, NULL, 0)))
		parentwin = root;
	if (!XGetWindowAttributes(dpy, parentwin, &wa))
		die("could not get embedding window attributes: 0x%lx",
		    parentwin);
	drw = drw_create(dpy, screen, root, wa.width, wa.height);
	if (!drw_fontset_create(drw, fonts, LENGTH(fonts)))
		die("no fonts could be loaded.");
	lrpad = drw->fonts->h;

#ifdef __OpenBSD__
	if (pledge("stdio rpath", NULL) == -1)
		die("pledge");
#endif

	if (fast && !isatty(0)) {
		claimpopup();
		grabkeyboard();
		readstdin();
	} else {
		readstdin();
		claimpopup();
		grabkeyboard();
	}
	{
		struct sigaction sa = { .sa_handler = onsig };
		sigset_t block;

		sigemptyset(&sa.sa_mask);
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
		sigemptyset(&block);
		sigaddset(&block, SIGTERM);
		sigaddset(&block, SIGINT);
		sigprocmask(SIG_BLOCK, &block, &waitmask);
		sigdelset(&waitmask, SIGTERM);
		sigdelset(&waitmask, SIGINT);
	}
	setup();
	run();

	return 1;
}
