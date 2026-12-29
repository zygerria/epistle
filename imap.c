/* IMAP4rev1. Messages are known by UID only. When the server says that anything
 * changed, the screen asks for the list of UIDs and flags again; there is no
 * table of sequence numbers to keep right. */
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "epistle.h"

#define HEADERS "BODY.PEEK[HEADER.FIELDS (DATE FROM TO CC SUBJECT MESSAGE-ID REFERENCES IN-REPLY-TO CONTENT-TYPE)]"
#define FOUND_MAX 500

typedef struct Node {
	char kind;              /* a atom, s string, l list, 0 nil */
	char *s;
	size_t n;
	struct Node *child, *next;
} Node;

typedef struct {
	Conn *c;
	int tag;
	char *caps, *folder;
	uint32_t exists, validity;
	Buf line;
	char *said;             /* text of the last tagged answer */
	const char *reply;      /* what to say when asked for more */
	void (*on)(Account *, Node *, void *);
	void *arg;
} Imap;

static void node_free(Node *n)
{
	while (n) {
		Node *next = n->next;

		node_free(n->child);
		free(n);
		n = next;
	}
}

/* Values of one answer. s is changed in place; strings point into it. */
static Node *values(char **pp, char *end, int depth)
{
	Node *first = NULL, **tail = &first;
	char *p = *pp;

	while (p < end) {
		Node *n;

		if (*p == ' ') {
			p++;
			continue;
		}
		if (*p == ')')
			break;
		n = grow(NULL, sizeof *n);
		*n = (Node){ .kind = 'a', .s = p };
		*tail = n;
		tail = &n->next;
		if (*p == '(') {
			p++;
			n->kind = 'l';
			if (depth > 30)
				break;
			n->child = values(&p, end, depth + 1);
			if (p < end)
				p++;
		} else if (*p == '"') {
			char *w = ++p;

			n->kind = 's';
			n->s = w;
			while (p < end && *p != '"') {
				if (*p == '\\' && p + 1 < end)
					p++;
				*w++ = *p++;
			}
			n->n = w - n->s;
			p += p < end;
		} else if (*p == '{') {
			size_t k = strtoul(p + 1, &p, 10);

			while (p < end && *p != '\n')
				p++;
			p += p < end;
			if (k > (size_t)(end - p))
				k = end - p;
			n->kind = 's';
			n->s = p;
			n->n = k;
			p += k;
		} else {
			while (p < end && *p != ' ' && *p != ')' && *p != '(') {
				if (*p == '[')  /* BODY[HEADER.FIELDS (A B)] is one word */
					while (p < end && *p != ']')
						p++;
				p += p < end;
			}
			n->n = p - n->s;
			if (n->n == 3 && !strncasecmp(n->s, "NIL", 3))
				n->kind = '0';
		}
	}
	*pp = p;
	return first;
}

static bool is(const Node *n, const char *s) { return n && n->n == strlen(s) && !strncasecmp(n->s, s, n->n); }
static uint32_t num(const Node *n) { return n && n->n && isdigit((unsigned char)*n->s) ? strtoul(n->s, NULL, 10) : 0; }
static char *text(const Node *n) { return n && n->kind != 'l' && n->kind != '0' ? sndup(n->s, n->n) : sdup(""); }

/* one answer, with the literals still in it */
static bool answer(Imap *m)
{
	Buf l = {0};

	m->line.n = 0;
	for (;;) {
		char *b;
		size_t k;

		if (!net_line(m->c, &l))
			break;
		add(&m->line, l.s, l.n);
		if (!l.n || l.s[l.n - 1] != '}' || !(b = strrchr(l.s, '{')) || !isdigit((unsigned char)b[1])) {
			bfree(&l);
			return true;
		}
		k = strtoul(b + 1, NULL, 10);
		if (k > MAX_MAIL || m->line.n + k > MAX_MAIL * 2ul) {
			fail(m->c->a, "the server sent more than %u MB at once", MAX_MAIL >> 20);
			break;
		}
		adds(&m->line, "\r\n");
		if (!net_read(m->c, &m->line, k))
			break;
	}
	bfree(&l);
	return false;
}

static bool cap(const Imap *m, const char *name)
{
	size_t n = strlen(name);

	for (const char *p = m->caps; p && *p; p += strcspn(p, " "), p += *p == ' ')
		if (!strncasecmp(p, name, n) && (p[n] == ' ' || !p[n]))
			return true;
	return false;
}

/* handles "* ..." ; false when the server says goodbye */
static bool untagged(Account *a, Imap *m)
{
	char *p = m->line.s + 2, *end = m->line.s + m->line.n;
	Node *n;
	const char *c;

	if (starts(p, "BYE"))
		return fail(a, "the server hung up: %.120s", p + 3);
	if ((c = starts(p, "CAPABILITY ") ? p + 11 : starts(p, "OK [CAPABILITY ") ? p + 15 : NULL)) {
		set(&m->caps, sndup(c, strcspn(c, "]")));
		return true;
	}
	if (starts(p, "OK [UIDVALIDITY "))
		m->validity = strtoul(p + 16, NULL, 10);
	if (starts(p, "OK") || starts(p, "NO") || starts(p, "BAD") || starts(p, "PREAUTH"))
		return true;
	n = values(&p, end, 0);
	if (n && n->next && isdigit((unsigned char)*n->s)) {
		if (is(n->next, "EXISTS")) {
			a->changed |= num(n) != m->exists;
			m->exists = num(n);
		} else if (is(n->next, "EXPUNGE")) {
			a->changed = true;
			m->exists -= m->exists > 0;
		} else if (is(n->next, "FETCH") && !m->on) {
			a->changed = true;
		}
	}
	if (m->on && n)
		m->on(a, n, m->arg);
	node_free(n);
	return true;
}

/* Sends a command and handles answers until it is done. What follows "{n}\r\n" is sent
 * when the server asks for it. 0 fine, -1 refused, -2 connection lost. */
static int cmd(Account *a, const char *text, size_t n, void (*on)(Account *, Node *, void *), void *arg)
{
	Imap *m = a->state;
	char tag[16];
	size_t at = 0, lit;
	bool sent = false;
	int r = -2;

	snprintf(tag, sizeof tag, "a%d ", ++m->tag);
	m->on = on;
	m->arg = arg;
	if (!net_write(m->c, tag, strlen(tag)))
		goto out;
	while (!sent) {
		const char *z = memmem(text + at, n - at, "}\r\n", 3), *b = z;

		while (b && b > text + at && isdigit((unsigned char)b[-1]))
			b--;
		sent = !z || b == z || b == text + at || b[-1] != '{';
		lit = sent ? 0 : strtoul(b, NULL, 10);
		z = sent ? text + n : z + 3;
		if (!net_write(m->c, text + at, z - text - at) || (sent && !net_write(m->c, "\r\n", 2)))
			goto out;
		at = z - text;
		for (;;) {
			if (!answer(m))
				goto out;
			if (starts(m->line.s, "* ")) {
				if (!untagged(a, m))
					goto out;
			} else if (*m->line.s == '+' && !sent) {
				if (lit > n - at || !net_write(m->c, text + at, lit))
					goto out;
				at += lit;
				break;
			} else if (*m->line.s == '+') {         /* login data, or an empty line after an OAuth error */
				if (!net_put(m->c, "%s\r\n", m->reply ? m->reply : ""))
					goto out;
				m->reply = NULL;
			} else if (starts(m->line.s, tag)) {
				const char *s = m->line.s + strlen(tag);

				set(&m->said, clean(s));
				if (starts(s, "OK [CAPABILITY "))
					set(&m->caps, sndup(s + 15, strcspn(s + 15, "]")));
				r = starts(s, "OK") ? 0 : -1;
				if (r)
					fail(a, "%.200s", trim(m->said + strcspn(m->said, " ")));
				goto out;
			}
		}
	}
out:
	m->on = NULL;
	return r;
}

static int cmdf(Account *a, void (*on)(Account *, Node *, void *), void *arg, const char *f, ...)
    __attribute__((format(printf, 4, 5)));
static int cmdf(Account *a, void (*on)(Account *, Node *, void *), void *arg, const char *f, ...)
{
	va_list ap;
	char *s;
	int n, r;

	va_start(ap, f);
	n = vasprintf(&s, f, ap);
	va_end(ap);
	if (n < 0)
		abort();
	r = cmd(a, s, n, on, arg);
	OPENSSL_cleanse(s, n);
	free(s);
	return r;
}

/* IMAP's own UTF-7 for folder names */
char *utf7(const char *s, bool encode)
{
	static const char set64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+,";
	const char *end = s + strlen(s);
	Buf b = {0};
	uint32_t c, v = 0, high = 0;
	int bits = 0;
	bool in = false;

	add(&b, "", 0);
	if (!encode) {
		while (*s) {
			const char *at;

			if (!in) {
				if (*s == '&' && s[1] == '-') {
					addc(&b, '&');
					s++;
				} else if (*s == '&') {
					in = true;
					v = bits = high = 0;
				} else {
					addc(&b, *s);
				}
				s++;
				continue;
			}
			if (!(at = strchr(set64, *s))) {
				in = false;
				s += *s == '-';
				continue;
			}
			v = v << 6 | (at - set64);
			if ((bits += 6) >= 16) {
				c = v >> (bits -= 16) & 0xffff;
				if (c >= 0xd800 && c < 0xdc00)
					high = c;
				else if (c >= 0xdc00 && c < 0xe000 && high)
					addu(&b, 0x10000 + ((high & 0x3ff) << 10) + (c & 0x3ff)), high = 0;
				else if (c)
					addu(&b, c);
			}
			s++;
		}
		return b.s;
	}
	while (s < end) {
		s += utf8(s, end, &c);
		if (c >= 0x20 && c < 0x7f) {
			if (in) {
				if (bits)
					addc(&b, set64[v << (6 - bits) & 63]);
				addc(&b, '-');
				in = false;
			}
			addc(&b, c);
			if (c == '&')
				addc(&b, '-');
			continue;
		}
		if (!in) {
			addc(&b, '&');
			in = true;
			v = bits = 0;
		}
		for (int i = c >= 0x10000 ? 2 : 1; i; i--) {
			uint32_t u = c < 0x10000 ? c : i == 2 ? 0xd800 + ((c - 0x10000) >> 10) : 0xdc00 + (c & 0x3ff);

			v = v << 16 | u;
			for (bits += 16; bits >= 6;)
				addc(&b, set64[v >> (bits -= 6) & 63]);
		}
	}
	if (in) {
		if (bits)
			addc(&b, set64[v << (6 - bits) & 63]);
		addc(&b, '-');
	}
	return b.s;
}

/* a string for the server: quoted, or a literal when it holds more than plain text */
static char *quote(const char *s)
{
	Buf b = {0};

	for (const char *p = s; *p; p++)
		if (*p < ' ' || *p > '~')
			return fmt("{%zu}\r\n%s", strlen(s), s);
	addc(&b, '"');
	for (; *s; s++) {
		if (*s == '"' || *s == '\\')
			addc(&b, '\\');
		addc(&b, *s);
	}
	addc(&b, '"');
	return b.s;
}

static char *box(const char *folder)
{
	char *u = utf7(folder, true), *q = quote(u);

	free(u);
	return q;
}

static void iclose(Account *a)
{
	Imap *m = a->state;

	if (!m)
		return;
	if (m->c)
		net_put(m->c, "a0 LOGOUT\r\n");
	net_close(m->c);
	free(m->caps);
	free(m->folder);
	free(m->said);
	bfree(&m->line);
	free(m);
	a->state = NULL;
}

static int login(Account *a)
{
	Imap *m = a->state;
	char *s, *u, *p;
	int r;

	if (!net_secret_ok(m->c, &a->in))
		return -1;
	if (a->oauth || cap(m, "AUTH=PLAIN")) {
		bool now = cap(m, "SASL-IR");

		s = a->oauth ? sasl_xoauth2(a->user, a->pass) : sasl_plain(a->user, a->pass);
		m->reply = now ? NULL : s;
		r = cmdf(a, NULL, NULL, "AUTHENTICATE %s%s%s", a->oauth ? "XOAUTH2" : "PLAIN", now ? " " : "", now ? s : "");
		m->reply = NULL;
		OPENSSL_cleanse(s, strlen(s));
		free(s);
		return r;
	}
	if (cap(m, "LOGINDISABLED"))
		return fail(a, "the server allows no password login"), -1;
	u = quote(a->user);
	p = quote(a->pass ? a->pass : "");
	r = cmdf(a, NULL, NULL, "LOGIN %s %s", u, p);
	OPENSSL_cleanse(p, strlen(p));
	free(u);
	free(p);
	return r;
}

static int iopen(Account *a)
{
	Imap *m = grow(NULL, sizeof *m);
	bool pre;
	int r = -2;

	*m = (Imap){0};
	a->state = m;
	a->changed = false;
	if (!(m->c = net_open(a, &a->in)))
		goto bad;
	if (!answer(m))
		goto bad;
	pre = starts(m->line.s, "* PREAUTH");
	if (!pre && !starts(m->line.s, "* OK")) {
		fail(a, "%s is not an IMAP server or refuses: %.80s", a->in.host, m->line.s);
		goto bad;
	}
	if (a->in.tls == STARTTLS) {
		if (pre) {      /* somebody on the way may say this to keep encryption off */
			fail(a, "the server skipped encryption, hung up");
			goto bad;
		}
		if ((r = cmdf(a, NULL, NULL, "STARTTLS"))) {
			if (r == -1)
				fail(a, "%s offers no encryption, hung up", a->in.host);
			r = -2;
			goto bad;
		}
		r = -2;
		if (!net_tls(m->c, a->in.host))
			goto bad;
	}
	set(&m->caps, NULL);            /* what was said before encryption does not count */
	if ((r = cmdf(a, NULL, NULL, "CAPABILITY")) || (!pre && (r = login(a))))
		goto bad;
	if (cmdf(a, NULL, NULL, "CAPABILITY") == -2) {
		r = -2;
		goto bad;
	}
	return 0;
bad:
	iclose(a);
	return r;
}

int guess_role(const char *path)
{
	static const struct { const char *name; int role; } t[] = {
		{"inbox", R_INBOX}, {"sent", R_SENT}, {"sent items", R_SENT}, {"sent messages", R_SENT}, {"sent mail", R_SENT},
		{"drafts", R_DRAFTS}, {"draft", R_DRAFTS}, {"trash", R_TRASH}, {"deleted items", R_TRASH},
		{"deleted messages", R_TRASH}, {"bin", R_TRASH}, {"archive", R_ARCHIVE}, {"archives", R_ARCHIVE},
		{"all mail", R_ARCHIVE}, {"junk", R_JUNK}, {"spam", R_JUNK}, {"junk e-mail", R_JUNK}, {"junk email", R_JUNK},
	};
	const char *n = path;

	for (const char *p = path; *p; p++)
		if ((*p == '/' || *p == '.') && p[1])
			n = p + 1;
	for (size_t i = 0; i < sizeof t / sizeof *t; i++)
		if (!strcasecmp(n, t[i].name) && (t[i].role != R_INBOX || n == path))
			return t[i].role;
	return R_NONE;
}

static void on_list(Account *a, Node *n, void *arg)
{
	Event *e = arg;
	Node *f, *name;
	char *raw;
	Dir d = { .select = true, .unread = -1 };

	(void)a;
	if (is(n, "LIST") && (f = n->next) && f->next && (name = f->next->next)) {
		raw = text(name);
		d.path = utf7(raw, false);
		free(raw);
		for (f = f->child; f; f = f->next) {
			if (is(f, "\\Noselect") || is(f, "\\NonExistent")) d.select = false;
			else if (is(f, "\\Sent")) d.role = R_SENT;
			else if (is(f, "\\Drafts")) d.role = R_DRAFTS;
			else if (is(f, "\\Trash")) d.role = R_TRASH;
			else if (is(f, "\\Archive") || is(f, "\\All")) d.role = R_ARCHIVE;
			else if (is(f, "\\Junk")) d.role = R_JUNK;
		}
		if (!strcasecmp(d.path, "INBOX")) {
			set(&d.path, sdup("INBOX"));
			d.role = R_INBOX;
		}
		for (int i = 0; i < e->n; i++)
			if (!strcmp(e->dirs[i].path, d.path)) {
				free(d.path);
				return;
			}
		e->dirs = grow(e->dirs, (e->n + 1) * sizeof d);
		e->dirs[e->n++] = d;
	} else if (is(n, "STATUS") && n->next && n->next->next) {
		char *path;

		raw = text(n->next);
		path = utf7(raw, false);
		if (!strcasecmp(path, "INBOX"))
			set(&path, sdup("INBOX"));
		for (int i = 0; i < e->n; i++)
			if (!strcmp(e->dirs[i].path, path))
				for (f = n->next->next->child; f && f->next; f = f->next->next) {
					if (is(f, "UNSEEN"))
						e->dirs[i].unread = num(f->next);
					if (is(f, "MESSAGES"))
						e->dirs[i].total = num(f->next);
				}
		free(raw);
		free(path);
	}
}

static int ifolders(Account *a, Event *e)
{
	Imap *m = a->state;
	bool ext = cap(m, "LIST-EXTENDED"), st = ext && cap(m, "LIST-STATUS");
	int r;

	r = cmdf(a, on_list, e, ext && cap(m, "SPECIAL-USE") ? st ?
	    "LIST \"\" \"*\" RETURN (SPECIAL-USE STATUS (MESSAGES UNSEEN))" : "LIST \"\" \"*\" RETURN (SPECIAL-USE)" :
	    "LIST \"\" \"*\"");
	if (r || st)
		return r;
	for (int i = 0; i < e->n && r != -2; i++) {
		char *q;

		if (!e->dirs[i].select)
			continue;
		q = box(e->dirs[i].path);
		r = cmdf(a, on_list, e, "STATUS %s (MESSAGES UNSEEN)", q);
		free(q);
	}
	return r == -2 ? -2 : 0;
}

/* opens the folder; validity 0 means any */
static int choose(Account *a, const char *folder, uint32_t validity)
{
	Imap *m = a->state;
	char *q;
	int r;

	if (!m->folder || strcmp(m->folder, folder)) {
		q = box(folder);
		set(&m->folder, NULL);
		m->exists = m->validity = 0;
		r = cmdf(a, NULL, NULL, "SELECT %s", q);
		free(q);
		if (r)
			return r;
		m->folder = sdup(folder);
		a->changed = false;
	}
	if (validity && validity != m->validity) {
		a->changed = true;
		return fail(a, "the server renumbered %s, nothing was done. Try again", folder), -1;
	}
	return 0;
}

static unsigned flags(Node *l)
{
	unsigned f = 0;

	for (Node *n = l->child; n; n = n->next)
		f |= is(n, "\\Seen") ? SEEN : is(n, "\\Answered") ? ANSWERED : is(n, "\\Flagged") ? FLAGGED :
		    is(n, "\\Deleted") ? DELETED : is(n, "\\Draft") ? DRAFT : 0;
	return f;
}

static time_t internaldate(Node *n)
{
	char s[32] = "";

	if (n->n > 31)
		return 0;
	memcpy(s, n->s, n->n);          /* 17-Jul-1996 02:44:25 -0700 */
	for (int i = 0; i < 12; i++)
		if (s[i] == '-')
			s[i] = ' ';
	return parse_date(s);
}

static void on_msg(Account *a, Node *n, void *arg)
{
	Event *e = arg;
	Msg *m, *old = NULL;

	(void)a;
	if (!n->next || !is(n->next, "FETCH") || !n->next->next)
		return;
	m = grow(NULL, sizeof *m);
	*m = (Msg){0};
	for (Node *k = n->next->next->child; k && k->next; k = k->next->next) {
		Node *v = k->next;

		if (is(k, "UID")) m->uid = num(v);
		else if (is(k, "FLAGS")) m->flags = flags(v);
		else if (is(k, "RFC822.SIZE")) m->size = num(v);
		else if (is(k, "INTERNALDATE")) m->date = internaldate(v);
		else if (k->n > 5 && !strncasecmp(k->s, "BODY[", 5) && v->kind == 's') msg_headers(m, v->s, v->n);
	}
	for (int i = e->n - 1; i >= 0 && !old; i--)
		if (e->m[i]->uid == m->uid)
			old = e->m[i];
	if (old && m->from) {           /* headers for a line that only had flags */
		Msg t = *old;

		*old = *m;
		*m = t;
	} else if (old) {
		old->flags = m->flags;
	}
	if (!m->uid || old) {
		msg_free(m);
		return;
	}
	e->m = grow(e->m, (e->n + 1) * sizeof *e->m);
	e->m[e->n++] = m;
}

static int byuid(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;

	return x < y ? -1 : x > y;
}

/* the next piece of a sorted list as 1:5,7,9:12, short enough for any server */
static char *uidset(const uint32_t *u, int n, int *at)
{
	Buf b = {0};

	add(&b, "", 0);
	while (*at < n && b.n < 900) {
		int i = *at, j = i;

		while (j + 1 < n && u[j + 1] - u[j] <= 1)
			j++;
		addf(&b, i == j ? "%s%u" : "%s%u:%u", b.n ? "," : "", u[i], u[j]);
		*at = j + 1;
	}
	return b.s;
}

static void on_search(Account *a, Node *n, void *arg)
{
	Job *j = arg;

	(void)a;
	if (!is(n, "SEARCH"))
		return;
	for (n = n->next; n; n = n->next)
		if (num(n)) {
			j->uid = grow(j->uid, (j->n + 1) * sizeof *j->uid);
			j->uid[j->n++] = num(n);
		}
}

static int headers(Account *a, Event *e, uint32_t *u, int n)
{
	int at = 0, r = 0;

	qsort(u, n, sizeof *u, byuid);
	while (at < n && !r) {
		char *s = uidset(u, n, &at);

		r = cmdf(a, on_msg, e, "UID FETCH %s (UID FLAGS INTERNALDATE RFC822.SIZE " HEADERS ")", s);
		free(s);
	}
	return r;
}

static int search(Account *a, Job *j, Event *e)
{
	const char *q = j->arg;
	char *t, field;
	Buf b = {0};
	Job hits = {0};
	bool wide = false;
	int r;

	for (const char *p = q; *p; p++)
		wide |= (unsigned char)*p > 126;
	adds(&b, wide ? "UID SEARCH CHARSET UTF-8" : "UID SEARCH");
	while (next_term(&q, &field, &t)) {
		char *s = quote(t);

		if (field == 'i')
			adds(&b, starts(t, "unread") ? " UNSEEN" : starts(t, "read") ? " SEEN" : starts(t, "flag") ? " FLAGGED" : " ALL");
		else if (field == 'a' || field == 'z') {
			static const char mon[] = "JanFebMarAprMayJunJulAugSepOctNovDec";        /* strftime would translate them */
			time_t day = day_start(t);
			struct tm d;

			localtime_r(&day, &d);
			addf(&b, " %s %d-%.3s-%d", field == 'a' ? "SINCE" : "BEFORE", d.tm_mday, mon + 3 * d.tm_mon, d.tm_year + 1900);
		} else if (field)
			addf(&b, " %s %s", field == 'f' ? "FROM" : field == 't' ? "TO" : field == 's' ? "SUBJECT" : "BODY", s);
		else
			addf(&b, " OR FROM %s OR TO %s SUBJECT %s", s, s, s);
		free(s);
		free(t);
	}
	adds(&b, " NOT DELETED");
	r = cmd(a, b.s, b.n, on_search, &hits);
	bfree(&b);
	if (!r && hits.n) {
		qsort(hits.uid, hits.n, sizeof *hits.uid, byuid);
		if (hits.n > FOUND_MAX)
			post(a, E_NOTE, "%d found, showing the newest %d", hits.n, FOUND_MAX);
		r = hits.n > FOUND_MAX ? headers(a, e, hits.uid + hits.n - FOUND_MAX, FOUND_MAX) : headers(a, e, hits.uid, hits.n);
	}
	free(hits.uid);
	return r;
}

static int isync(Account *a, Job *j, Event *e)
{
	Imap *m = a->state;
	uint32_t *miss = NULL;
	int r, n = 0;

	if ((r = choose(a, j->folder, 0)))
		return r;
	a->changed = false;
	e->validity = m->validity;
	if (j->arg)
		return search(a, j, e);
	if (j->validity != m->validity)
		j->n = 0;               /* what the screen has is from another numbering */
	if (!m->exists)
		return 0;
	if (!j->n) {
		r = cmdf(a, on_msg, e, "FETCH %u:* (UID FLAGS INTERNALDATE RFC822.SIZE " HEADERS ")",
		    m->exists > PAGE ? m->exists - PAGE + 1 : 1);
	} else {
		qsort(j->uid, j->n, sizeof *j->uid, byuid);
		r = cmdf(a, on_msg, e, "UID FETCH %u:* (UID FLAGS)", j->uid[0]);
		for (int i = 0; i < e->n && !r; i++)
			if (!bsearch(&e->m[i]->uid, j->uid, j->n, sizeof *j->uid, byuid)) {
				miss = grow(miss, (n + 1) * sizeof *miss);
				miss[n++] = e->m[i]->uid;
			}
		if (!r && n)
			r = headers(a, e, miss, n);
		free(miss);
		if (!r && j->more && m->exists > (uint32_t)e->n) {
			uint32_t last = m->exists - e->n;

			r = cmdf(a, on_msg, e, "FETCH %u:%u (UID FLAGS INTERNALDATE RFC822.SIZE " HEADERS ")",
			    last > PAGE ? last - PAGE + 1 : 1, last);
		}
	}
	e->total = m->exists;
	e->more = m->exists > (uint32_t)e->n;
	return r;
}

static void on_body(Account *a, Node *n, void *arg)
{
	(void)a;
	if (!n->next || !is(n->next, "FETCH") || !n->next->next)
		return;
	for (Node *k = n->next->next->child; k && k->next; k = k->next->next)
		if (is(k, "BODY[]") && k->next->kind == 's') {
			((Buf *)arg)->n = 0;
			add(arg, k->next->s, k->next->n);
		}
}

static int ifetch(Account *a, Job *j, Buf *out)
{
	int r = choose(a, j->folder, j->validity);

	if (!r && !(r = cmdf(a, on_body, out, "UID FETCH %u (BODY.PEEK[])", *j->uid)) && !out->n)
		r = fail(a, "this message is gone") - 1;
	return r;
}

static int each(Account *a, Job *j, const char *f)
{
	int at = 0, r = 0;

	qsort(j->uid, j->n, sizeof *j->uid, byuid);
	while (at < j->n && !r) {
		const char *mark = strchr(f, '#');
		char *s = uidset(j->uid, j->n, &at), *c = fmt("%.*s%s%s", (int)(mark - f), f, s, mark + 1);

		r = cmd(a, c, strlen(c), NULL, NULL);
		free(s);
		free(c);
	}
	return r;
}

static const char *flagnames(unsigned f, char *b)
{
	sprintf(b, "%s%s%s%s", f & SEEN ? " \\Seen" : "", f & ANSWERED ? " \\Answered" : "",
	    f & FLAGGED ? " \\Flagged" : "", f & DRAFT ? " \\Draft" : "");
	return *b ? b + 1 : b;
}

static int iflag(Account *a, Job *j)
{
	char names[64], c[128];
	int r = choose(a, j->folder, j->validity);

	if (r)
		return r;
	snprintf(c, sizeof c, "UID STORE # %cFLAGS.SILENT (%s)", j->on ? '+' : '-', flagnames(j->flags, names));
	return each(a, j, c);
}

static int imkdir(Account *a, const char *path)
{
	char *q = box(path);
	int r = cmdf(a, NULL, NULL, "CREATE %s", q);

	free(q);
	return r;
}

/* Only the chosen messages are ever expunged: without UIDPLUS a plain EXPUNGE would
 * also take what another program had marked, so they stay marked instead. */
static int destroy(Account *a, Job *j)
{
	Imap *m = a->state;
	int r = each(a, j, "UID STORE # +FLAGS.SILENT (\\Deleted)");

	if (r)
		return r;
	if (cap(m, "UIDPLUS"))
		return each(a, j, "UID EXPUNGE #");
	post(a, E_NOTE, "This server can only mark mail as deleted. It is hidden here");
	return 0;
}

static int imove(Account *a, Job *j)
{
	Imap *m = a->state;
	bool whole = j->type == J_MOVE && cap(m, "MOVE");
	char *q, *c;
	int r = choose(a, j->folder, j->validity);

	if (r || j->type == J_DELETE)
		return r ? r : destroy(a, j);
	q = box(j->arg);
	c = fmt("UID %s # %s", whole ? "MOVE" : "COPY", q);
	r = each(a, j, c);
	if (r == -1 && strstr(m->said, "TRYCREATE") && !(r = imkdir(a, j->arg)))
		r = each(a, j, c);
	free(c);
	free(q);
	if (!r && j->type == J_MOVE && !whole)
		r = destroy(a, j);
	return r;
}

static int iappend(Account *a, const char *folder, const Buf *mail, unsigned f)
{
	Imap *m = a->state;
	char names[64], *q = box(folder);
	int r = -2;

	for (int try = 0; try < 2; try++) {
		Buf b = {0};

		addf(&b, "APPEND %s (%s) {%zu}\r\n", q, flagnames(f, names), mail->n);
		add(&b, mail->s, mail->n);
		r = cmd(a, b.s, b.n, NULL, NULL);
		bfree(&b);
		if (r != -1 || !strstr(m->said, "TRYCREATE") || imkdir(a, folder))
			break;
	}
	free(q);
	return r;
}

static int iwait(Account *a, int fd)
{
	Imap *m = a->state;
	int secs = a->check * 60, r;
	char tag[16];

	if (m->folder && a->changed)
		return 2;
	if (secs > 540)                 /* home routers and Tor drop quiet links */
		secs = 540;
	if (!m->folder || !cap(m, "IDLE")) {
		r = net_wait(m->c, fd, secs > 60 && m->folder ? 60 : secs);
		if (r == 2)
			return !answer(m) || (starts(m->line.s, "* ") && !untagged(a, m)) ? -2 : a->changed ? 2 : 4;
		return r ? r : 3;
	}
	snprintf(tag, sizeof tag, "a%d ", ++m->tag);
	if (!net_put(m->c, "%sIDLE\r\n", tag))
		return -2;
	for (r = 0; !r;) {
		int w = net_wait(m->c, fd, secs);

		if (w != 2) {
			r = w ? 1 : 3;
			break;
		}
		if (!answer(m))
			return -2;
		if (starts(m->line.s, "* ") && !untagged(a, m))
			return -2;
		if (starts(m->line.s, tag))     /* the server ended it */
			return a->changed ? 2 : 4;
		if (a->changed)
			r = 2;
	}
	if (!net_put(m->c, "DONE\r\n"))
		return -2;
	do
		if (!answer(m) || (starts(m->line.s, "* ") && !untagged(a, m)))
			return -2;
	while (!starts(m->line.s, tag));
	return r;
}

const Backend imap_backend = { iopen, iclose, ifolders, isync, ifetch, iflag, imove, iappend, imkdir, iwait };
