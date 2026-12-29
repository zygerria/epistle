/* The screen. Only this thread draws and owns the lists; everything slow is a job for a worker. */
#include <ctype.h>
#include <errno.h>
#include <glob.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

#include "epistle.h"
#include "screen.h"

enum { LIST = 1, VIEW = 2, REVIEW = 4 };

static int mode = LIST, shown;
static bool threads = true, quitting, headers_shown, want_html;
static char *message;
static bool is_error;
static volatile sig_atomic_t stop;
static bool cover = true;                /* before the first folder: only questions, under the name */

/* the open mail */
static View *view;
static uint32_t view_uid, wanted;
static int view_top, nlines;
static char *view_find;
typedef struct { size_t off, len; int style; } Line;
static Line *lines;

/* the draft on the review screen, and drafts that wait for it */
static Draft *draft, *held[32];
static int nheld, sending, review_top;
typedef struct { char *who; Key key; } Lock;
static Lock *locks;
static int nlocks;
static bool own;

static Account *A(void) { return accounts[shown]; }
static Folder *base(void) { return A()->nf ? A()->f[A()->cur] : NULL; }
static Folder *F(void) { Folder *f = base(); return f && f->found ? f->found : f; }

static void say(bool err, const char *f, ...) __attribute__((format(printf, 2, 3)));
static void say(bool err, const char *f, ...)
{
	va_list ap;
	char *s;

	va_start(ap, f);
	if (vasprintf(&s, f, ap) < 0)
		abort();
	va_end(ap);
	set(&message, clean(s));
	if (isupper((unsigned char)*message) && islower((unsigned char)message[1]) && !starts(message, "Tor "))
		*message = tolower((unsigned char)*message);
	free(s);
	is_error = err;
}

static int wrap(const Buf *t, int w, Line **out);

static void beep(void) { putchar('\a'); fflush(stdout); }

/* ---- drawing ---- */

/* colours are the terminal's own, so that its theme decides. No red: many themes make it too dark to read */
enum { LOUD = REVERSE | BOLD };
static unsigned pen;
static int LINES, COLS, edge;           /* edge: the first column a field may not use */

/* what a click does: k presses a key, f opens a folder, m a mail, c marks it, l a link, a a file, i a line of a sheet */
static struct Hit { int y, x, h, w, kind, a, n; } hits[512];
static int nhits, my, mx;               /* where the mouse was */

static void hit(int y, int x, int h, int w, int kind, int a, int n)
{
	if (nhits < (int)(sizeof hits / sizeof *hits))
		hits[nhits++] = (struct Hit){ y, x, h, w, kind, a, n };
}

static struct Hit *hit_at(int y, int x)
{
	for (struct Hit *h = hits + nhits; h-- > hits;)
		if (y >= h->y && y < h->y + h->h && x >= h->x && x < h->x + h->w)
			return h;
	return NULL;
}

/* only what can be shown, so that no mail can drive the terminal */
static Buf shown_(const char *s, size_t n)
{
	const char *end = s + n;
	Buf b = {0};
	uint32_t c;

	add(&b, "", 0);
	while (s < end && *s) {
		s += utf8(s, end, &c);
		if (printable(c))
			addu(&b, c);
	}
	return b;
}

/* writes at most w columns. Returns the columns used */
static int put(int y, int x, int w, const char *s, size_t n)
{
	Buf b = shown_(s, n);
	int used = scr_text(y, x, w, b.s, b.n, pen);

	bfree(&b);
	return used;
}

static int width(const char *s)
{
	Buf b = shown_(s, strlen(s));
	int w = scr_width(b.s, b.n);

	bfree(&b);
	return w;
}

/* the same for a whole string, with … where it was cut */
static int puts_at(int y, int x, int w, const char *s)
{
	int used;

	if (w <= 0)
		return 0;
	if (width(s) <= w)
		return put(y, x, w, s, strlen(s));
	used = put(y, x, w - 1, s, strlen(s));
	return used + put(y, x + used, 1, "…", 3);
}

static void rule(int y, int x, int w)
{
	pen = DIM;
	for (int i = 0; i < w; i++)
		put(y, x + i, 1, "─", 3);
}

static long now(void)                   /* milliseconds */
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000;
}

/* ---- where everything goes ---- */

typedef struct { int y, x, h, w; } Box;
static Box pane_side, pane_list, pane_mail;           /* folders, mails, and the open mail or the draft; h or w is 0 when out of sight */

static bool tight(void) { return LINES < 10 || COLS < 40; }     /* no room for frames */
static Box inside(Box b) { return tight() || !b.w ? b : (Box){ b.y + 1, b.x + 1, b.h - 2, b.w - 2 }; }
static int side(void) { return COLS >= 100 ? 24 : COLS >= 76 ? 20 : 0; }

/* a wide window has room for the open mail next to the others */
static void layout(void)
{
	Box all = { 1, side(), LINES - 2, COLS - side() };

	pane_side = (Box){ 1, 0, LINES - 2, side() };
	pane_list = pane_mail = all;
	if (mode == VIEW && all.w >= 130) {
		pane_list.w = all.w * 2 / 5;
		pane_mail.x += pane_list.w;
		pane_mail.w -= pane_list.w;
	} else if (mode == LIST) {
		pane_mail.w = 0;
	} else {
		pane_list.w = 0;
	}
}

static void frame(Box b, const char *name, const char *note, bool active)
{
	Buf a = shown_(name, strlen(name)), z = shown_(note, strlen(note));

	if (b.w && !tight())
		scr_box(b.y, b.x, b.h, b.w, a.s, z.s, active ? ACCENT : DIM);
	bfree(&a);
	bfree(&z);
}

static const char *const routes[] = { "direct", "tor", "i2p", "proxy" };

static int new_mail(const Account *a)
{
	int n = 0;

	for (int k = 0; k < a->nf; k++)
		if (a->f[k]->unread > 0 && a->f[k]->role != R_TRASH && a->f[k]->role != R_JUNK)
			n += a->f[k]->unread;
	return n;
}

static bool broken(const Account *a) { return a->state_text && (starts(a->state_text, "offline") || starts(a->state_text, "refused")); }

/* something is on its way: what the wheel turns for */
static const char *busy(void)
{
	return sending ? "sending" : broken(A()) ? NULL : wanted ? "opening" : F() && F()->busy ? "loading" :
	    A()->state_text && *A()->state_text ? A()->state_text : NULL;
}

static const char *wheel(void)
{
	static const char *const turn[] = { "⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏" };

	return turn[now() / 100 % 10];
}

/* the accounts in one line at the top, with the network and address of the open one at its end */
static void draw_accounts(void)
{
	int x = 1, from = shown, w = 0, right, end;
	Account *a = A();
	bool state = a->state_text && *a->state_text;
	char *s = state ? sdup(a->state_text) : fmt("%s  %s", routes[a->route], a->address);

	/* however many accounts there are, the open one and its network stay in sight */
	end = COLS - (width(s) + 5 < COLS / 3 ? width(s) + 5 : COLS / 3);
	while (from >= 0 && (w += width(accounts[from]->title) + 9) < end)
		from--;
	for (int i = from < 0 ? 0 : from == shown ? shown : from + 1; i < naccounts && x < end; i++) {
		int fresh = new_mail(accounts[i]), was = x;
		char *t = fmt(" %d %s ", i + 1, accounts[i]->title);

		pen = i == shown ? LOUD : broken(accounts[i]) ? WARN : TEXT;
		x += puts_at(0, x, end - x, t);
		free(t);
		if (fresh) {
			t = fmt(" %d", fresh);
			pen = ACCENT | BOLD;
			x += puts_at(0, x, end - x, t);
			free(t);
		}
		hit(0, was, 1, x - was, 'f', i, 0);
		x += 2;
	}
	right = COLS - 1 - width(s) > x + 2 ? COLS - 1 - width(s) : x + 2;
	pen = broken(a) ? WARN : DIM;
	puts_at(0, right, COLS - 1 - right, s);
	if (!state && a->route != DIRECT) {
		pen = GOOD | BOLD;
		puts_at(0, right, COLS - 1 - right, routes[a->route]);
	}
	pen = broken(a) ? WARN : a->route == DIRECT ? DIM : GOOD;
	put(0, right - 2, 1, state && !broken(a) ? wheel() : broken(a) ? "○" : "●", 3);
	free(s);
}

static void draw_side(void)
{
	Account *a = A();
	Box b = inside(pane_side);
	int skip = a->cur > b.h - 1 ? a->cur - b.h + 1 : 0;

	if (!b.w)
		return;
	frame(pane_side, a->title, "", false);
	for (int k = skip; k < a->nf && k - skip < b.h; k++) {
		Folder *f = a->f[k];
		int y = b.y + k - skip;
		unsigned row = k == a->cur ? REVERSE : 0;
		char n[16] = "";

		if (f->unread > 0)
			snprintf(n, sizeof n, "%d", f->unread);
		scr_fill(y, b.x, 1, b.w, row);
		pen = row | (f->select ? 0 : DIM) | (f->unread > 0 ? BOLD : 0);
		puts_at(y, b.x + 1, b.w - 3 - (int)strlen(n), f->name);
		pen = row | BOLD | (row ? 0 : ACCENT);
		puts_at(y, b.x + b.w - 1 - (int)strlen(n), 8, n);
		hit(y, b.x, 1, b.w, 'f', shown, k);
	}
}

static void lower(char *s)
{
	for (; *s; s++)
		*s = tolower((unsigned char)*s);
}

static void when(time_t t, char *b, size_t n)
{
	time_t now = time(NULL);
	struct tm a, z;

	localtime_r(&t, &a);
	localtime_r(&now, &z);
	strftime(b, n, a.tm_year != z.tm_year ? "%Y-%m" : a.tm_yday != z.tm_yday ? "%d %b" : "%H:%M", &a);
	lower(b);
}

static char *person(const char *list, char **addr)      /* a short name, and the address behind it */
{
	char *n, *e, *r;

	if (!list || !next_addr(&list, &n, &e)) {
		*addr = sdup("");
		return sdup("(nobody)");
	}
	*addr = clean(e);
	r = *n ? sdup(n) : sdup(*addr);
	free(n);
	free(e);
	return r;
}

static int list_rows = 1;

/* the folder at the left of the frame, and where we are in it at the right */
static void folder_frame(Box b, bool active)
{
	Folder *f = F();
	Buf name = {0}, note = {0};

	adds(&name, f ? f->name : "");
	adds(&note, "");
	if (f && f->query)
		addf(&name, "  search: %s", f->query);
	if (f && base()->unread > 0 && !f->query)
		addf(&note, "%d unread  ", base()->unread);
	if (f && f->n)
		addf(&note, "%d/%d%s", f->cur + 1, f->n, f->more ? "+" : "");
	frame(b, name.s, note.s, active);
	bfree(&name);
	bfree(&note);
}

/* a word in the middle of an empty frame */
static void middle(Box b, const char *sign, const char *s)
{
	pen = ACCENT;
	put(b.y + b.h / 2 - 1, b.x + b.w / 2, 1, sign, strlen(sign));
	pen = DIM;
	puts_at(b.y + b.h / 2, b.x + (width(s) < b.w ? (b.w - width(s)) / 2 : 0), b.w, s);
}

static void draw_list(void)
{
	Folder *f = F();
	Box b = inside(pane_list);
	int y = b.y, nw = b.w / 4 > 24 ? 24 : b.w / 4, dates = b.w >= 44 ? 8 : 0;
	char d[64];

	if (!b.w)
		return;
	folder_frame(pane_list, mode == LIST);
	list_rows = b.h > 1 ? b.h : 1;
	if (!f || !f->n) {
		bool wait = !f || f->busy || !f->loaded;

		if (wait && broken(A()))
			middle(b, "○", "not connected");
		else
			middle(b, wait ? wheel() : "·", wait ? "loading" : f->query ? "nothing found, esc goes back" : "no mail here");
		return;
	}
	f->cur = f->cur >= f->n ? f->n - 1 : f->cur < 0 ? 0 : f->cur;
	/* two mails stay in sight above and below */
	if (f->top > f->cur - 2)
		f->top = f->cur > 2 ? f->cur - 2 : 0;
	if (f->top < f->cur + 3 - list_rows)
		f->top = f->cur + 3 - list_rows;
	if (f->top > f->n - list_rows)
		f->top = f->n > list_rows ? f->n - list_rows : 0;
	if (f->top > f->cur)            /* a window too low for that */
		f->top = f->cur;
	for (int i = f->top; i < f->n && y < b.y + b.h; i++, y++) {
		Msg *m = f->m[i];
		bool cur = i == f->cur, unread = !(m->flags & SEEN);
		unsigned row = cur ? REVERSE : 0, faint = cur || unread ? row : DIM;
		int c = b.x + 4, r = b.x + b.w - dates - 4;             /* the signs, then the date */
		char *addr, *who = person(f->role == R_SENT || f->role == R_DRAFTS ? m->to : m->from, &addr);

		scr_fill(y, b.x, 1, b.w, row);
		hit(y, b.x, 1, b.w, 'm', 0, i);
		hit(y, b.x, 1, 4, 'c', 0, i);
		pen = row | (cur ? 0 : ACCENT) | BOLD;
		put(y, b.x + 1, 1, m->marked ? "✓" : " ", 3);
		put(y, b.x + 2, 1, unread ? "•" : " ", 3);
		pen = row | (unread ? BOLD : 0);
		puts_at(y, c, nw, who);
		c += nw + 2;
		if (threads && m->depth) {
			int k = (m->depth > 6 ? 6 : m->depth) * 2;

			pen = cur ? row : DIM;
			put(y, c + k - 2, 1, "╰", 3);
			c += k;
		}
		pen = faint | (unread ? BOLD : 0);
		puts_at(y, c, r - c, *m->subject ? m->subject : "(no subject)");
		pen = row | (cur ? 0 : m->encrypted ? GOOD : DIM);
		put(y, r + 1, 1, m->encrypted ? "e" : m->attach ? "+" : " ", 1);
		pen = row;
		put(y, r + 2, 1, m->flags & ANSWERED ? "←" : " ", 3);
		pen = row | (cur ? 0 : WARN) | BOLD;
		put(y, r + 3, 1, m->flags & FLAGGED ? "!" : " ", 1);
		when(m->date, d, sizeof d);
		pen = cur ? row : DIM;
		puts_at(y, b.x + b.w - 1 - width(d), dates, dates ? d : "");
		free(who);
		free(addr);
	}
	scr_bar(b.y, b.x + b.w, b.h, f->top, f->n);
}

/* cuts text into screen lines */
static int wrap(const Buf *t, int w, Line **out)
{
	Line *l = NULL;
	int n = 0;
	bool sig = false, diff = strstr(t->s, "\ndiff --git ") || strstr(t->s, "\n--- a/");

	if (w < 10)
		w = 10;
	for (const char *p = t->s, *end = t->s + t->n; p < end;) {
		const char *nl = memchr(p, '\n', end - p), *s = p;
		int style = 0;

		if (!nl)
			nl = end;
		if (*p >= 1 && *p <= 3)
			style = *s++;
		else if (nl - p == 3 && !memcmp(p, "-- ", 3))
			sig = true;
		if (!style && *p == '>') {
			style = 10;
			for (const char *q = p; q < nl && (*q == '>' || *q == ' '); q++)
				style += *q == '>';
		} else if (!style && diff && strchr("+-@", *p)) {
			style = *p == '+' ? 30 : *p == '-' ? 31 : 32;
		} else if (!style && sig) {
			style = 20;
		}
		do {
			const char *q = s, *space = NULL;
			int used = 0;
			uint32_t c;

			while (q < nl) {
				int k = utf8(q, nl, &c), cw = printable(c) ? wcwidth(c) : 0;

				if (used + cw > w)
					break;
				if (c == ' ')
					space = q;
				used += cw;
				q += k;
			}
			if (q < nl && space && space > s)
				q = space;
			l = grow(l, (n + 1) * sizeof *l);
			l[n++] = (Line){ s - t->s, q - s, style };
			s = q;
			while (s < nl && q < nl && *s == ' ')
				s++;
		} while (s < nl);
		p = nl + 1;
	}
	free(*out);
	*out = l;
	return n;
}

static int page_width(void) { int w = inside(pane_mail).w - 4; return w > 88 ? 88 : w < 10 ? 10 : w; }

static void style(int s)
{
	pen = s == 1 ? GOOD | BOLD : s == 30 ? GOOD : s == 2 ? LOUD : s == 3 || s == 20 || (s > 11 && s < 20) ? DIM :
	    s == 11 || s == 32 ? ACCENT : s == 31 ? WARN : TEXT;
}

static int field(int y, int x, const char *name, const char *v)
{
	unsigned was = pen;

	if (!v || !*v)
		return y;
	pen = DIM;
	puts_at(y, x, 9, name);
	pen = was;
	puts_at(y, x + 9, edge - x - 9, v);
	return y + 1;
}

static char *size(size_t n) { return n < 10000 ? fmt("%zu B", n) : n < 10u << 20 ? fmt("%zu KB", n >> 10) : fmt("%zu MB", n >> 20); }

/* links in a line of text can be seen and clicked: https://.. and [3] behind the words of an HTML link */
static void mark_links(int y, int x, const char *p, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		size_t k = 0;
		int at = -1;
		char *before;

		if (p[i] == '[' && i + 1 < n && isdigit((unsigned char)p[i + 1])) {
			at = atoi(p + i + 1) - 1;
			for (k = 1; i + k < n && p[i + k] != ']'; k++)
				if (!isdigit((unsigned char)p[i + k]) && p[i + k] != '!')
					break;
			if (i + k++ >= n || p[i + k - 1] != ']' || at >= view->links.n)
				at = -1;
		} else if (n - i > 8 && !memcmp(p + i, "http", 4)) {
			k = strcspn(p + i, " \n<>\"|");
			k = k > n - i ? n - i : k;
			while (k && strchr(".,;:!?)]'*_", p[i + k - 1]))
				k--;
			for (int l = 0; l < view->links.n && at < 0; l++)
				if (k > 10 && !strncmp(view->links.v[l], p + i, k))
					at = l;
		}
		if (at < 0)
			continue;
		before = sndup(p, i);
		pen = ACCENT | UNDERLINE;
		hit(y, x + width(before), 1, put(y, x + width(before), edge - x, p + i, k), 'l', 0, at);
		free(before);
		i += k - 1;
	}
}

static int view_height = 1;

static void draw_view(void)
{
	Box b = inside(pane_mail);
	int x = b.x + 2, y = b.y, room = b.w - 13, n;
	char *addr, *who = person(view->from, &addr), *to = addrs(view->to), *cc = addrs(view->cc), *s, d[64] = "";
	const char *a;
	time_t t = parse_date(view->date ? view->date : "");
	struct tm tm;
	Line *l = NULL;

	edge = b.x + b.w - 2;
	if (pane_list.w)
		frame(pane_mail, "", "", true);
	else
		folder_frame(pane_mail, true);
	pen = BOLD;
	puts_at(y++, x, edge - x, *view->subject ? view->subject : "(no subject)");
	/* the address tells a false sender from a real one: the name gives way to it, and if it must be cut its end stays */
	pen = DIM;
	puts_at(y, x, 9, "from");
	n = 0;
	if (strcmp(who, addr) && room - width(addr) > 5) {
		pen = ACCENT | BOLD;
		n = puts_at(y, x + 9, room - width(addr) - 2, who) + 2;
	}
	for (a = addr; *a && width(a) + (a > addr) > room; a++)
		;
	while ((*a & 0xc0) == 0x80)
		a++;
	pen = 0;
	if (a > addr)
		put(y, x + 9 + n++, 1, "…", 3);
	puts_at(y++, x + 9 + n, room, a);
	y = field(y, x, "to", *to ? to : "(nobody)");
	y = field(y, x, "cc", cc);
	if (t) {
		localtime_r(&t, &tm);
		strftime(d, sizeof d, "%A %d %B %Y, %H:%M", &tm);
		lower(d);
	}
	y = field(y, x, "date", d);
	free(who);
	free(addr);
	free(to);
	free(cc);
	if (view->sig.note || view->partial) {
		const char *note = view->sig.note ? view->sig.note : "only parts of this mail are signed or encrypted, see below";
		Buf t = { .s = (char *)note, .n = strlen(note) };

		pen = DIM;
		put(y, x, 3, "pgp", 3);
		n = wrap(&t, room, &l);
		for (int i = 0; i < n && i < 3; i++) {  /* its end says whether the key is checked: never cut it */
			style(view->sig.note ? ((view->sig.encrypted ? view->sig.decrypted : view->sig.good) &&
			    !(view->sig.signed_ && !view->sig.good) ? 1 : 2) : 3);
			put(y++, x + 9, room, note + l[i].off, l[i].len);
		}
		free(l);
	}
	for (int i = 0, c = x + 9; i < view->natt; i++) {
		const Part *p = view->att[i];
		char *z = size(p->len);
		bool rest = i == 7 && view->natt > 8;
		int w;

		if (!i) {
			pen = DIM;
			put(y, x, 5, "files", 5);
		}
		s = rest ? fmt("and %d more, s shows them", view->natt - 7) : fmt("%.*s, %s", 60, p->name && *p->name ? p->name : p->type, z);
		w = width(s);
		if (c > x + 9 && c + w > edge) {
			c = x + 9;
			y++;
		}
		pen = ACCENT | UNDERLINE;
		w = puts_at(y, c, edge - c, s);
		hit(y, c, 1, w, rest ? 'k' : 'a', 's', i);
		c += w + 2;
		free(z);
		free(s);
		if (i == view->natt - 1 || rest) {
			y++;
			break;
		}
	}
	if (view->remote || view->receipt || (view->both && !view->html)) {
		Buf n = {0};

		if (view->remote)
			addf(&n, "%d remote picture%s not loaded. ", view->remote, view->remote > 1 ? "s" : "");
		if (view->receipt)
			adds(&n, "wants a read receipt, not sent. ");
		if (view->both && !view->html)
			adds(&n, "v shows the html version.");
		pen = 0;
		y = field(y, x, "note", n.s);
		bfree(&n);
	}
	rule(y++, x, edge - x);
	view_height = b.y + b.h - y > 1 ? b.y + b.h - y : 1;
	if (view_top > nlines - view_height)
		view_top = nlines - view_height;
	if (view_top < 0)
		view_top = 0;
	for (int i = 0; i < view_height && view_top + i < nlines; i++) {
		const char *p;

		l = &lines[view_top + i];
		p = view->text.s + l->off;
		style(l->style);
		if (view_find && find(p, l->len, view_find))
			pen |= REVERSE;
		put(y + i, x, edge + 2 - x, p, l->len);
		mark_links(y + i, x, p, l->len);
	}
	scr_bar(y, b.x + b.w, view_height, view_top, nlines);
}

static const char *lockword(const Lock *l)
{
	return l->key.fpr ? l->key.trust == 'f' || l->key.trust == 'u' ? "key checked" : "key not checked, compare it with its owner" :
	    l->key.trust == '2' ? "several unchecked keys, trust one in gpg" : "no key, l looks for one";
}

static void draw_review(void)
{
	Box in = inside(pane_mail);
	int x = in.x + 2, y = in.y, end = in.y + in.h, n;
	Buf b = {0};
	Line *l = NULL;

	edge = in.x + in.w - 2;
	frame(pane_mail, draft->sending ? "sending" : "ready to send", "", true);
	pen = TEXT;
	y = field(y, x, "from", draft->from);
	y = field(y, x, "to", *draft->to ? draft->to : "(nobody yet)");
	y = field(y, x, "cc", draft->cc);
	y = field(y, x, "bcc", draft->bcc);
	pen = BOLD;
	y = field(y, x, "subject", *draft->subject ? draft->subject : "(none)");
	pen = (draft->a->route == DIRECT ? TEXT : GOOD);
	y = field(y, x, "network", routes[draft->a->route]);
	pen = (draft->sign ? own ? GOOD : WARN : TEXT);
	hit(y, x, 1, 40, 'k', 's', 0);
	y = field(y, x, "sign", draft->sign ? own ? "yes" : "yes, but there is no secret key for this address" : "no");
	pen = (draft->encrypt ? GOOD : draft->secret ? WARN : TEXT);
	hit(y, x, 1, 40, 'k', 'x', 0);
	y = field(y, x, "encrypt", draft->encrypt ? "yes, the subject too" : draft->secret ? "NO, though it quotes encrypted mail" : "no");
	for (int i = 0; i < nlocks && draft->encrypt; i++) {
		char *s = fmt("%s: %s%s%.16s", locks[i].who, lockword(&locks[i]), locks[i].key.fpr ? ", " : "",
		    locks[i].key.fpr ? locks[i].key.fpr + strlen(locks[i].key.fpr) - 16 : "");

		pen = (locks[i].key.fpr && strchr("fu", locks[i].key.trust) ? GOOD : WARN);
		puts_at(y++, x + 9, edge - x - 9, s);
		free(s);
	}
	for (int i = 0; i < draft->att.n; i++) {
		char num[24], *path = sndup(draft->att.v[i], strcspn(draft->att.v[i], "\n")), *t = att_type(draft->att.v[i]), *z, *s;
		struct stat st = {0};
		bool pic = !strcmp(t, "image/jpeg") || !strcmp(t, "image/png");

		stat(path, &st);
		z = size(st.st_size);
		snprintf(num, sizeof num, "file %d", i + 1);
		s = fmt("%s  %s%s", att_name(draft->att.v[i]), z, !pic ? "" : draft->keepmeta ? ", WITH place and camera data" :
		    ", place and camera data removed");
		pen = (pic && draft->keepmeta ? WARN : TEXT);
		y = field(y, x, num, s);
		free(z);
		free(s);
		free(t);
		free(path);
	}
	rule(y++, x, edge - x);
	add(&b, draft->body, strlen(draft->body));
	n = wrap(&b, page_width(), &l);
	if (review_top > n - 1)
		review_top = n ? n - 1 : 0;
	for (int i = review_top; i < n && y < end; i++, y++) {
		style(l[i].style > 3 ? l[i].style : 0);
		put(y, x, edge + 2 - x, b.s + l[i].off, l[i].len);
	}
	free(l);
	bfree(&b);
}

/* ---- undo ---- */

/* Mails that left the screen, but whose move the server is not told of yet: z only has to put them back */
#define UNDO_SECONDS 10
static struct Gone { Folder *f; Account *a; Job j; Msg **m; int unread; long until; } gone;

static bool is_gone(const Folder *f, uint32_t uid)
{
	for (int i = 0; f == gone.f && i < gone.j.n; i++)
		if (gone.m[i]->uid == uid)
			return true;
	return false;
}

/* too late to undo: do it */
static void settle(void)
{
	if (!gone.f)
		return;
	gone.f = NULL;
	for (int i = 0; i < gone.j.n; i++)
		msg_free(gone.m[i]);
	free(gone.m);
	job(gone.a, gone.j);
}

/* "^k go to|? keys": the keys can be clicked. What does not fit is left out */
static void hints(int y, int x, int end, const char *s)
{
	while (*s) {
		const char *word = strchr(s, ' ');
		size_t n = strcspn(s, "|");

		if (x + (int)n > end)
			return;
		hit(y, x, 1, n, 'k', !strncmp(s, "enter", 5) ? '\n' : !strncmp(s, "space", 5) ? ' ' : *s == '^' ? s[1] & 31 : *s, 0);
		pen = ACCENT | BOLD;
		x += put(y, x, COLS - x, s, word - s);
		pen = DIM;
		x += put(y, x, COLS - x, word, s + n - word) + 2;
		s += n + (s[n] == '|');
	}
}

/* at the right of the last line: what is going on, or how long a move can still be undone. Returns where it begins */
static int draw_state(void)
{
	int x = COLS - 1, y = LINES - 1;
	const char *what = busy();

	if (gone.f) {
		int left = (gone.until - now() + 999) / 1000;

		x -= 7 + UNDO_SECONDS;
		hit(y, x, 1, 7 + UNDO_SECONDS, 'k', 'z', 0);
		pen = ACCENT | BOLD;
		put(y, x, 1, "z", 1);
		pen = DIM;
		put(y, x + 1, 6, " undo ", 6);
		for (int i = 0; i < UNDO_SECONDS; i++) {
			pen = i < left ? ACCENT : DIM;
			put(y, x + 7 + i, 1, "─", 3);
		}
	} else if (what) {
		x -= width(what) + 2;
		pen = ACCENT;
		put(y, x, 1, wheel(), 3);
		pen = DIM;
		puts_at(y, x + 2, COLS, what);
	}
	return x;
}

static void relayout(void)
{
	layout();
	nlines = view ? wrap(&view->text, page_width(), &lines) : 0;
}

static void paint(void)
{
	static int wrapped;
	int end;

	scr_begin(&LINES, &COLS);
	nhits = 0;
	if (cover)
		return;
	layout();
	if (wrapped != page_width()) {          /* another window, or another room in it */
		relayout();
		wrapped = page_width();
	}
	draw_accounts();
	draw_side();
	draw_list();
	if (mode == VIEW && view)
		draw_view();
	else if (mode == REVIEW && draft)
		draw_review();
	end = draw_state() - 1;
	if (message) {
		pen = is_error ? WARN | BOLD : TEXT;
		puts_at(LINES - 1, 1, end - 1, message);
	} else {
		hints(LINES - 1, 1, end, mode == LIST ? "enter open|m write|r reply|n next unread|/ search|^k go to|? keys" :
		    mode == VIEW ? "r reply|space on|o links|s save|d delete|J next|q back|? keys" :
		    "y send|e edit|a attach|s sign|x encrypt|p later|q drop|? keys");
	}
	pen = TEXT;
}

static void draw(void)
{
	paint();
	scr_end();
}

/* a frame in the middle for a question, h lines high inside; what is behind it steps back */
static Box panel(int h, const char *title, const char *note)
{
	int w = COLS - 4 > 76 ? 76 : COLS - 4;
	Box b = { h + 4 < LINES ? (LINES - h - 1) / 3 : h + 3 < LINES, (COLS - w) / 2, h + 2, w };
	Buf t = shown_(title, strlen(title));

	if (cover && h + 6 < LINES) {
		b.y = (LINES - h + 1) / 2;
		pen = ACCENT | BOLD;
		puts_at(b.y - 3, (COLS - 13) / 2, COLS, "e p i s t l e");
		pen = DIM;
		puts_at(b.y - 2, (COLS - 18) / 2, COLS, "direct · tor · i2p");
	}
	if (b.h > LINES)
		b.h = LINES;
	if (!cover)
		scr_shade();
	nhits = 0;
	scr_box(b.y, b.x, b.h, b.w, t.s, note, ACCENT);
	bfree(&t);
	return (Box){ b.y + 1, b.x + 2, b.h - 2, b.w - 4 };
}

/* the mouse is only ours while the screen is */
static void leave(void) { scr_leave(); }
static void back(void) { scr_back(); }

/* ---- asking ---- */

/* a key that is waiting, or -1. crossterm reads a closed terminal for ever: ask first, and should it close just then,
 * on_stop sets an alarm */
static volatile sig_atomic_t reading;
static int key_now(void)
{
	struct pollfd w = { 0, POLLIN, 0 };
	int k;

	if (poll(&w, 1, 0) > 0 && w.revents & (POLLHUP | POLLERR | POLLNVAL))
		return -1;
	reading = 1;
	k = scr_key(&my, &mx);
	reading = 0;
	if (stop)
		alarm(0);
	return k;
}

/* the next key; -1 when the terminal is gone, -2 when events are wanted and one came, or the picture has to move on.
 * Questions do not want them: an arriving mail would replace the one that is asked about */
static int getkey(bool events)
{
	int k;

	for (;;) {
		struct pollfd w[2] = { { 0, POLLIN, 0 }, { event_fd[0], POLLIN, 0 } };
		long left = !events ? -1 : busy() ? 100 : gone.f ? 1000 : -1;

		if ((k = key_now()) != -1)
			return k;
		if (stop)
			return -1;
		if (events && gone.f && gone.until <= now()) {
			settle();
			if (!is_error)
				set(&message, NULL);    /* it may still offer z */
			return -2;
		}
		k = poll(w, events ? 2 : 1, left);
		if (!k || (k > 0 && w[1].revents))
			return -2;
		if (k > 0 && w[0].revents & (POLLHUP | POLLERR))
			return -1;
	}
}

static void complete(char kind, const char *s, List *out)
{
	if (kind == 'p') {
		glob_t g;
		char *h = home(s), *pat = fmt("%s*", h);

		if (!glob(pat, GLOB_MARK, NULL, &g)) {
			for (size_t i = 0; i < g.gl_pathc; i++)
				push(out, sdup(g.gl_pathv[i]));
			globfree(&g);
		}
		free(h);
		free(pat);
	} else if (kind == 'a') {
		const char *last = strrchr(s, ',');
		char *head = sndup(s, last ? last + 1 - s : 0), *w = sdup(last ? last + 1 : s), *t = trim(w);
		Buf c = {0};
		List all = {0};

		if (readfile(contacts, &c))
			for (const char *p = c.s; *p; p = nextline(p))
				push(&all, sndup(p, strcspn(p, "\n")));
		for (int i = 0; i < naccounts; i++)
			for (int k = 0; k < accounts[i]->nf; k++)
				for (int m = 0; m < accounts[i]->f[k]->n; m++)
					push(&all, addrs(accounts[i]->f[k]->m[m]->from));
		for (int i = 0; i < all.n && out->n < 50; i++) {
			bool twice = !*all.v[i] || !*t || !find(all.v[i], strlen(all.v[i]), t);
			char *full = twice ? NULL : fmt("%s%s%s", head, *head ? " " : "", all.v[i]);

			for (int k = 0; full && k < out->n; k++)
				twice |= !strcmp(out->v[k], full);
			if (twice)
				free(full);
			else
				push(out, full);
		}
		lfree(&all);
		bfree(&c);
		free(head);
		free(w);
	}
}

/* changes a line as k says. false when k is no key for a line */
static bool edit(Buf *b, size_t *cursor, int k)
{
	size_t at = *cursor;

	if (k == 127 || k == 8 || k == 23 || k == 21) {
		size_t to = at;

		if (k == 21)
			to = 0;
		else if (k == 23) {
			while (to && b->s[to - 1] == ' ') to--;
			while (to && b->s[to - 1] != ' ') to--;
		} else if (to)
			for (to--; to && (b->s[to] & 0xc0) == 0x80; to--)
				;
		memmove(b->s + to, b->s + at, b->n - at + 1);
		b->n -= at - to;
		at = to;
	} else if (k == SCR_LEFT) {
		if (at)
			for (at--; at && (b->s[at] & 0xc0) == 0x80; at--)
				;
	} else if (k == SCR_RIGHT) {
		uint32_t c;

		if (at < b->n)
			at += utf8(b->s + at, b->s + b->n, &c);
	} else if (k == SCR_HOME || k == 1) {
		at = 0;
	} else if (k == SCR_END || k == 5) {
		at = b->n;
	} else if (k >= ' ' && k < 0x110000) {
		Buf n = {0};
		size_t to;

		add(&n, b->s, at);
		addu(&n, k);
		to = n.n;
		adds(&n, b->s + at);
		OPENSSL_cleanse(b->s, b->n);
		bfree(b);
		*b = n;
		at = to;
	} else {
		return false;
	}
	*cursor = at;
	return true;
}

/* shows a line and the cursor in it; hidden only its length, so that a paste can be checked */
static void draw_line(int y, int x, int room, const Buf *b, size_t at, bool hidden)
{
	char *pre = sndup(b->s, at);
	int cx = width(pre), off = 0, n = width(b->s);

	OPENSSL_cleanse(pre, at);
	free(pre);
	if (hidden) {
		cx = n > 24 ? 24 : n;
		for (int i = 0; i < cx && i < room; i++)
			put(y, x + i, 1, "•", 3);
		if (n) {
			char *s = fmt("%d character%s%s", n, n > 1 ? "s" : "", b->s[b->n - 1] == ' ' ? ", SPACE at the end" :
			    *b->s == ' ' ? ", SPACE in front" : "");

			pen = DIM;
			puts_at(y, x + cx + 2, room - cx - 2, s);
			free(s);
		}
	} else {
		while (cx > room && (size_t)off < at) {         /* keep the cursor in sight */
			uint32_t c;

			off += utf8(b->s + off, b->s + b->n, &c);
			cx -= printable(c) ? wcwidth(c) : 0;
		}
		put(y, x, room + 1, b->s + off, b->n - off);
	}
	scr_cursor(y, x + cx);
}

/* hint: what stands in an empty password line. pressed: the key that ended the last question */
static const char *hint = "";
static int pressed;

/* one line of input; NULL when given up. kind: a address, p path, * hidden, s search, 0 anything */
static char *ask(const char *label, const char *init, char kind)
{
	Buf b = {0};
	List found = {0};
	int at_hit = -1;                /* the suggestion Tab has put in */
	size_t at;
	char *r = NULL;
	bool peek = false;              /* a password is shown until the next key */

	adds(&b, init);
	at = b.n;
	for (;;) {
		int k, x, room, n = found.n > 6 ? 6 : found.n, y, said = 0;
		bool open = kind == 'a' && b.n && !strchr(strrchr(b.s, ',') ? strrchr(b.s, ',') : b.s, '@');  /* no address yet */
		int sel = at_hit >= 0 ? at_hit % found.n : open && found.n ? 0 : -1, first = sel >= 6 ? sel - 5 : 0;
		Line *l = NULL;

		paint();
		if (cover && message) {
			Buf t = { .s = message, .n = strlen(message) };

			said = wrap(&t, (COLS - 4 > 76 ? 76 : COLS - 4) - 4, &l) + 1;
		}
		Box p = panel(said + (n ? n + 2 : 1), label, "");
		pen = is_error ? WARN | BOLD : TEXT;
		for (int i = 0; i < said - 1; i++)
			put(p.y + i, p.x, p.w, message + l[i].off, l[i].len);
		free(l);
		y = p.y + said;
		x = p.x + 2;
		room = p.w - 3;
		pen = ACCENT | BOLD;
		put(y, p.x, 1, "›", 3);
		if (n)
			rule(y + 1, p.x, p.w);
		for (int i = 0; i < n; i++) {
			bool cur = first + i == sel;

			pen = cur ? REVERSE : 0;
			scr_fill(y + 2 + i, p.x - 1, 1, p.w + 2, pen);
			puts_at(y + 2 + i, p.x + 1, p.w - 2, found.v[first + i]);
		}
		pen = DIM;
		if (!b.n)
			puts_at(y, x, room, kind == 'a' ? "a name or an address" : kind == 'p' ? "a path, tab completes it" :
			    kind == 's' ? "words, from:ann subject: body: is:unread since:2026-03 before:2026" :
			    kind == '*' ? hint : "");
		pen = 0;
		draw_line(y, x, room, &b, at, kind == '*' && !peek);
		if (cover && p.y + p.h + 1 < LINES)
			hints(LINES - 1, 1, COLS, "enter go on|tab show it|esc skip|^c leave");
		nhits = 0;                      /* keys to press, not buttons */
		scr_end();
		pressed = k = getkey(false);
		if (k == -1 || k == 27 || k == 3 || k == 7)
			break;
		peek = kind == '*' && k == '\t' && !peek;
		if (k == SCR_DOWN)
			k = '\t';
		if (k == '\n' && at_hit < 0 && sel == 0) {      /* a name was meant: take whom it found */
			r = sdup(found.v[0]);
			break;
		}
		if (k == '\n') {
			r = sdup(b.s);
			break;
		}
		if ((k == '\t' || k == SCR_BTAB || k == SCR_UP) && kind && kind != '*') {
			if (!found.n)
				complete(kind, b.s, &found);
			if (found.n) {
				at_hit = k == '\t' ? at_hit + 1 : at_hit > 0 ? at_hit - 1 : found.n - 1;
				b.n = 0;
				adds(&b, found.v[at_hit % found.n]);
				at = b.n;
				if (found.n == 1) {     /* go on from here, into the folder */
					lfree(&found);
					at_hit = -1;
				}
			}
			continue;
		}
		if (!edit(&b, &at, k))
			continue;
		lfree(&found);
		at_hit = -1;
		if ((kind == 'a' || kind == 'p') && b.n && at == b.n)
			complete(kind, b.s, &found);
	}
	if (b.s && kind == '*')
		OPENSSL_cleanse(b.s, b.n);
	bfree(&b);
	lfree(&found);
	return r;
}

/* a question with buttons, "y yes|n no". Returns the key, or 0 for any other */
static int choose(const char *q, const char *opts)
{
	for (;;) {
		int k, x, y, n;
		Line *l = NULL;
		Buf b = { .s = (char *)q, .n = strlen(q) };

		paint();
		n = wrap(&b, (COLS - 4 > 76 ? 76 : COLS - 4) - 4, &l);  /* a warning is never cut */
		Box p = panel(n + 2, "", "");
		pen = BOLD;
		for (int i = 0; i < n; i++)
			put(p.y + i, p.x, p.w, q + l[i].off, l[i].len);
		free(l);
		x = p.x;
		y = p.y + n + 1;
		for (const char *o = opts; *o; o += strcspn(o, "|"), o += *o == '|') {
			int w = strcspn(o, "|");
			char key[] = { ' ', *o, ' ', 0 };

			pen = ACCENT | LOUD;
			put(y, x, 3, key, 3);
			pen = TEXT;
			put(y, x + 3, w, o + 1, w - 1);
			hit(y, x, 1, w + 2, 'k', *o, 0);
			x += w + 5;
		}
		scr_end();
		k = getkey(false);
		if (k == SCR_RESIZE)
			continue;
		if (k == SCR_CLICK) {
			struct Hit *h = hit_at(my, mx);

			if (!h)
				continue;
			k = h->a;
		}
		for (const char *o = opts; *o; o += strcspn(o, "|"), o += *o == '|')
			if (k == *o)
				return k;
		if (k != SCR_WHEELUP && k != SCR_WHEELDOWN)
			return 0;
	}
}

static bool sure(const char *f, ...) __attribute__((format(printf, 1, 2)));
static bool sure(const char *f, ...)
{
	va_list ap;
	char *s;
	bool r;

	va_start(ap, f);
	if (vasprintf(&s, f, ap) < 0)
		abort();
	va_end(ap);
	r = choose(s, "y yes|n no") == 'y';
	free(s);
	return r;
}

/* ---- logging in ---- */

enum { L_ADDR, L_PASS, L_NAME, L_ROUTE, L_USER, L_IN, L_OUT, L_GO };

typedef struct {
	Buf b[L_GO];
	size_t at[L_GO];
	Guess g;
	int cur, route;
	unsigned mine;          /* fields that were changed by hand: no guess replaces them */
	bool peek, untried;     /* untried: the last try got no answer, so saving without one is offered */
	char *pin, *pinned;     /* a certificate, and the server it was trusted for */
} Login;

typedef struct { Account *a; atomic_int r; } Try;

static void *try_login(void *p)
{
	Try *t = p;
	Account *a = t->a;
	int r = a->pop ? pop_try(a) : a->be->open(a);

	if (!r && !a->pop)
		a->be->close(a);
	atomic_store(&t->r, r);
	return NULL;
}

static void fill_in(Login *l, int i, const char *s)
{
	if (l->mine & 1u << i)
		return;
	l->b[i].n = 0;
	adds(&l->b[i], s);
	l->at[i] = l->b[i].n;
}

static bool local_mail(const Login *l) { return starts(l->b[L_IN].s, "maildir://"); }

static void draw_login(const Login *l, const char *busy)
{
	static const char *const label[] = { "address", "password", "your name", "network", "user", "incoming", "outgoing" };
	static const char *const empty[] = { "you@example.org", "", "may stay empty", "", "", "imaps://imap.example.org", "smtps://smtp.example.org" };
	static const char *const help[] = {
		"The servers fill themselves in.", "^t shows it until the next key.", "Sent with every mail you write.",
		"← → picks one. All traffic of this account takes this way, and never another one.", "The name you log in with.",
		"imaps:// and pop3s:// are encrypted from the start, imap:// and pop3:// use STARTTLS. For .onion and .i2p: imap+plain://",
		"smtps:// is encrypted from the start, smtp:// uses STARTTLS. For .onion and .i2p: smtp+plain://",
		"Tries the login, then saves the account." };
	const char *said = message ? message : l->cur <= L_PASS && *l->g.hint ? l->g.hint : l->cur == L_PASS && l->g.oauth ? "" : help[l->cur];
	Buf t = { .s = (char *)said, .n = strlen(said) };
	Line *w = NULL;
	int n, rows, top = 0, y;

	paint();
	n = wrap(&t, (COLS - 4 > 76 ? 76 : COLS - 4) - 4, &w);
	rows = 11 + (n > 3 ? n : 3);
	Box p = panel(rows, "log in", "");
	if (p.h < rows) {               /* a low window follows the field */
		top = l->cur == L_GO || message ? rows - p.h : l->cur + (l->cur > L_ROUTE) - p.h / 2;
		top = top > rows - p.h ? rows - p.h : top < 0 ? 0 : top;
	}
#define ROW(i) (y = p.y + (i) - top, y >= p.y && y < p.y + p.h)
	for (int i = 0; i < L_GO; i++) {
		bool cur = i == l->cur && !busy;
		int x = p.x + 12, room = p.x + p.w - x - 1;

		if (!ROW(i + (i > L_ROUTE)))
			continue;
		hit(y, p.x, 1, p.w, 'i', 0, i);
		pen = cur ? ACCENT | BOLD : DIM;
		puts_at(y, p.x, 11, i == L_PASS && l->g.oauth ? "token from" : label[i]);
		if (i == L_ROUTE) {
			for (int r = DIRECT; r <= I2P; r++) {
				int len = strlen(routes[r]) + 2;

				if (x + len > p.x + p.w)
					break;
				hit(y, x, 1, len, 'n', r, i);
				pen = r != l->route ? DIM : (r == DIRECT ? TEXT : GOOD) | BOLD | (cur ? UNDERLINE : 0);
				put(y, x, 1, r == l->route ? "●" : "○", 3);
				puts_at(y, x + 2, len, routes[r]);
				x += len + 3;
			}
			continue;
		}
		if (!l->b[i].n) {
			pen = DIM;
			puts_at(y, x, room, i == L_PASS ? local_mail(l) ? "none needed" : l->g.oauth ? "a command that prints an access token" :
			    *l->g.hint && strstr(l->g.hint, "app password") ? "the app password" : "" : empty[i]);
		}
		pen = TEXT;
		if (cur)                /* drawn at the end, with the cursor */
			continue;
		if (i == L_PASS && !l->g.oauth)
			draw_line(y, x, room, &l->b[i], 0, true);
		else
			puts_at(y, x, room, l->b[i].s);
	}
	if (ROW(L_ROUTE + 1)) {
		const char *s = l->g.known ? " servers, known " : strchr(l->b[L_ADDR].s, '@') ? " servers, a guess: check them " : " servers ";

		rule(y, p.x, p.w);
		puts_at(y, p.x + 2, p.w - 2, s);
	}
	for (int i = 0; i < n; i++)
		if (ROW(9 + i)) {
			pen = message ? WARN | BOLD : DIM;
			put(y, p.x, p.w, said + w[i].off, w[i].len);
		}
	free(w);
	if (ROW(rows - 1)) {
		pen = busy ? DIM : l->cur == L_GO ? ACCENT | LOUD : ACCENT | BOLD;
		hit(y, p.x, 1, 10, 'g', 0, 0);
		puts_at(y, p.x, p.w, "  log in  ");
		if (busy) {
			pen = ACCENT;
			put(y, p.x + 12, 1, wheel(), 3);
			pen = TEXT;
			puts_at(y, p.x + 14, p.w - 14, busy);
		}
	}
#undef ROW
	scr_cursor(-1, -1);
	if (!busy && l->cur != L_GO && l->cur != L_ROUTE) {
		y = p.y + l->cur + (l->cur > L_ROUTE) - top;
		pen = BOLD;
		draw_line(y, p.x + 12, p.w - 13, &l->b[l->cur], l->at[l->cur], l->cur == L_PASS && !l->peek && !l->g.oauth);
	}
	n = nhits;
	if (p.y + p.h + 1 < LINES)
		hints(LINES - 1, 1, COLS, busy ? "esc stop" : l->untried ? "^s save it untried|shift-tab back|esc leave" :
		    "enter next|shift-tab back|^t show password|esc leave");
	nhits = n;                      /* these are keys to press, not buttons */
	scr_end();
}

/* the account as the config file will have it */
static char *login_text(Login *l)
{
	Buf t = {0};

	addf(&t, "\n[%s]\naddress = %s\nuser = %s\n", l->b[L_ADDR].s, l->b[L_ADDR].s, l->b[L_USER].s);
	if (l->b[L_NAME].n)
		addf(&t, "name = %s\n", l->b[L_NAME].s);
	addf(&t, "in = %s\n", l->b[L_IN].s);
	if (l->b[L_OUT].n)
		addf(&t, "out = %s\n", l->b[L_OUT].s);
	addf(&t, "%sroute = %s\n", l->g.extra, routes[l->route]);
	if (l->g.oauth)
		addf(&t, "password-cmd = %s\n", l->b[L_PASS].s);
	if (l->pin && !strcmp(l->pinned, l->b[L_IN].s))
		addf(&t, "pin = %s\n", l->pin);
	return t.s;
}

/* tries what is in the form and saves it. true when the account is ready */
static bool log_in(Login *l, const char *conf, bool try)
{
	char err[600], *text, *parsed;
	int missing = -1, r = 0;
	Account *a;

	l->untried = false;
	for (int i = 0; i < L_GO; i++)
		if (i != L_PASS && l->b[i].n) {
			char *s = sdup(trim(l->b[i].s));

			l->b[i].n = 0;
			adds(&l->b[i], s);
			l->at[i] = l->b[i].n;
			free(s);
		}
	for (int i = 0; i < naccounts; i++)
		if (!strcasecmp(accounts[i]->address, l->b[L_ADDR].s)) {
			say(true, "%s is already set up", l->b[L_ADDR].s);
			l->cur = L_ADDR;
			return false;
		}
	if (!addr_ok(l->b[L_ADDR].s)) {
		say(true, "that is not a mail address");
		missing = L_ADDR;
	} else if (l->g.useless) {
		say(true, "%s", l->g.hint);
		missing = L_ADDR;
	} else if (!l->b[L_PASS].n && !local_mail(l)) {
		say(true, l->g.oauth ? "the command for the token is missing" : "the password is missing");
		missing = L_PASS;
	} else if (!l->b[L_IN].n) {
		say(true, "the incoming server is missing");
		missing = L_IN;
	}
	if (missing >= 0) {
		l->cur = missing;
		return false;
	}
	text = login_text(l);
	parsed = sdup(text);
	r = config_parse(parsed, "", err, sizeof err);
	free(parsed);
	if (!r) {
		say(true, "%s", strstr(err, ": ") ? strstr(err, ": ") + 2 : err);
		free(text);
		return false;
	}
	a = accounts[naccounts - 1];
	if (!l->g.oauth && l->b[L_PASS].n)
		a->pass = sdup(l->b[L_PASS].s);
	r = 0;
	if (try && l->g.oauth) {
		bool ok;

		leave();
		ok = get_password(a, true);
		back();
		r = ok ? 0 : -1;
	}
	if (try && !r) {
		static const char *const how[] = { "logging in", "logging in over Tor", "logging in over i2p" };
		Try *t = grow(NULL, sizeof *t);
		pthread_t th;

		a->be = a->dir && !a->pop ? &maildir_backend : &imap_backend;
		*t = (Try){ .a = a, .r = 1 };
		if (pthread_create(&th, NULL, try_login, t))
			abort();
		pthread_detach(th);
		while ((r = atomic_load(&t->r)) == 1) {
			struct pollfd w = { 0, POLLIN, 0 };
			int k;

			draw_login(l, how[l->route]);
			poll(&w, 1, 100);
			k = key_now();
			if (k == 27 || k == 3 || stop || w.revents & (POLLHUP | POLLERR)) {
				naccounts--;    /* the thread still uses a and t: they stay */
				say(false, "stopped");
				free(text);
				return false;
			}
		}
		free(t);
	}
	if (r) {
		naccounts--;
		say(true, "%s", *a->err == '[' && strstr(a->err, "] ") ? strstr(a->err, "] ") + 2 : a->err);   /* [CODE] words */
		l->cur = r == -1 ? L_PASS : L_GO;
		l->untried = r != -1;
		if (*a->cert) {
			char *q = fmt("%s shows a certificate that nobody vouches for. Trust it only if it is your own server or Proton Bridge, "
			    "and this is its SHA-256 fingerprint:\n%s", a->in.host, a->cert);

			if (choose(q, "t trust it|n no") == 't') {
				set(&l->pin, sdup(a->cert));
				set(&l->pinned, sdup(l->b[L_IN].s));
				free(q);
				free(text);
				set(&message, NULL);
				return log_in(l, conf, true);
			}
			free(q);
		}
	} else if (!config_append(conf, text)) {
		r = -2;
		naccounts--;
		say(true, "%s: %s", conf, strerror(errno));
	}
	free(text);
	return !r;
}

bool ui_login(const char *conf)
{
	Login l = {0};
	bool done = false;

	for (int i = 0; i < L_GO; i++)
		add(&l.b[i], "", 0);
	config_guess("", &l.g);
	while (!done) {
		int k;

		draw_login(&l, NULL);
		k = getkey(false);
		l.peek = false;
		if (k == SCR_RESIZE)
			continue;
		if (k == 12) {
			scr_redraw();
			continue;
		}
		if (k == -1 || ((k == 27 || k == 3) && ((!l.b[L_ADDR].n && !l.b[L_PASS].n) || sure("Leave without this account?"))))
			break;
		if (k == 20) {
			l.peek = l.cur == L_PASS;
			continue;
		}
		if (k == 19 && l.untried) {
			done = log_in(&l, conf, false);
			continue;
		}
		set(&message, NULL);
		if (k == SCR_CLICK) {
			struct Hit *h = hit_at(my, mx);

			if (!h)
				continue;
			l.cur = h->kind == 'g' ? L_GO : h->n;
			if (h->kind == 'n') {
				l.route = h->a;
				l.mine |= 1u << L_ROUTE;
			}
			k = h->kind == 'g' ? '\n' : 0;
		}
		if (k == '\n' && l.cur == L_GO)
			done = log_in(&l, conf, true);
		else if (k == '\n' && l.cur == L_ROUTE && l.g.known)
			l.cur = L_GO;           /* the servers are right */
		else if (k == '\n' || k == '\t' || k == SCR_DOWN)
			l.cur = l.cur == L_GO ? L_ADDR : l.cur + 1;
		else if (k == SCR_BTAB || k == SCR_UP)
			l.cur = l.cur == L_ADDR ? L_GO : l.cur - 1;
		else if (l.cur == L_ROUTE) {
			int r = k == SCR_RIGHT || k == ' ' ? (l.route + 1) % 3 : k == SCR_LEFT ? (l.route + 2) % 3 :
			    k == 'd' ? DIRECT : k == 't' ? TOR : k == 'i' ? I2P : l.route;

			if (r != l.route)
				l.mine |= 1u << L_ROUTE;
			l.route = r;
		} else if (l.cur != L_GO && edit(&l.b[l.cur], &l.at[l.cur], k)) {
			l.untried = false;
			if (l.cur != L_ADDR) {
				l.mine |= 1u << l.cur;
				continue;
			}
			config_guess(l.b[L_ADDR].s, &l.g);
			fill_in(&l, L_USER, l.g.user);
			fill_in(&l, L_IN, l.g.in);
			fill_in(&l, L_OUT, l.g.out);
			if (!(l.mine & 1u << L_ROUTE))
				l.route = l.g.route;
		}
	}
	OPENSSL_cleanse(l.b[L_PASS].s, l.b[L_PASS].n);
	for (int i = 0; i < L_GO; i++)
		bfree(&l.b[i]);
	set(&message, NULL);
	if (!done)
		scr_leave();
	return done;
}

char *ui_secret(const char *question, const char *what)
{
	char *r;

	hint = what;
	r = ask(question, "", '*');
	hint = "";
	set(&message, NULL);
	if (pressed == 3) {
		scr_leave();
		exit(130);
	}
	return r;
}

void ui_tell(const char *s) { set(&message, clean(s)); is_error = false; }

/* a list to pick from, narrowed by typing. Returns the line, -1 for none, or -2 when the last line was taken:
 * other says what that does with the typed text, which is then in *typed */
typedef struct { char *text, *more; bool warn; const char *group; } Item;         /* a group has a heading until one types */

/* every word is somewhere in the line, so that "quiet dr" finds the drafts of quiet */
static bool fits(const Item *it, const char *q)
{
	bool r = true;

	while (r && *(q += strspn(q, " "))) {
		size_t n = strcspn(q, " ");
		char *w = sndup(q, n);

		r = find(it->text, strlen(it->text), w) || (it->more && find(it->more, strlen(it->more), w)) ||
		    (it->group && find(it->group, strlen(it->group), w));
		free(w);
		q += n;
	}
	return r;
}

static int sheet(const char *title, const Item *it, int n, const char *other, char **typed)
{
	Buf q = {0};
	int cur = 0, top = 0, *found = grow(NULL, (2 * n + 1) * sizeof *found), r = -1, tw = 0, rows = n + (other != NULL);
	bool up = false;

	add(&q, "", 0);
#define HEADED(i) (it[i].group && (!(i) || strcmp(it[i].group, it[(i) - 1].group)))
	for (int i = 0; i < n; i++) {
		if (width(it[i].text) > tw)
			tw = width(it[i].text);
		rows += HEADED(i);
	}
	for (;;) {
		int m = 0, w, h, x, y, k;
		char count[16];
		bool extra;

		for (int pass = 0; pass < 2; pass++)    /* what starts with it comes first */
			for (int i = 0; i < n; i++) {
				bool start = !strncasecmp(it[i].text, q.s, q.n);

				if (!q.n && !pass && HEADED(i))
					found[m++] = ~i;        /* the heading above i */
				if (pass ? !start && fits(&it[i], q.s) : start)
					found[m++] = i;
			}
		extra = other && q.n;
		if (cur >= m + extra)
			cur = m + extra > 0 ? m + extra - 1 : 0;
		if (cur < m && found[cur] < 0)
			cur += up && cur ? -1 : 1;
		up = false;
		h = LINES - 8 < 1 ? 1 : LINES - 8 < rows ? LINES - 8 : rows;
		if (top > cur - 1)              /* with the heading above it */
			top = cur ? cur - 1 : 0;
		if (top < cur - h + 1)
			top = cur - h + 1;
		paint();
		snprintf(count, sizeof count, "%d", m - (q.n ? 0 : rows - n - (other != NULL)));
		Box p = panel(h + 2, title, count);
		x = p.x;
		y = p.y;
		w = p.w;
		pen = ACCENT | BOLD;
		put(y, x, 1, "›", 3);
		pen = q.n ? TEXT : DIM;
		puts_at(y, x + 2, w - 2, q.n ? q.s : "type to narrow it down");
		rule(y + 1, x, w);
		for (int i = 0; i < h && top + i < m + extra; i++) {
			bool now = top + i == cur;
			int yy = y + 2 + i;

			if (top + i < m && found[top + i] < 0) {
				pen = ACCENT | BOLD;
				puts_at(yy, x, w, it[~found[top + i]].group);
				continue;
			}
			const Item *t = top + i < m ? &it[found[top + i]] : NULL;
			char *s = t ? sdup(t->text) : fmt(other, q.s);
			char *more = t ? fmt("%s%s%s", t->more ? t->more : "", t->more && q.n && t->group ? "  " : "", q.n && t->group ? t->group : "") : sdup("");
			unsigned row = now ? REVERSE : 0;
			int mw = width(more);

			if (mw > w / 2 && tw + mw > w - 6)
				mw = w / 2;
			pen = row;
			scr_fill(yy, x - 1, 1, w + 2, row);
			puts_at(yy, x + 1, w - 3 - mw, s);
			pen = row | (t && t->warn ? WARN | BOLD : now ? 0 : DIM);
			if (mw)
				puts_at(yy, x + w - 1 - mw, mw, more);
			hit(yy, x, 1, w, 'i', 0, top + i);
			free(s);
			free(more);
		}
		if (!m && !extra) {
			pen = DIM;
			puts_at(y + 2, x + 1, w - 2, "nothing like that");
		}
		scr_bar(y + 2, x + w + 1, h, top, m + extra);
		scr_end();
		k = getkey(false);
		if (k == SCR_CLICK) {
			struct Hit *t = hit_at(my, mx);

			if (!t)
				break;
			cur = t->n;
			k = '\n';
		}
		if (k == -1 || k == 27 || k == 3 || (k == 'q' && !q.n)) {
			break;
		} else if (k == '\n') {
			if (cur < m)
				r = found[cur];
			else if (extra)
				r = -2;
			else
				continue;
			break;
		} else if (k == SCR_WHEELDOWN || k == SCR_DOWN || k == 14 || k == '\t') {
			cur++;
		} else if (k == SCR_WHEELUP || k == SCR_UP || k == 16 || k == SCR_BTAB) {
			cur -= cur > 0;
			up = true;
		} else if (k == SCR_PGDN) {
			cur += h;
		} else if (k == SCR_PGUP) {
			cur = cur > h ? cur - h : 0;
			up = true;
		} else if (k == 127 || k == 8) {
			while (q.n && (q.s[--q.n] & 0xc0) == 0x80)
				;
			q.s[q.n] = 0;
			cur = 0;
		} else if (k == 21) {
			q.s[q.n = 0] = 0;
		} else if (k >= ' ' && k < 0x110000) {
			addu(&q, k);
			cur = 0;
		}
	}
#undef HEADED
	free(found);
	if (typed)
		*typed = r == -2 ? sdup(q.s) : NULL;
	bfree(&q);
	return r;
}

static void items_free(Item *it, int n)
{
	for (int i = 0; i < n; i++) {
		free(it[i].text);
		free(it[i].more);
	}
	free(it);
}

/* ---- lists ---- */

static void folder_clear(Folder *f)
{
	if (f == gone.f)
		settle();
	for (int i = 0; i < f->n; i++)
		msg_free(f->m[i]);
	free(f->m);
	f->m = NULL;
	f->n = f->cap = 0;
}

static void folder_free(Folder *f)
{
	if (!f)
		return;
	folder_clear(f);
	folder_free(f->found);
	free(f->path);
	free(f->name);
	free(f->query);
	free(f);
}

static void load(Account *a, Folder *f, bool more)
{
	Job j = { .type = J_SYNC, .folder = sdup(f->path), .arg = f->query ? sdup(f->query) : NULL, .n = f->n,
		.gen = f->gen, .more = more, .validity = f->validity };

	if (f->busy) {
		free(j.folder);
		free(j.arg);
		f->again = true;
		return;
	}
	f->busy = true;
	j.uid = grow(NULL, (f->n + 1) * sizeof *j.uid);
	for (int i = 0; i < f->n; i++)
		j.uid[i] = f->m[i]->uid;
	job(a, j);
}

static int by_id(const void *x, const void *y) { return strcmp((*(Msg *const *)x)->id, (*(Msg *const *)y)->id); }
static int by_uid(const void *x, const void *y)
{
	uint32_t a = (*(Msg *const *)x)->uid, b = (*(Msg *const *)y)->uid;

	return a < b ? -1 : a > b;
}
static int newest(const void *x, const void *y)
{
	const Msg *a = *(Msg *const *)x, *b = *(Msg *const *)y;

	return a->date > b->date ? -1 : a->date < b->date ? 1 : a->uid > b->uid ? -1 : a->uid < b->uid;
}
static int by_thread(const void *x, const void *y)
{
	const Msg *a = *(Msg *const *)x, *b = *(Msg *const *)y;

	return a->latest > b->latest ? -1 : a->latest < b->latest ? 1 : newest(x, y);
}

/* Newest first. With threads, a conversation is placed by its newest mail and its answers follow it. */
static void arrange(Folder *f)
{
	Msg **id, **kids, **out;
	int n = 0, k = 0, o = 0, *first, *count;

	for (int i = 0; i < f->n; i++) {
		f->m[i]->parent = NULL;
		f->m[i]->depth = 0;
		f->m[i]->latest = f->m[i]->date;
	}
	if (f->n < 2)
		return;
	qsort(f->m, f->n, sizeof *f->m, newest);
	if (!threads)
		return;
	id = grow(NULL, f->n * sizeof *id);
	for (int i = 0; i < f->n; i++)
		if (f->m[i]->id)
			id[n++] = f->m[i];
	qsort(id, n, sizeof *id, by_id);
	for (int i = 0; i < f->n; i++) {        /* the parent is the last reference we have */
		Msg *m = f->m[i], *up = NULL;
		const char *r = m->refs, *a, *z;

		while (r && (a = strchr(r, '<')) && (z = strchr(a, '>'))) {
			char *s = sndup(a, z - a + 1);
			Msg want = { .id = s }, *w = &want, **hit = n ? bsearch(&w, id, n, sizeof *id, by_id) : NULL;

			if (hit)
				up = *hit;
			free(s);
			r = z + 1;
		}
		for (Msg *p = up; p; p = p->parent)     /* mail can claim to answer itself */
			if (p == m) {
				up = NULL;
				break;
			}
		m->parent = up;
	}
	for (int i = 0; i < f->n; i++) {
		int d = 0;

		for (Msg *p = f->m[i]->parent; p; p = p->parent) {
			d++;
			if (p->latest < f->m[i]->date)
				p->latest = f->m[i]->date;
		}
		f->m[i]->depth = d;
	}
	/* children grouped per parent, in the order newest first */
	kids = grow(NULL, f->n * sizeof *kids);
	out = grow(NULL, f->n * sizeof *out);
	first = grow(NULL, (f->n + 1) * sizeof *first);
	count = grow(NULL, (f->n + 1) * sizeof *count);
	qsort(f->m, f->n, sizeof *f->m, by_thread);
	memset(count, 0, (f->n + 1) * sizeof *count);
	/* position of each message, kept in a sorted table */
	Msg **pos = grow(NULL, f->n * sizeof *pos);
	memcpy(pos, f->m, f->n * sizeof *pos);
	qsort(pos, f->n, sizeof *pos, by_uid);
#define POS(x) ((int)((Msg **)bsearch(&(x), pos, f->n, sizeof *pos, by_uid) - pos))
	for (int i = 0; i < f->n; i++)
		if (f->m[i]->parent)
			count[POS(f->m[i]->parent)]++;
	for (int i = 0; i < f->n; i++) {
		first[i] = k;
		k += count[i];
		count[i] = 0;
	}
	for (int i = f->n - 1; i >= 0; i--)     /* answers oldest first */
		if (f->m[i]->parent) {
			int p = POS(f->m[i]->parent);

			kids[first[p] + count[p]++] = f->m[i];
		}
	Msg **stack = grow(NULL, (f->n + 1) * sizeof *stack);
	for (int i = 0; i < f->n; i++) {
		int s = 0;

		if (f->m[i]->parent)
			continue;
		stack[s++] = f->m[i];
		while (s) {
			Msg *m = stack[--s];
			int p = POS(m);

			out[o++] = m;
			for (int c = count[p] - 1; c >= 0; c--)
				stack[s++] = kids[first[p] + c];
		}
	}
	memcpy(f->m, out, o * sizeof *out);
	free(id);
	free(kids);
	free(out);
	free(first);
	free(count);
	free(pos);
	free(stack);
}

static Msg *by_number(Folder *f, uint32_t uid)
{
	for (int i = 0; f && i < f->n; i++)
		if (f->m[i]->uid == uid)
			return f->m[i];
	return NULL;
}

static Folder *folder_named(Account *a, const char *path)
{
	for (int i = 0; path && i < a->nf; i++)
		if (!strcmp(a->f[i]->path, path))
			return a->f[i];
	return NULL;
}

static bool seek;               /* the folder being opened should show its first unread mail */

static bool find_unread(Folder *f, int from, int to)
{
	for (int i = from; i < to && i < f->n; i++)
		if (!(f->m[i]->flags & SEEN)) {
			f->cur = i;
			return true;
		}
	return false;
}

static void got_list(Event *e)
{
	Folder *f = folder_named(e->a, e->folder);
	Msg **old, **now;
	int n = 0, nold;
	uint32_t keep;

	if (f && e->query)
		f = f->found && !strcmp(f->found->query, e->query) ? f->found : NULL;
	if (!f)
		return;
	f->busy = false;
	if (e->text) {
		say(true, "%s: %s", f->name, e->text);
		f->again = false;
		return;
	}
	if (e->gen != f->gen) {         /* it does not know yet what was done here meanwhile */
		f->again = false;
		load(e->a, f, false);
		return;
	}
	keep = f->n && f->cur < f->n ? f->m[f->cur]->uid : 0;
	if (e->validity != f->validity)
		folder_clear(f);
	f->validity = e->validity;
	old = f->m;
	nold = f->n;
	if (nold)
		qsort(old, nold, sizeof *old, by_uid);
	now = grow(NULL, (e->n + 1) * sizeof *now);
	for (int i = 0; i < e->n; i++) {
		if (is_gone(f, e->m[i]->uid))
			continue;
		Msg *m = e->m[i], **hit = nold ? bsearch(&m, old, nold, sizeof *old, by_uid) : NULL, *h = hit ? *hit : NULL;

		if (h) {
			h->flags = m->flags;
			m = h;
			if (m->flags & DELETED)
				continue;
			now[n++] = m;
			h->latest = -1;         /* taken over */
		} else if (m->from && !(m->flags & DELETED)) {
			now[n++] = m;
			e->m[i] = NULL;
		}
	}
	for (int i = 0; i < nold; i++)
		if (old[i]->latest != -1)
			msg_free(old[i]);
	free(old);
	f->m = now;
	f->n = f->cap = n;
	f->more = e->more;
	f->total = e->total;
	f->loaded = true;
	if (!f->more && !f->query) {    /* the whole folder is here: count instead of waiting for the server's number */
		f->unread = 0;
		for (int i = 0; i < n; i++)
			f->unread += !(now[i]->flags & SEEN);
	}
	arrange(f);
	for (int i = 0; i < n; i++)
		if (keep && f->m[i]->uid == keep)
			f->cur = i;
	if (seek && f == base()) {
		seek = false;
		find_unread(f, 0, f->n);
	}
	if (f->again) {
		f->again = false;
		load(e->a, f, false);
	}
}

/* the same mails in their new order, the cursor stays on one of them */
static void rearrange(Folder *f, const Msg *at)
{
	arrange(f);
	for (int i = 0; i < f->n; i++)
		if (f->m[i] == at)
			f->cur = i;
}

static int folder_order(const void *x, const void *y)
{
	static const int rank[] = { 9, 0, 2, 1, 5, 3, 4 };
	const Folder *a = *(Folder *const *)x, *b = *(Folder *const *)y;

	return rank[a->role] != rank[b->role] ? rank[a->role] - rank[b->role] : strcasecmp(a->path, b->path);
}

static void got_folders(Event *e)
{
	Account *a = e->a;
	Folder **f = grow(NULL, (e->n + 1) * sizeof *f), *open = a->nf ? a->f[a->cur] : NULL;
	int roles[R_ROLES] = {0};

	for (int i = 0; i < e->n; i++) {
		Folder *o = folder_named(a, e->dirs[i].path);
		Dir *d = &e->dirs[i];

		if (o && gone.f && (gone.f == o || gone.f == o->found))         /* the server still counts them */
			d->unread = d->unread > gone.unread ? d->unread - gone.unread : 0;
		if (!o) {
			o = grow(NULL, sizeof *o);
			*o = (Folder){ .path = sdup(d->path), .name = strcmp(d->path, "INBOX") ? clean(d->path) : sdup("Inbox") };
		} else {
			if (d->role == R_INBOX && d->unread > o->unread && o->loaded) {
				beep();
				if (!message)
					say(false, "new mail in %s", a->title);
			}
			for (int k = 0; k < a->nf; k++)         /* moved to the new list */
				if (a->f[k] == o)
					a->f[k] = NULL;
			/* folder_named must not meet the holes */
			int w = 0;
			for (int k = 0; k < a->nf; k++)
				if (a->f[k])
					a->f[w++] = a->f[k];
			a->nf = w;
		}
		o->role = d->role;
		o->unread = d->unread;
		o->total = d->total;
		o->select = d->select;
		roles[d->role] = 1;
		f[i] = o;
	}
	for (int k = R_SENT; k < R_ROLES; k++)          /* names help only when the server says nothing */
		for (int i = 0; i < e->n && !roles[k]; i++)
			if (guess_role(f[i]->path) == k && f[i]->role == R_NONE) {
				f[i]->role = k;
				roles[k] = 1;
			}
	for (int k = 0; k < a->nf; k++) {
		if (a->f[k] == open)
			open = NULL;
		folder_free(a->f[k]);
	}
	free(a->f);
	a->f = f;
	a->nf = e->n;
	a->cur = 0;
	if (a->nf)
		qsort(a->f, a->nf, sizeof *a->f, folder_order);
	for (int k = 0; k < a->nf; k++)
		if (a->f[k] == open)
			a->cur = k;
	if (a->nf && !a->f[a->cur]->loaded && a == A())
		load(a, a->f[a->cur], false);
}

/* ---- the open mail ---- */

static void close_view(void)
{
	view_free(view);
	view = NULL;
	view_uid = wanted = 0;
	set(&view_find, NULL);
	want_html = false;
	if (mode == VIEW)
		mode = LIST;
}

static void flag(Account *a, Folder *f, Msg **m, int n, unsigned flags, bool on)
{
	Job j = { .type = J_FLAG, .folder = sdup(f->path), .n = n, .flags = flags, .on = on, .validity = f->validity,
		.uid = grow(NULL, (n + 1) * sizeof *j.uid) };

	for (int i = 0; i < n; i++) {
		Folder *b = folder_named(a, f->path);

		if (flags & SEEN && b && !(m[i]->flags & SEEN) == on)
			b->unread += on ? -(b->unread > 0) : 1;
		m[i]->flags = on ? m[i]->flags | flags : m[i]->flags & ~flags;
		j.uid[i] = m[i]->uid;
	}
	f->gen++;
	job(a, j);
}

static void show_mail(Msg *m)
{
	bool html = want_html;
	Folder *f = F();

	close_view();
	want_html = html;
	view = view_make(m->raw, m->rawlen, html);
	view_uid = m->uid;
	view_top = 0;
	if (headers_shown) {
		const char *end = memmem(m->raw, m->rawlen, "\n\r\n", 3), *e2 = memmem(m->raw, m->rawlen, "\n\n", 2);
		Buf b = {0};
		char *u;

		end = end && e2 ? end < e2 ? end : e2 : end ? end : e2 ? e2 : m->raw + m->rawlen;
		for (const char *p = m->raw, *stop = end; p < stop; p = nextline(p)) {
			char *l = sndup(p, strcspn(p, "\n") < (size_t)(stop - p) ? strcspn(p, "\n") : (size_t)(stop - p));

			u = clean(l);
			addf(&b, "\3%s\n", u);
			free(u);
			free(l);
		}
		addc(&b, '\n');
		add(&b, view->text.s, view->text.n);
		bfree(&view->text);
		view->text = b;
	}
	/* the list can show the true subject from now on */
	if (view->encrypted && view->subject && *view->subject)
		set(&m->subject, sdup(view->subject));
	mode = VIEW;
	relayout();
	if (!(m->flags & SEEN) && A()->readmark)
		flag(A(), f, &m, 1, SEEN, true);
}

static int after;                       /* what to do once the mail is on the screen: r R f d, or 0 */
static void do_open_draft(void);
static void answer(int how);

static void go_on(void)
{
	int then = after;

	after = 0;
	if (then == 'd')
		do_open_draft();
	else if (then)
		answer(then);
}

static void open_mail(Msg *m)
{
	Folder *f = F();
	size_t held_ = 0;
	Job j = { .type = J_FETCH, .n = 1, .validity = f->validity };

	for (int i = 0; i < f->n; i++)
		if (f->m[i]->raw && f->m[i] != m)
			held_ += f->m[i]->rawlen;
	if (held_ > 64u << 20)          /* opened mail is kept in memory only, and not without end */
		for (int i = 0; i < f->n; i++)
			if (f->m[i] != m) {
				set(&f->m[i]->raw, NULL);
				f->m[i]->rawlen = 0;
			}
	if (m->raw) {
		show_mail(m);
		go_on();
		return;
	}
	j.folder = sdup(f->path);
	j.uid = grow(NULL, sizeof *j.uid);
	*j.uid = wanted = m->uid;
	job(A(), j);
}

static void open_draft(Draft *d);

static void got_body(Event *e)
{
	Folder *b = folder_named(e->a, e->folder);
	Folder *set_[2] = { b, b ? b->found : NULL };
	bool here = e->a == A() && b == base() && wanted == e->uid && wanted;

	if (e->text) {
		if (here) {
			wanted = after = 0;
			say(true, "%s", e->text);
		}
		return;
	}
	for (int i = 0; i < 2; i++) {
		Msg *m = by_number(set_[i], e->uid);

		if (m && !m->raw) {
			m->raw = sndup(e->body.s, e->body.n);
			m->rawlen = e->body.n;
		}
	}
	if (here && mode != REVIEW) {
		Msg *m = by_number(F(), e->uid);

		wanted = 0;
		if (m) {
			show_mail(m);
			go_on();
		}
		after = 0;
	}
}

/* ---- events ---- */

static void delete_draft(Draft *d)
{
	Folder *f = folder_named(d->a, d->oldfolder);

	if (!d->oldfolder)
		return;
	job(d->a, (Job){ .type = J_DELETE, .folder = sdup(d->oldfolder), .n = 1, .validity = d->oldvalidity,
	    .uid = memcpy(grow(NULL, sizeof(uint32_t)), &d->olduid, sizeof(uint32_t)) });
	if (f)
		f->gen++;
}

static void hold(Draft *d)              /* never lose a draft: show it now or as soon as there is room */
{
	d->sending = false;
	if (mode != REVIEW && !draft)
		open_draft(d);
	else if (nheld < 32)
		held[nheld++] = d;
}

static void take_events(void)
{
	char junk[256];
	Event *e;

	while (read(event_fd[0], junk, sizeof junk) > 0)
		;
	while ((e = event_next())) {
		Draft *d = e->draft;
		Folder *f;

		switch (e->type) {
		case E_STATE: set(&e->a->state_text, sdup(e->text)); break;
		case E_NOTE: say(false, "%s", e->text); break;
		case E_ERROR: say(true, "%s", e->text); break;
		case E_LOGIN: say(true, "%s: %s. $ tries again", e->a->title, e->text); break;
		case E_FOLDERS: got_folders(e); break;
		case E_LIST: got_list(e); break;
		case E_BODY: got_body(e); break;
		case E_CHANGED:
			if (e->a->nf) {
				f = e->a->f[e->a->cur];
				if (e->a == A())
					load(e->a, f, false);
				else
					f->loaded = false;      /* read again when it is looked at */
			}
			break;
		case E_SENT:
			sending--;
			say(false, "sent");
			if (d->refolder && (f = folder_named(d->a, d->refolder)))
				job(d->a, (Job){ .type = J_FLAG, .folder = sdup(d->refolder), .n = 1, .flags = ANSWERED, .on = true,
				    .validity = d->revalidity, .uid = memcpy(grow(NULL, sizeof(uint32_t)), &d->reuid, sizeof(uint32_t)) }),
				    f->gen++;
			delete_draft(d);
			draft_free(d);
			break;
		case E_UNSENT:
			sending--;
			say(true, "not sent: %s", e->text);
			beep();
			hold(d);
			break;
		case E_SAVED:
			sending--;
			say(false, "draft saved");
			delete_draft(d);
			draft_free(d);
			break;
		case E_UNSAVED:
			sending--;
			say(true, "draft not saved: %s", e->text);
			hold(d);
			break;
		}
		event_free(e);
	}
}

/* ---- commands ---- */

static Msg *current(void)
{
	Folder *f = F();

	return mode == VIEW ? by_number(f, view_uid) : f && f->n ? f->m[f->cur] : NULL;
}

/* the marked mails, or the one under the cursor */
static Msg **targets(int *n)
{
	Folder *f = F();
	Msg **t, *c = current();

	*n = 0;
	if (!f || !c)
		return NULL;
	t = grow(NULL, (f->n + 1) * sizeof *t);
	for (int i = 0; i < f->n && mode == LIST; i++)
		if (f->m[i]->marked)
			t[(*n)++] = f->m[i];
	if (!*n)
		t[(*n)++] = c;
	return t;
}

static void go(int d)
{
	Folder *f = F();

	if (mode == VIEW) {
		view_top += d;
		return;
	}
	if (mode == REVIEW) {
		review_top = review_top + d < 0 ? 0 : review_top + d;
		return;
	}
	if (!f || !f->n)
		return;
	f->cur += d;
	if (f->cur >= f->n) {
		f->cur = f->n - 1;
		if (f->more && !f->query)
			load(A(), f, true);
	}
	if (f->cur < 0)
		f->cur = 0;
}

static void do_down(void) { go(1); }
static void do_up(void) { go(-1); }
static int page(void) { return mode == VIEW ? view_height : mode == LIST ? list_rows : LINES / 2; }
static void do_half(void) { go(page() / 2); }
static void do_halfup(void) { go(-page() / 2); }
static void do_pgdn(void) { go(page() - 1); }
static void do_pgup(void) { go(1 - page()); }
static void do_top(void) { go(-(1 << 28)); }
static void do_end(void) { go(1 << 28); }

static void pick(int account, int folder)
{
	Folder *f;

	settle();
	seek = false;
	close_view();
	if (base() && base()->found) {
		folder_free(base()->found);
		base()->found = NULL;
	}
	shown = account;
	if (!A()->nf)
		return;
	A()->cur = folder;
	f = base();
	load(A(), f, false);            /* what is known shows at once and is brought up to date */
}

static void do_folder(int d)
{
	int a = shown, f = A()->cur;

	for (int i = 0; i < 10000; i++) {
		f += d;
		if (f < 0 || f >= accounts[a]->nf) {
			if (a + d < 0 || a + d >= naccounts)
				return;
			a += d;
			f = d > 0 ? 0 : accounts[a]->nf ? accounts[a]->nf - 1 : 0;
		}
		if (!accounts[a]->nf || accounts[a]->f[f]->select) {
			pick(a, f);
			return;
		}
	}
}

static void do_open(void)
{
	Msg *m = current();

	if (!m)
		return;
	after = F()->role == R_DRAFTS ? 'd' : 0;
	open_mail(m);
}

static void step(int d)
{
	Folder *f = F();

	if (mode == LIST) {
		do_folder(d);
		return;
	}
	for (int i = 0; d && f && i < f->n; i++)
		if (f->m[i]->uid == view_uid)
			f->cur = i;
	if (f && f->cur + d >= 0 && f->cur + d < f->n) {
		f->cur += d;
		want_html = false;
		after = 0;
		open_mail(f->m[f->cur]);
	}
}
static void do_next(void) { step(1); }
static void do_prev(void) { step(-1); }

static void do_goto(void)
{
	Item *it = NULL;
	int (*to)[2] = NULL, n = 0, r;

	for (int i = 0; i < naccounts; i++) {   /* this account first */
		int a = (shown + i) % naccounts;

		for (int k = 0; k < accounts[a]->nf; k++) {
			Folder *f = accounts[a]->f[k];

			if (!f->select)
				continue;
			it = grow(it, (n + 1) * sizeof *it);
			to = grow(to, (n + 1) * sizeof *to);
			it[n] = (Item){ sdup(f->name), f->unread > 0 ? fmt("%d unread", f->unread) : NULL, false, accounts[a]->title };
			to[n][0] = a;
			to[n++][1] = k;
		}
	}
	r = sheet("go to", it, n, NULL, NULL);
	if (r >= 0 && to[r][1] < accounts[to[r][0]]->nf)
		pick(to[r][0], to[r][1]);
	items_free(it, n);
	free(to);
}

static void do_next_unread(void)
{
	Folder *f = F();

	if (f && mode == VIEW)
		for (int i = 0; i < f->n; i++)
			if (f->m[i]->uid == view_uid)
				f->cur = i;
	if (f && (find_unread(f, f->cur + 1, f->n) || find_unread(f, 0, f->cur))) {
		if (mode == VIEW) {
			want_html = false;
			after = 0;
			open_mail(f->m[f->cur]);
		}
		return;
	}
	for (int i = 0; i < naccounts; i++) {
		int a = (shown + i) % naccounts;

		for (int k = 0; k < accounts[a]->nf; k++) {
			Folder *o = accounts[a]->f[k];

			if (o == base() || o->unread < 1 || !o->select || o->role == R_TRASH || o->role == R_JUNK)
				continue;
			pick(a, k);
			seek = !find_unread(o, 0, o->n);
			return;
		}
	}
	say(false, "nothing else is unread");
}

/* reading on and on with one key */
static void do_space(void)
{
	if (view_top + view_height < nlines)
		do_pgdn();
	else
		do_next_unread();
}

static void do_back(void)
{
	Folder *f = base();

	if (mode == VIEW) {
		close_view();
	} else if (f && f->found) {
		folder_free(f->found);
		f->found = NULL;
	} else if (f) {
		for (int i = 0; i < f->n; i++)
			f->m[i]->marked = false;
	}
}

static void do_quit(void)
{
	if (mode == VIEW)
		do_back();
	else if (sending)
		say(true, "a mail is still being sent. Q leaves anyway and drops it");
	else
		quitting = true;
}
static void do_abandon(void) { if (!sending || sure("leave while mail is being sent?")) quitting = true; }

static void do_mark(void)
{
	Msg *m = current();

	if (m)
		m->marked = !m->marked;
	go(1);
}

static void do_markall(void)
{
	Folder *f = F();
	bool any = false;

	for (int i = 0; f && i < f->n; i++)
		any |= f->m[i]->marked;
	for (int i = 0; f && i < f->n; i++)
		f->m[i]->marked = !any;
}

static void toggle(unsigned bit)
{
	int n;
	Msg **t = targets(&n);

	if (n)
		flag(A(), F(), t, n, bit, !(t[0]->flags & bit));
	for (int i = 0; i < n; i++)
		t[i]->marked = false;
	free(t);
}
static void do_star(void) { toggle(FLAGGED); }
static void do_unread(void) { toggle(SEEN); if (mode == VIEW) close_view(); }

static char *role_path(Account *a, int role)
{
	static const char *const def[] = { "", "INBOX", "Sent", "Drafts", "Trash", "Archive", "Junk" };

	for (int i = 0; i < a->nf; i++)
		if (a->f[i]->role == role)
			return sdup(a->f[i]->path);
	return sdup(a->special[role] ? a->special[role] : def[role]);
}

/* takes the mails off the screen at once; the list is read again when the server has done it */
static void remove_mails(int type, char *dest)
{
	settle();
	Folder *f = F();
	int n, w = 0, at, unread = 0;
	Msg **t = targets(&n);
	bool reading = mode == VIEW;
	Job j = { .type = type, .arg = dest };

	if (!n) {
		free(t);
		free(dest);
		return;
	}
	j.folder = sdup(f->path);
	j.validity = f->validity;
	j.uid = grow(NULL, n * sizeof *j.uid);
	for (int i = 0; i < n; i++) {
		j.uid[j.n++] = t[i]->uid;
		if (type == J_COPY)
			t[i]->marked = false;
	}
	if (type != J_COPY) {
		at = f->cur;
		for (int i = 0; i < f->n; i++) {
			bool out = false;

			for (int k = 0; k < n; k++)
				out |= f->m[i] == t[k];
			if (!out) {
				f->m[w++] = f->m[i];
				continue;
			}
			unread += !(f->m[i]->flags & SEEN);
			if (i < f->cur)
				at--;
			if (type == J_DELETE)
				msg_free(f->m[i]);
			f->m[i] = NULL;
		}
		unread = unread < base()->unread ? unread : base()->unread;
		base()->unread -= unread;
		f->n = w;
		f->gen++;
		f->cur = at >= w ? w - 1 : at;
		if (f->cur < 0)
			f->cur = 0;
		rearrange(f, f->n ? f->m[f->cur] : NULL);       /* answers may have lost their parent */
		if (f != base())
			base()->gen++;
	}
	if (type == J_MOVE) {
		gone = (struct Gone){ .f = f, .a = A(), .j = j, .m = t, .unread = unread, .until = now() + UNDO_SECONDS * 1000 };
		say(false, "%d mail%s moved to %s, z undoes it", n, n > 1 ? "s" : "", dest);
	} else {
		job(A(), j);
		free(t);
	}
	if (type != J_COPY && reading) {
		close_view();
		if (f->n)
			open_mail(f->m[f->cur]);
	}
}

static void do_delete(void)
{
	Folder *f = F();
	int n;
	Msg **t = targets(&n);

	free(t);
	if (!n)
		return;
	if (base()->role != R_TRASH && f->role != R_DRAFTS)
		remove_mails(J_MOVE, role_path(A(), R_TRASH));
	else if (n == 1 ? sure("delete this mail for good?") : sure("delete %d mails for good?", n))
		remove_mails(J_DELETE, NULL);
}
static void do_archive(void) { if (base() && base()->role != R_ARCHIVE) remove_mails(J_MOVE, role_path(A(), R_ARCHIVE)); }

static void do_undo(void)
{
	Folder *f = gone.f;

	if (!f) {
		say(false, "nothing to undo. A move can be undone for %d seconds, while its folder is open", UNDO_SECONDS);
		return;
	}
	close_view();
	f->m = grow(f->m, (f->n + gone.j.n + 1) * sizeof *f->m);
	memcpy(f->m + f->n, gone.m, gone.j.n * sizeof *f->m);
	f->n += gone.j.n;
	f->gen++;
	base()->unread += gone.unread;
	rearrange(f, gone.m[0]);
	free(gone.j.folder);
	free(gone.j.arg);
	free(gone.j.uid);
	free(gone.m);
	gone.f = NULL;
}

static void move_to(int type)
{
	Item *it = grow(NULL, (A()->nf + 1) * sizeof *it);
	int *to = grow(NULL, (A()->nf + 1) * sizeof *to), n = 0, r;
	char *s = NULL;

	for (int i = 0; i < A()->nf && current(); i++)
		if (A()->f[i]->select && i != A()->cur) {
			to[n] = i;
			it[n++] = (Item){ sdup(A()->f[i]->name), NULL, false, NULL };
		}
	if (current()) {
		r = sheet(type == J_MOVE ? "move to" : "copy to", it, n, "make a new folder: %s", &s);
		if (r >= 0)
			s = sdup(A()->f[to[r]]->path);
		else if (s)
			job(A(), (Job){ .type = J_MKDIR, .folder = sdup(s) });
	}
	if (s)
		remove_mails(type, s);
	items_free(it, n);
	free(to);
}
static void do_move(void) { move_to(J_MOVE); }
static void do_copy(void) { move_to(J_COPY); }

static void do_threads(void)
{
	Msg *m = current();
	Folder *f = F();

	threads = !threads;
	for (int i = 0; i < naccounts; i++)
		for (int k = 0; k < accounts[i]->nf; k++) {
			arrange(accounts[i]->f[k]);
			if (accounts[i]->f[k]->found)
				arrange(accounts[i]->f[k]->found);
		}
	if (f)
		rearrange(f, m);
}

static void do_search(void)
{
	Folder *f = base();
	char *s, *t, field;

	if (mode == VIEW) {
		if (!(s = ask("find", view_find ? view_find : "", 0)))
			return;
		set(&view_find, *s ? s : NULL);
		view_top--;
	} else {
		if (!f || !(s = ask("search", f->found ? f->found->query : "", 's')))
			return;
		if (!s[strspn(s, " ")]) {
			free(s);
			return;
		}
		for (const char *q = s; next_term(&q, &field, &t); free(t))
			if ((field == 'a' || field == 'z') && !day_start(t)) {
				say(true, "\"%s\" is not a date. since: and before: take 2026, 2026-03 or 2026-03-05", t);
				free(t);
				free(s);
				return;
			}
		settle();                       /* or the server finds what was just moved */
		folder_free(f->found);
		f->found = grow(NULL, sizeof *f);
		*f->found = (Folder){ .path = sdup(f->path), .name = sdup(f->name), .role = f->role, .query = s, .select = true };
		load(A(), f->found, false);
		return;
	}
	for (int i = view_top + 1; view_find && i < nlines; i++)
		if (find(view->text.s + lines[i].off, lines[i].len, view_find)) {
			view_top = i;
			return;
		}
	if (view_find)
		say(false, "not found below");
}

static void do_again(void)
{
	if (!view_find) {
		do_next_unread();
		return;
	}
	for (int i = view_top + 1; view_find && i < nlines; i++)
		if (find(view->text.s + lines[i].off, lines[i].len, view_find)) {
			view_top = i;
			return;
		}
}

static void do_check(void)
{
	Account *a = A();

	if (a->state_text && starts(a->state_text, "refused")) {
		if (a->passcmd) {
			leave();
			if (!get_password(a, true))
				say(true, "%s", a->err);
			back();
		} else if (a->in.host) {
			char *s = ask("password", "", '*');

			if (!s || !*s) {
				free(s);
				return;
			}
			set(&a->pass, s);
			vault_save();
		}
	}
	job(a, (Job){ .type = J_RETRY });
}

static void do_html(void)
{
	Msg *m = current();

	if (!m || !m->raw)
		return;
	want_html = !view->html;
	show_mail(m);
}
static void do_headers(void) { Msg *m = current(); headers_shown = !headers_shown; if (m && m->raw) show_mail(m); }

/* ---- links and files ---- */

static bool copy(const char *s)
{
	const char *c = copycmd ? copycmd : getenv("WAYLAND_DISPLAY") ? "wl-copy" : getenv("DISPLAY") ? "xclip -selection clipboard" : NULL;
	char *argv[] = { "sh", "-c", (char *)c, NULL };
	Buf b = { .s = (char *)s, .n = strlen(s) };

	if (c)
		return !run(argv, &b, NULL, NULL, 0, NULL, false);
	Buf o = {0};    /* no window system: the terminal itself may take it */
	b64(&o, s, strlen(s), 0);
	printf("\033]52;c;%s\a", o.s);
	fflush(stdout);
	bfree(&o);
	return true;
}

/* drops the parts of a link that only say who clicked */
static char *untrack(const char *url)
{
	static const char *const bad[] = { "utm_", "fbclid=", "gclid=", "mc_eid=", "mc_cid=", "_hsenc=", "_hsmi=", "mkt_tok=",
		"igshid=", "msclkid=", "yclid=", "vero_id=", "oly_enc_id=", "oly_anon_id=", "s_cid=" };
	const char *q = strchr(url, '?');
	Buf b = {0};
	char sep = '?';

	if (!q)
		return sdup(url);
	add(&b, url, q - url);
	for (q++; *q && *q != '#';) {
		size_t n = strcspn(q, "&#");
		bool drop = false;

		for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
			drop |= starts(q, bad[i]);
		if (!drop && n) {
			addc(&b, sep);
			add(&b, q, n);
			sep = '&';
		}
		q += n;
		if (*q == '&')
			q++;
	}
	adds(&b, q);
	return b.s;
}

/* a harmless file name out of whatever the mail says */
static char *filename(const Part *p)
{
	char *s = clean(p->name && *p->name ? p->name : !strcmp(p->type, "message/rfc822") ? "mail.eml" : "unnamed"), *b = strrchr(s, '/');

	b = sdup(b ? b + 1 : s);
	free(s);
	for (s = b; *s; s++)
		if (*s == '\\' || (s == b && (*s == '.' || *s == '-')))
			*s = '_';
	if (!*b)
		set(&b, sdup("unnamed"));
	return b;
}

static bool save_as(const char *path, const Buf *b)
{
	char *p = sdup(path);

	for (int i = 1; i < 1000; i++) {        /* never over an existing file */
		if (writefile(p, b->s, b->n, false)) {
			say(false, "saved %s", p);
			free(p);
			return true;
		}
		if (errno != EEXIST)
			break;
		set(&p, fmt("%s.%d", path, i));
	}
	say(true, "%s: %s", p, strerror(errno));
	free(p);
	return false;
}

static Item file_item(int i)
{
	const Part *p = view->att[i];

	return (Item){ clean(p->name && *p->name ? p->name : "(no name)"), size(p->len), false, NULL };
}

static void do_save(void)
{
	int n = view->natt, r = n;
	Item *it = grow(NULL, (n + 2) * sizeof *it);
	char *name, *def, *path = NULL, *h;
	struct stat st;

	for (int i = 0; i < n; i++)
		it[i] = file_item(i);
	it[n] = (Item){ sdup("the whole mail"), NULL, false, NULL };
	it[n + 1] = (Item){ sdup("all files"), NULL, false, NULL };
	if (n)
		r = sheet("save", it, n + 1 + (n > 1), NULL, NULL);
	if (r >= 0) {
		name = r == n ? sdup("mail.eml") : r < n ? filename(view->att[r]) : sdup("");
		def = fmt("%s/%s", downloads, name);
		path = ask(r > n ? "save them in" : "save as", def, 'p');
		free(def);
		free(name);
	}
	if (path) {
		h = home(path);
		mkdirs(r > n ? h : downloads);
		for (int i = 0; i <= n; i++) {
			Buf b = {0};
			char *fn = i == n ? sdup("mail.eml") : filename(view->att[i]), *full;

			if (i == r || (r > n && i < n)) {
				if (i == n)             /* our own copy: the list may have lost it meanwhile */
					add(&b, view->keep[0].s, view->keep[0].n);
				else
					mime_decode(view->att[i], &b);
				full = !stat(h, &st) && S_ISDIR(st.st_mode) ? fmt("%s/%s", h, fn) : sdup(h);
				save_as(full, &b);
				free(full);
			}
			free(fn);
			bfree(&b);
		}
		free(h);
		free(path);
	}
	items_free(it, n + 2);
}

static void open_file(int n)
{
	char *f = filename(view->att[n]);

	if (sure("open %s with another program?", f)) {
		Buf b = {0};
		char *ext = strrchr(f, '.'), *p = tmppath(ext ? ext : "");

		mime_decode(view->att[n], &b);
		if (writefile(p, b.s, b.n, false))
			spawn("xdg-open", p);
		else
			say(true, "%s: %s", p, strerror(errno));
		bfree(&b);
		free(p);
	}
	free(f);
}

static void open_link(int n)
{
	char *full = sdup(view->links.v[n]), *lie = strchr(full, '\n'), *u;

	if (lie)
		*lie++ = 0;
	u = untrack(full);
	if (starts(u, "mailto:")) {
		char *to = sndup(u + 7, strcspn(u + 7, "?"));

		open_draft(draft_new(A(), to));
		free(to);
	} else if (lie && !sure("the text says %s but the link goes to %s. go on?", lie, u)) {
		;
	} else if (A()->route != DIRECT && !browser) {
		/* the browser would show the address this account hides */
		say(!copy(u), "copied, not opened, because your browser may not use %s: %s", routes[A()->route], u);
	} else {
		spawn(browser ? browser : "xdg-open", u);
		say(false, "opened %s", u);
	}
	free(u);
	free(full);
}

/* where every link really goes, and the files if they are wanted too */
static int pick_link(const char *title, bool files)
{
	int n = view->links.n, all = n + (files ? view->natt : 0), r = -1;
	Item *it = grow(NULL, (all + 1) * sizeof *it);

	for (int i = 0; i < n; i++) {
		char *full = sdup(view->links.v[i]), *lie = strchr(full, '\n');

		if (lie)
			*lie++ = 0;
		it[i] = (Item){ fmt("%d  %s", i + 1, full), lie ? fmt("shown as %s", lie) : NULL, lie != NULL, NULL };
		free(full);
	}
	for (int i = n; i < all; i++)
		it[i] = file_item(i - n);
	if (all)
		r = sheet(title, it, all, NULL, NULL);
	else
		say(false, files ? "no links or files here" : "no links here");
	items_free(it, all);
	return r;
}

static void do_link(void)
{
	int r = pick_link("open", true);

	if (r >= view->links.n)
		open_file(r - view->links.n);
	else if (r >= 0)
		open_link(r);
}

static void do_yank(void)
{
	int r = view->links.n == 1 ? 0 : pick_link("copy", false);
	char *full, *u;

	if (r < 0)
		return;
	full = sndup(view->links.v[r], strcspn(view->links.v[r], "\n"));
	u = untrack(full);
	if (copy(u))
		say(false, "copied %s", u);
	else
		say(true, "could not copy. link: %s", u);
	free(u);
	free(full);
}

static void do_pipe(void)
{
	char *c = ask("pipe the mail to", "", 0), *argv[] = { "sh", "-c", c, NULL };

	if (c && *c) {
		Buf b = view->keep[0];
		int r;

		leave();
		r = run(argv, &b, NULL, NULL, 0, NULL, true);
		printf("\n[exit code %d, Enter goes back]", r);
		fflush(stdout);
		while ((r = getchar()) != '\n' && r != EOF)
			;
		back();
	}
	free(c);
}

static void do_key(void)                /* takes a key that came with the mail */
{
	Msg *m = current();
	Buf k = {0};
	char *only = NULL, *note = NULL, *h, *from = NULL, *n = NULL;
	const char *p = view->from ? view->from : "", *a;

	next_addr(&p, &n, &from);
	for (int i = 0; i < view->natt && !k.n; i++)
		if (!strcmp(view->att[i]->type, "application/pgp-keys"))
			mime_decode(view->att[i], &k);
	if (!k.n && (a = strstr(view->text.s, "-----BEGIN PGP PUBLIC KEY BLOCK-----")))
		adds(&k, a);
	if (!k.n && m && m->raw && from && (h = hdr_get(m->raw, m->rawlen, "Autocrypt"))) {
		char *s = fmt(";%s", h), *addr = param(s, "addr"), *data = param(s, "keydata");

		if (addr && data && !strcasecmp(addr, from)) {
			unb64(&k, data, strlen(data));
			only = sdup(addr);
		}
		free(s);
		free(addr);
		free(data);
		free(h);
	}
	if (!k.n)
		say(false, "no PGP key came with this mail");
	else if (sure("add the PGP key from this mail to your keyring?")) {
		bool good = pgp_import(&k, only, &note);

		say(!good, "%s", note);
	}
	free(note);
	free(only);
	free(from);
	free(n);
	bfree(&k);
}

static void do_contact(void)
{
	Msg *m = current();
	char *s = m ? addrs(mode == VIEW ? view->from : m->from) : NULL, *e;
	FILE *f;

	if (s && *s && (e = ask("add to contacts", s, 0))) {
		char *dir = sndup(contacts, strrchr(contacts, '/') - contacts);

		mkdirs(dir);
		free(dir);
		if ((f = fopen(contacts, "ae"))) {
			fprintf(f, "%s\n", e);
			fclose(f);
			say(false, "added. Tab completes it");
		} else {
			say(true, "%s: %s", contacts, strerror(errno));
		}
		free(e);
	}
	free(s);
}

static void do_unsub(void)
{
	const char *m, *h;
	char *to;

	if (!view->unsub) {
		say(false, "this mail names no way to unsubscribe");
	} else if ((m = strstr(view->unsub, "<mailto:"))) {
		Draft *d;
		const char *s;

		to = sndup(m + 8, strcspn(m + 8, "?>"));
		d = draft_new(A(), to);
		s = strstr(m, "subject=");
		set(&d->subject, s ? sndup(s + 8, strcspn(s + 8, "&>")) : sdup("unsubscribe"));
		set(&d->body, sdup("unsubscribe\n"));
		free(to);
		open_draft(d);
	} else if ((h = strstr(view->unsub, "<http"))) {
		to = sndup(h + 1, strcspn(h + 1, ">"));
		say(!copy(to), "copied, open it to unsubscribe: %s", to);
		free(to);
	}
}

/* ---- writing ---- */

static void check_keys(void)
{
	const char *list[] = { draft->to, draft->cc, draft->bcc }, *f = draft->from;
	char *n, *e;
	bool all = true;
	Key k;

	for (int i = 0; i < nlocks; i++) {
		free(locks[i].who);
		free(locks[i].key.fpr);
	}
	nlocks = 0;
	for (int i = 0; i < 3; i++)
		while (next_addr(&list[i], &n, &e)) {
			locks = grow(locks, (nlocks + 1) * sizeof *locks);
			locks[nlocks] = (Lock){ clean(e), pgp_find(e, false) };
			all &= locks[nlocks++].key.fpr != NULL;
			free(n);
			free(e);
		}
	own = false;
	if (next_addr(&f, &n, &e)) {
		k = pgp_find(draft->a->key ? draft->a->key : e, true);
		own = k.fpr != NULL;
		free(k.fpr);
		free(n);
		free(e);
	}
	/* encrypts by itself when everyone can read it; what quotes a secret stays encrypted */
	if (!draft->chosen)
		draft->encrypt = draft->secret || (draft->a->encrypt && all && own && nlocks);
}

static void open_draft(Draft *d)
{
	close_view();
	draft = d;
	review_top = 0;
	mode = REVIEW;
	check_keys();
}

static void close_draft(bool drop)
{
	if (drop)
		draft_free(draft);
	draft = NULL;
	mode = LIST;
	if (nheld)
		open_draft(held[--nheld]);
}

static void do_edit(void)
{
	char *p = tmppath(".eml"), *sh = fmt("%s \"$1\"", editor), *argv[] = { "sh", "-c", sh, "sh", p, NULL };
	Buf b = {0}, a = {0};
	int r;

	draft_write(draft, &b);
	if (!writefile(p, b.s, b.n, false)) {
		say(true, "%s: %s", p, strerror(errno));
	} else {
		leave();
		r = run(argv, NULL, NULL, NULL, 0, NULL, true);
		back();
		if (r == -1 || r == 127)
			say(true, "the editor \"%s\" did not start", editor);
		if (readfile(p, &a)) {
			draft_read(draft, a.s);
			OPENSSL_cleanse(a.s, a.n);
		}
		unlink(p);
		check_keys();
	}
	OPENSSL_cleanse(b.s, b.n);
	bfree(&a);
	bfree(&b);
	free(p);
	free(sh);
}

static void write_mail(Draft *d, bool asked)
{
	char *s;

	open_draft(d);
	if (!asked) {
		if (!*d->to && (!(s = ask("to", "", 'a')) || (set(&d->to, s), false))) {
			close_draft(true);
			return;
		}
		if (!*d->subject && (!(s = ask("subject", "", 0)) || (set(&d->subject, s), false))) {
			close_draft(true);
			return;
		}
	}
	do_edit();
}
static void do_write(void) { write_mail(draft_new(A(), ""), false); }

static void answer(int how)
{
	Msg *m = current();
	Folder *f = F();
	Draft *d;

	if (!m) {
		if (mode == VIEW)
			say(true, "this mail is no longer in the folder");
		return;
	}
	if (mode == LIST) {
		after = how;
		open_mail(m);
		return;
	}
	if (how == 'f') {
		d = draft_forward(A(), view);
	} else {
		d = draft_reply(A(), m, view, how == 'R');
		d->refolder = sdup(f->path);
		d->reuid = m->uid;
		d->revalidity = f->validity;
	}
	write_mail(d, how != 'f');
}
static void do_reply(void) { answer('r'); }
static void do_replyall(void) { answer('R'); }
static void do_forward(void) { answer('f'); }

static void do_open_draft(void)
{
	Msg *m = current();
	Folder *f = F();
	Draft *d;

	if (!m || mode != VIEW)
		return;
	if (view->sig.encrypted && !view->sig.decrypted) {
		say(true, "%s", view->sig.note);
		return;
	}
	d = draft_recall(A(), view);
	d->oldfolder = sdup(f->path);
	d->olduid = m->uid;
	d->oldvalidity = f->validity;
	open_draft(d);
}

static bool mentions_file(const char *s)
{
	for (; *s; s = nextline(s)) {
		size_t n = strcspn(s, "\n");

		if (n >= 21 && !memcmp(s, "---- Forwarded mail -", 21))
			break;
		if (*s != '>' && (find(s, n, "attached") || find(s, n, "attachment")))
			return true;
	}
	return false;
}

static void ship(int type, char *folder)
{
	char *err = NULL;
	Mail *m;

	if (!(m = draft_mail(draft, type == J_SAVE, &err))) {
		say(true, "%s", err);
		free(err);
		free(folder);
		return;
	}
	draft->sending = true;
	sending++;
	/* one copy of the folder name: where to save it, or where the copy goes */
	job(draft->a, (Job){ .type = type, .mail = m, .draft = draft, .folder = type == J_SAVE ? folder : NULL,
	    .arg = type == J_SEND ? folder : NULL });
	say(false, type == J_SEND ? "sending, you can go on" : "saving the draft");
	close_draft(false);
}

static void do_send(void)
{
	if (!*draft->subject && !sure("send without a subject?"))
		return;
	if (!draft->att.n && mentions_file(draft->body) && !sure("the text speaks of an attachment, but there is none. Send?"))
		return;
	if (draft->secret && !draft->encrypt && !sure("this quotes ENCRYPTED mail and will go out readable. send it?"))
		return;
	ship(J_SEND, draft->a->savesent ? role_path(draft->a, R_SENT) : NULL);
}

static void do_later(void) { ship(J_SAVE, role_path(draft->a, R_DRAFTS)); }
static void do_drop(void)
{
	int k = choose("drop this mail?", "y drop|p keep as a draft|n go back");

	if (k == 'y')
		close_draft(true);
	else if (k == 'p')
		do_later();
}

static void do_attach(void)
{
	char *s = ask("attach", "", 'p'), *h = s ? home(s) : NULL;
	struct stat st;

	if (h && *h) {
		if (stat(h, &st) || !S_ISREG(st.st_mode) || access(h, R_OK))
			say(true, "%s is not a file I can read", h);
		else
			push(&draft->att, sdup(h));
	}
	free(h);
	free(s);
}

static void do_detach(void)
{
	char *s = draft->att.n > 1 ? ask("remove which file? a", "", 0) : sdup("1");
	int n = s ? atoi(s) : 0;

	if (n >= 1 && n <= draft->att.n) {
		free(draft->att.v[n - 1]);
		memmove(&draft->att.v[n - 1], &draft->att.v[n], (draft->att.n - n + 1) * sizeof *draft->att.v);
		draft->att.n--;
	}
	free(s);
}

static void do_sign(void) { draft->sign = !draft->sign; }
static void do_meta(void) { draft->keepmeta = !draft->keepmeta; }
static void do_encrypt(void)
{
	if (draft->encrypt && draft->secret && !sure("this quotes ENCRYPTED mail. send it readable?"))
		return;
	draft->encrypt = !draft->encrypt;
	draft->chosen = true;
}

static void do_lookup(void)
{
	for (int i = 0; i < nlocks; i++)
		if (!locks[i].key.fpr && locks[i].key.trust != '2') {
			char *note = NULL;
			Account copy_ = { .route = draft->a->route, .proxy = draft->a->proxy, .sam = -1 };
			bool good;

			if (!sure("ask %s for the PGP key of %s, over %s?", strrchr(locks[i].who, '@') ? strrchr(locks[i].who, '@') + 1 : "?",
			    locks[i].who, routes[draft->a->route]))
				continue;
			/* its own circuit: the key server need not meet the mail server's visitor */
			char *id = randhex(16);
			strcpy(copy_.circuit, id);
			free(id);
			say(false, "looking for the key of %s", locks[i].who);
			draw();
			good = pgp_lookup(&copy_, locks[i].who, &note);
			if (copy_.sam >= 0)
				close(copy_.sam);
			say(!good, "%s", note);
			free(note);
		}
	check_keys();
}

static void do_ownkey(void)
{
	const char *f = draft->from;
	char *n, *e, *p;
	Buf b = {0};
	Key k = {0};

	if (next_addr(&f, &n, &e)) {
		k = pgp_find(draft->a->key ? draft->a->key : e, true);
		free(n);
		free(e);
	}
	if (!k.fpr || !pgp_export(k.fpr, &b)) {
		say(true, "there is no PGP key for this address");
	} else {
		p = tmppath(".asc");
		if (writefile(p, b.s, b.n, false))
			push(&draft->att, fmt("%s\nkey-%s.asc", p, k.fpr + strlen(k.fpr) - 16));
		free(p);
	}
	free(k.fpr);
	bfree(&b);
}

static void do_from(void)
{
	Account *a = draft->a;
	int n = 0, at = -1, total = 0;
	const char *f = draft->from;
	char *name = NULL, *e = NULL;

	/* goes round the addresses of this account; another account is another network */
	next_addr(&f, &name, &e);
	total = a->aliases.n + 1;
	for (n = 0; n < total; n++)
		if (e && !strcasecmp(e, n ? a->aliases.v[n - 1] : a->address))
			at = n;
	n = (at + 1) % total;
	set(&draft->from, addr_text(a->name ? a->name : "", n ? a->aliases.v[n - 1] : a->address));
	free(name);
	free(e);
	check_keys();
	if (total == 1)
		say(false, "this account has one address. More go in aliases = a@x, b@x");
}

static void do_suspend(void) { leave(); raise(SIGSTOP); back(); }
static void do_help(void);

static struct Cmd { int key[3]; const char *name; int where; void (*f)(void); const char *help, *group; } cmds[] = {
	{ { 'r' }, "reply", LIST | VIEW, do_reply, "answer the sender", "answer and write" },
	{ { 'R' }, "reply-all", LIST | VIEW, do_replyall, "answer everyone", "answer and write" },
	{ { 'f' }, "forward", LIST | VIEW, do_forward, "pass it on, with the files", "answer and write" },
	{ { 'm' }, "write", LIST | VIEW, do_write, "a new mail", "answer and write" },
	{ { '\n', 'l', SCR_RIGHT }, "open", LIST, do_open, "read it", "this mail" },
	{ { 'a' }, "archive", LIST | VIEW, do_archive, "to the archive", "this mail" },
	{ { 'd', SCR_DEL }, "delete", LIST | VIEW, do_delete, "to the trash; in the trash: for good", "this mail" },
	{ { 'z' }, "undo", LIST | VIEW, do_undo, "bring back what was just moved or deleted", "this mail" },
	{ { 'M' }, "move", LIST | VIEW, do_move, "to another folder", "this mail" },
	{ { 'C' }, "copy", LIST | VIEW, do_copy, "to another folder", "this mail" },
	{ { '!' }, "star", LIST | VIEW, do_star, "important, or not", "this mail" },
	{ { 'u' }, "unread", LIST | VIEW, do_unread, "unread, or read", "this mail" },
	{ { ' ' }, "mark", LIST, do_mark, "the next command then takes all marked", "this mail" },
	{ { 'A' }, "mark-all", LIST, do_markall, "all, or none", "this mail" },
	{ { ' ' }, "page", VIEW, do_space, "read on; at the end the next unread mail", "read" },
	{ { 'v' }, "html", VIEW, do_html, "plain or HTML version", "read" },
	{ { 'H' }, "headers", VIEW, do_headers, "all of them", "read" },
	{ { 'o' }, "open-link", VIEW, do_link, "a link or a file", "read" },
	{ { 'y' }, "copy-link", VIEW, do_yank, "to the clipboard", "read" },
	{ { 's' }, "save", VIEW, do_save, "a file or the mail", "read" },
	{ { 'n' }, "find-next", VIEW, do_again, "again, or the next unread mail", "read" },
	{ { '|' }, "pipe", VIEW, do_pipe, "the raw mail into a command", "read" },
	{ { 'y' }, "send", REVIEW, do_send, "hand it over now", "send" },
	{ { 'e', '\n' }, "edit", REVIEW, do_edit, "the text, addresses and subject", "send" },
	{ { 'p' }, "postpone", REVIEW, do_later, "keep it as a draft", "send" },
	{ { 'q', 27 }, "drop", REVIEW, do_drop, "throw it away", "send" },
	{ { 'a' }, "attach", REVIEW, do_attach, "add a file", "what goes out" },
	{ { 'd' }, "detach", REVIEW, do_detach, "remove a file", "what goes out" },
	{ { 'f' }, "from", REVIEW, do_from, "your next address", "what goes out" },
	{ { 's' }, "sign", REVIEW, do_sign, "yes or no", "what goes out" },
	{ { 'x' }, "encrypt", REVIEW, do_encrypt, "yes or no", "what goes out" },
	{ { 'l' }, "find-key", REVIEW, do_lookup, "ask the other mail provider for it", "what goes out" },
	{ { 'K' }, "attach-key", REVIEW, do_ownkey, "your own public key", "what goes out" },
	{ { 'i' }, "keep-metadata", REVIEW, do_meta, "place and camera data in photos, yes or no", "what goes out" },
	{ { 'n' }, "next-unread", LIST, do_next_unread, "the next unread mail, in any folder", "find" },
	{ { '/' }, "search", LIST | VIEW, do_search, "this folder, or the open mail", "find" },
	{ { 11, 'c' }, "folder", LIST | VIEW, do_goto, "any folder of any account; 1 to 9 pick an account", "find" },
	{ { 'J', '\t' }, "next", LIST | VIEW, do_next, "folder, or mail while reading", "find" },
	{ { 'K', SCR_BTAB }, "previous", LIST | VIEW, do_prev, "folder, or mail while reading", "find" },
	{ { 't' }, "threads", LIST, do_threads, "conversations on or off", "find" },
	{ { '$' }, "check", LIST, do_check, "for new mail now, connect again", "find" },
	{ { '+' }, "contact", LIST | VIEW, do_contact, "add the sender to your contacts", "sender" },
	{ { 'I' }, "import-key", VIEW, do_key, "take the PGP key that came with it", "sender" },
	{ { 'U' }, "unsubscribe", VIEW, do_unsub, "leave the mailing list", "sender" },
	{ { 'j', SCR_DOWN }, "down", 7, do_down, "one down", "move around" },
	{ { 'k', SCR_UP }, "up", 7, do_up, "one up", "move around" },
	{ { 6, SCR_PGDN }, "page-down", 7, do_pgdn, "a page down", "move around" },
	{ { 2, SCR_PGUP }, "page-up", 7, do_pgup, "a page up", "move around" },
	{ { 4 }, "half-down", 7, do_half, "half a page", "move around" },
	{ { 21 }, "half-up", 7, do_halfup, "half a page", "move around" },
	{ { 'g', SCR_HOME }, "top", 7, do_top, "the first line", "move around" },
	{ { 'G', SCR_END }, "end", 7, do_end, "the last line", "move around" },
	{ { '?', 15 }, "help", 7, do_help, "this list", "epistle" },
	{ { 27, 'h', SCR_LEFT }, "back", LIST | VIEW, do_back, "also ends a search and removes marks", "epistle" },
	{ { 'q' }, "quit", LIST | VIEW, do_quit, "or back, when something is open", "epistle" },
	{ { 'Q', 3 }, "abandon", LIST | VIEW, do_abandon, "leave at once", "epistle" },
	{ { 26 }, "suspend", 7, do_suspend, "to the shell, fg comes back", "epistle" },
};
#define NCMDS ((int)(sizeof cmds / sizeof *cmds))

static const char *keyname_(int k, char *b)
{
	if (!k) return "";
	if (k == ' ') return "space";
	if (k == '\n') return "enter";
	if (k == '\t') return "tab";
	if (k == 27) return "esc";
	if (k == SCR_DEL) return "del";
	if (k == SCR_LEFT) return "left";
	if (k == SCR_RIGHT) return "right";
	if (k >= 0x1000000) return "";
	if (k < 32) sprintf(b, "^%c", k + 96);
	else {
		Buf u = {0};

		addu(&u, k);
		strcpy(b, u.s);
		bfree(&u);
	}
	return b;
}

static void do_help(void)
{
	Item *it = grow(NULL, NCMDS * sizeof *it);
	int at[NCMDS], n = 0, r;

	for (int i = 0; i < NCMDS; i++) {
		Buf k = {0};
		char b[8];

		if (!(cmds[i].where & mode) || cmds[i].f == do_help)
			continue;
		add(&k, "", 0);
		for (int o = 0; o < 3; o++)
			if (*keyname_(cmds[i].key[o], b))
				addf(&k, "%s%s", k.n ? " " : "", keyname_(cmds[i].key[o], b));
		it[n] = (Item){ fmt("%-15s%s", cmds[i].name, cmds[i].help), k.s, false, cmds[i].group };
		at[n++] = i;
	}
	r = sheet("keys, enter runs one", it, n, NULL, NULL);
	items_free(it, n);
	if (r >= 0)
		cmds[at[r]].f();
}

/* bind = x archive */
static void rebind(void)
{
	for (int i = 0; i < binds.n; i++) {
		char *s = binds.v[i], *name = strchr(s, ' ');
		const char *end = s + strlen(s);
		uint32_t key;
		bool done = false;

		if (!name)
			continue;
		utf8(s, end, &key);
		if (starts(s, "space ")) key = ' ';
		else if (starts(s, "tab ")) key = '\t';
		else if (starts(s, "enter ")) key = '\n';
		else if (*s == '^' && s[1] != ' ') key = s[1] & 31;
		name = trim(name);
		for (int c = 0; c < NCMDS; c++)
			if (!strcmp(cmds[c].name, name)) {
				for (int o = 0; o < NCMDS; o++)
					if (o != c && cmds[o].where & cmds[c].where) {
						for (int i = 0; i < 3; i++)
							if (cmds[o].key[i] == (int)key)
								cmds[o].key[i] = 0;
					}
				cmds[c].key[0] = key;
				done = true;
			}
		if (!done)
			say(true, "bind: there is no command \"%s\"", name);
	}
}

/* a click runs the thing under it; returns a key to go on with, or 0 */
static int mouse(void)
{
	struct Hit *h = hit_at(my, mx);
	Folder *f = F();

	if (!h)
		return 0;
	if (h->kind == 'k')
		return h->a;
	if (h->kind == 'f' && mode != REVIEW)
		pick(h->a, h->n);
	else if (h->kind == 'c')
		f->m[h->n]->marked = !f->m[h->n]->marked;
	else if (h->kind == 'm')
		f->cur = h->n, mode == VIEW ? step(0) : do_open();
	else if (h->kind == 'l')
		open_link(h->n);
	else if (h->kind == 'a')
		open_file(h->n);
	return 0;
}

static bool getkey_now(void) { return key_now() != -1; }
static void on_stop(int s) { (void)s; stop = 1; if (reading) alarm(5); }

bool ui_open(void)
{
	struct sigaction sa = { .sa_handler = on_stop };

	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	tty_leave = leave;
	tty_back = back;
	return scr_open();
}

int ui(Draft *first)
{
	int k;

	if (!tty_leave && !ui_open())
		return 1;
	cover = false;
	rebind();
	if (first) {
		for (shown = 0; accounts[shown] != first->a; shown++)
			;
		write_mail(first, *first->to != 0);
	}
	while (!quitting) {
		draw();
		if ((k = getkey(true)) == -1)
			break;
		if (k == -2) {
			take_events();
			continue;
		}
		set(&message, NULL);
		if (k == SCR_RESIZE)
			continue;
		if (k == 12) {
			scr_redraw();
			continue;
		}
		if (k == SCR_WHEELUP || k == SCR_WHEELDOWN) {
			go(k == SCR_WHEELUP ? -3 : 3);
			continue;
		}
		if (k == SCR_CLICK && !(k = mouse()))
			continue;
		if (k >= '1' && k <= '9' && mode != REVIEW && k - '1' < naccounts)
			pick(k - '1', 0);
		for (int i = 0; i < NCMDS && k; i++)
			if (cmds[i].where & mode && (cmds[i].key[0] == k || cmds[i].key[1] == k || cmds[i].key[2] == k)) {
				cmds[i].f();
				break;
			}
	}
	if (stop && draft)      /* the terminal was closed on a finished mail */
		do_later();
	/* let marks and moves reach the server */
	settle();
	for (int i = 0; i < naccounts; i++)
		job(accounts[i], (Job){ .type = J_QUIT });
	for (int t = 0; t < 100; t++) {
		int left = 0;

		for (int i = 0; i < naccounts; i++) {
			bool off = accounts[i]->state_text && *accounts[i]->state_text;

			pthread_mutex_lock(&accounts[i]->lock);
			left += off ? 0 : accounts[i]->waiting;
			pthread_mutex_unlock(&accounts[i]->lock);
		}
		if (!left)
			break;
		if (t == 5) {
			say(false, "finishing. Any key leaves now");
			draw();
		}
		if (t > 5 && getkey_now())
			break;
		usleep(100000);
		take_events();
	}
	close_view();
	scr_leave();
	return 0;
}
