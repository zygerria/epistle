/* Maildir folders on this machine, and POP3, which fills them. */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include "epistle.h"

typedef struct { uint32_t uid; char *file; size_t base; } File;         /* file: "cur/name:2,S" */
typedef struct Box { struct Box *next; char *name; File *f; int n; uint32_t last; } Box;
typedef struct { Box *boxes, *open; int watch; } Store;

static char *where(Account *a, const char *folder)
{
	char *p, *c;

	if (strcmp(folder, "INBOX"))
		return fmt("%s/%s", a->dir, folder);
	c = fmt("%s/INBOX", a->dir);            /* mbsync puts it in a folder, others at the top */
	p = !access(c, F_OK) ? sdup(c) : sdup(a->dir);
	free(c);
	return p;
}

static bool make(const char *dir)
{
	static const char *const sub[] = { "cur", "new", "tmp" };
	bool ok = true;

	for (int i = 0; i < 3; i++) {
		char *p = fmt("%s/%s", dir, sub[i]);

		ok &= mkdirs(p);
		free(p);
	}
	return ok;
}

static int bybase(const void *x, const void *y)
{
	const File *a = x, *b = y;
	size_t n = a->base < b->base ? a->base : b->base;
	int c = memcmp(a->file + 4, b->file + 4, n);

	return c ? c : a->base < b->base ? -1 : a->base > b->base;
}

static unsigned flags(const File *f)
{
	unsigned r = 0;
	const char *s = strstr(f->file + 4 + f->base, "2,");

	for (s = s ? s + 2 : ""; *s; s++)
		r |= *s == 'S' ? SEEN : *s == 'R' ? ANSWERED : *s == 'F' ? FLAGGED : *s == 'T' ? DELETED : *s == 'D' ? DRAFT : 0;
	return r;
}

/* reads the folder; a message keeps its number while the program runs */
static Box *scan(Account *a, const char *folder)
{
	Store *st = a->state;
	File *f = NULL;
	Box *b;
	int n = 0;
	char *dir;

	for (b = st->boxes; b && strcmp(b->name, folder); b = b->next)
		;
	if (!b) {
		b = grow(NULL, sizeof *b);
		*b = (Box){ .next = st->boxes, .name = sdup(folder) };
		st->boxes = b;
	}
	dir = where(a, folder);
	for (int i = 0; i < 2; i++) {
		char *p = fmt("%s/%s", dir, i ? "cur" : "new");
		struct dirent *e;
		DIR *d = opendir(p);

		while (d && (e = readdir(d)))
			if (*e->d_name != '.') {
				f = grow(f, (n + 1) * sizeof *f);
				f[n].uid = 0;
				f[n].file = fmt("%s/%s", i ? "cur" : "new", e->d_name);
				f[n++].base = strcspn(e->d_name, ":");
			}
		if (d)
			closedir(d);
		free(p);
	}
	free(dir);
	if (n)
		qsort(f, n, sizeof *f, bybase);
	for (int i = 0; i < n; i++) {
		File *old = b->n ? bsearch(&f[i], b->f, b->n, sizeof *f, bybase) : NULL;

		f[i].uid = old ? old->uid : ++b->last;
	}
	for (int i = 0; i < b->n; i++)
		free(b->f[i].file);
	free(b->f);
	b->f = f;
	b->n = n;
	return b;
}

static File *lookup(Box *b, uint32_t uid)
{
	for (int i = 0; i < b->n; i++)
		if (b->f[i].uid == uid)
			return &b->f[i];
	return NULL;
}

static int mopen(Account *a)
{
	Store *s = grow(NULL, sizeof *s);

	*s = (Store){ .watch = inotify_init1(IN_CLOEXEC | IN_NONBLOCK) };
	a->state = s;
	if (a->pop && !make(a->dir))
		return fail(a, "%s: %s", a->dir, strerror(errno)), -1;
	return 0;
}

static void mclose(Account *a) { (void)a; }      /* nothing that can be lost */

static void folder_list(Account *a, Event *e, const char *rel, int depth)
{
	char *path = fmt("%s/%s", a->dir, rel);
	DIR *d = opendir(path);
	struct dirent *x;

	free(path);
	while (d && (x = readdir(d))) {
		char *r, *p;
		struct stat st;

		if (!strcmp(x->d_name, ".") || !strcmp(x->d_name, "..") || !strcmp(x->d_name, "cur") ||
		    !strcmp(x->d_name, "new") || !strcmp(x->d_name, "tmp"))
			continue;
		r = fmt("%s%s%s", rel, *rel ? "/" : "", x->d_name);
		p = fmt("%s/%s/cur", a->dir, r);
		if (!stat(p, &st) && S_ISDIR(st.st_mode) && strcmp(r, "INBOX")) {
			e->dirs = grow(e->dirs, (e->n + 1) * sizeof *e->dirs);
			e->dirs[e->n++] = (Dir){ .path = sdup(r), .role = guess_role(r + (*r == '.')), .select = true };
		}
		free(p);
		p = fmt("%s/%s", a->dir, r);
		if (depth < 4 && !lstat(p, &st) && S_ISDIR(st.st_mode))
			folder_list(a, e, r, depth + 1);
		free(p);
		free(r);
	}
	if (d)
		closedir(d);
}

static int mfolders(Account *a, Event *e)
{
	e->dirs = grow(NULL, sizeof *e->dirs);
	e->dirs[e->n++] = (Dir){ .path = sdup("INBOX"), .role = R_INBOX, .select = true };
	if (access(a->dir, R_OK | X_OK))
		return fail(a, "%s: %s", a->dir, strerror(errno)), -1;
	folder_list(a, e, "", 0);
	for (int i = 0; i < e->n; i++) {
		Box *b = scan(a, e->dirs[i].path);

		e->dirs[i].total = b->n;
		for (int k = 0; k < b->n; k++)
			e->dirs[i].unread += !(flags(&b->f[k]) & (SEEN | DELETED));
	}
	return 0;
}

static bool matches(const Msg *m, const char *q, const char *path)
{
	char field, *t;
	bool ok = true;

	while (ok && next_term(&q, &field, &t)) {
		char *from = rfc2047(m->from), *to = rfc2047(m->to ? m->to : "");
		size_t f = strlen(from), o = strlen(to), s = strlen(m->subject);

		if (field == 'i')
			ok = starts(t, "unread") ? !(m->flags & SEEN) : starts(t, "read") ? m->flags & SEEN :
			    starts(t, "flag") ? m->flags & FLAGGED : true;
		else if (field == 'a') ok = m->date >= day_start(t);
		else if (field == 'z') ok = m->date < day_start(t);
		else if (field == 'f') ok = find(from, f, t);
		else if (field == 't') ok = find(to, o, t);
		else if (field == 's') ok = find(m->subject, s, t);
		else if (field == 'b') {
			Buf raw = {0}, text = {0};
			Part *p;

			ok = readfile(path, &raw);
			if (ok) {
				p = mime_parse(raw.s, raw.n);
				for (Part *k = p; k; k = k->child ? k->child : k->next)
					if (starts(k->type, "text/"))
						mime_text(k, &text);
				ok = text.n && find(text.s, text.n, t);
				mime_free(p);
			}
			bfree(&raw);
			bfree(&text);
		} else ok = find(from, f, t) || find(to, o, t) || find(m->subject, s, t);
		free(from);
		free(to);
		free(t);
	}
	return ok;
}

static bool known(const Job *j, uint32_t uid)
{
	for (int i = 0; i < j->n; i++)
		if (j->uid[i] == uid)
			return true;
	return false;
}

static int msync_(Account *a, Job *j, Event *e)
{
	Store *st = a->state;
	Box *b = scan(a, j->folder);
	char *dir = where(a, j->folder);

	if (st->open != b) {
		int old = st->watch;

		st->watch = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
		close(old);
		for (int i = 0; i < 2; i++) {
			char *p = fmt("%s/%s", dir, i ? "cur" : "new");

			inotify_add_watch(st->watch, p, IN_CREATE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE);
			free(p);
		}
		st->open = b;
	}
	e->validity = 1;
	e->m = grow(NULL, (b->n + 1) * sizeof *e->m);
	for (int i = 0; i < b->n; i++) {
		Msg *m = grow(NULL, sizeof *m);
		char *path = fmt("%s/%s", dir, b->f[i].file);

		*m = (Msg){ .uid = b->f[i].uid, .flags = flags(&b->f[i]) };
		if (j->arg || !known(j, m->uid)) {
			char h[65536];
			int fd = open(path, O_RDONLY | O_CLOEXEC);
			struct stat s = {0};
			ssize_t n = fd < 0 ? 0 : read(fd, h, sizeof h);
			char *end, *date;

			if (fd >= 0) {
				fstat(fd, &s);
				close(fd);
			}
			if (n < 0)
				n = 0;
			if ((end = memmem(h, n, "\n\n", 2)) || (end = memmem(h, n, "\n\r\n", 3)))
				n = end + 1 - h;
			msg_headers(m, h, n);
			date = hdr_get(h, n, "Date");
			m->date = date ? parse_date(date) : 0;
			if (!m->date || m->date > time(NULL) + 86400)
				m->date = s.st_mtime;
			m->size = s.st_size;
			free(date);
		}
		if (j->arg && ((m->flags & DELETED) || !matches(m, j->arg, path)))
			msg_free(m);
		else
			e->m[e->n++] = m;
		free(path);
	}
	e->total = b->n;
	free(dir);
	return 0;
}

static char *path_of(Account *a, const char *folder, const File *f)
{
	char *dir = where(a, folder), *p = fmt("%s/%s", dir, f->file);

	free(dir);
	return p;
}

static int mfetch(Account *a, Job *j, Buf *out)
{
	File *f = lookup(scan(a, j->folder), *j->uid);
	char *p = f ? path_of(a, j->folder, f) : NULL;
	bool ok = p && readfile(p, out);

	free(p);
	return ok ? 0 : fail(a, "this message is gone") - 1;
}

/* cur/name:2,FLAGS */
static char *named(const File *f, unsigned fl)
{
	return fmt("cur/%.*s:2,%s%s%s%s%s", (int)f->base, f->file + 4, fl & DRAFT ? "D" : "", fl & FLAGGED ? "F" : "",
	    fl & ANSWERED ? "R" : "", fl & SEEN ? "S" : "", fl & DELETED ? "T" : "");
}

static int mflag(Account *a, Job *j)
{
	char *dir = where(a, j->folder);
	Box *b = scan(a, j->folder);
	int r = 0;

	for (int i = 0; i < j->n; i++) {
		File *f = lookup(b, j->uid[i]);
		char *p, *n, *q;

		if (!f)
			continue;
		p = path_of(a, j->folder, f);
		n = named(f, j->on ? flags(f) | j->flags : flags(f) & ~j->flags);
		q = fmt("%s/%s", dir, n);
		if (strcmp(p, q) && rename(p, q))
			r = fail(a, "%s: %s", j->folder, strerror(errno)) - 1;
		else
			set(&f->file, sdup(n));
		free(p);
		free(n);
		free(q);
	}
	free(dir);
	return r;
}

static char *unique(void)
{
	char *r = randhex(8), *s = fmt("%lld.%s.epistle", (long long)time(NULL), r);

	free(r);
	return s;
}

static int put(Account *a, const char *folder, const Buf *mail, unsigned fl, bool fresh)
{
	char *dir = where(a, folder), *u = unique(), *tmp = fmt("%s/tmp/%s", dir, u), *to, *d;
	File f = { .file = fmt("tmp/%s", u), .base = strlen(u) };
	int r = 0, fd;

	to = fresh ? sdup("") : named(&f, fl);
	set(&to, fresh ? fmt("%s/new/%s", dir, u) : fmt("%s/%s", dir, to));
	d = fmt("%s/%s", dir, fresh ? "new" : "cur");
	if (!make(dir) || !writefile(tmp, mail->s, mail->n, true) || rename(tmp, to))
		r = fail(a, "%s: %s", folder, strerror(errno)) - 1;
	else if ((fd = open(d, O_RDONLY | O_CLOEXEC)) >= 0) {
		fsync(fd);      /* the name must be on disk too before POP3 may delete */
		close(fd);
	}
	free(f.file);
	free(dir);
	free(u);
	free(tmp);
	free(to);
	free(d);
	return r;
}

static int mappend(Account *a, const char *folder, const Buf *mail, unsigned fl) { return put(a, folder, mail, fl, false); }

static int mmkdir(Account *a, const char *path)
{
	char *d = where(a, path);
	int r = 0;

	if (strstr(path, "..") || *path == '/' || !make(d))
		r = fail(a, "cannot make %s", path) - 1;
	free(d);
	return r;
}

static int mmove(Account *a, Job *j)
{
	Box *b = scan(a, j->folder);
	int r = 0;

	if (j->type != J_DELETE && mmkdir(a, j->arg))
		return -1;
	for (int i = 0; i < j->n && !r; i++) {
		File *f = lookup(b, j->uid[i]);
		char *p;

		if (!f)
			continue;
		p = path_of(a, j->folder, f);
		if (j->type == J_DELETE) {
			r = unlink(p);
		} else {
			char *dir = where(a, j->arg), *u = unique(), *q = fmt("%s/cur/%s:2,%s", dir, u,
			    strstr(f->file, ":2,") ? strstr(f->file, ":2,") + 3 : "");

			r = j->type == J_COPY ? link(p, q) : rename(p, q);
			free(dir);
			free(u);
			free(q);
		}
		if (r)
			r = fail(a, "%s: %s", j->folder, strerror(errno)) - 1;
		free(p);
	}
	return r;
}

static int mwait(Account *a, int fd)
{
	Store *s = a->state;
	struct pollfd w[2] = { { fd, POLLIN, 0 }, { s->watch, POLLIN, 0 } };
	char junk[4096];
	int n;

	while ((n = poll(w, 2, a->check * 60000)) < 0 && errno == EINTR)
		;
	if (n <= 0)
		return 3;
	if (w[0].revents)
		return 1;
	while (read(s->watch, junk, sizeof junk) > 0)
		;
	return 2;
}

const Backend maildir_backend = { mopen, mclose, mfolders, msync_, mfetch, mflag, mmove, mappend, mmkdir, mwait };

/* ---- POP3 ---- */

static bool ok(Conn *c, Buf *l)
{
	if (!net_line(c, l))
		return false;
	return starts(l->s, "+OK") || fail(c->a, "%s: %.200s", c->a->in.host, l->s);
}

static bool have(const List *l, const char *s)
{
	for (int i = 0; i < l->n; i++)
		if (!strcmp(l->v[i], s))
			return true;
	return false;
}

/* connected and logged in, or NULL; then l is what the server said last */
static Conn *pop_open(Account *a, Buf *l)
{
	Conn *c = net_open(a, &a->in);

	if (c && ok(c, l) && (a->in.tls != STARTTLS || (net_put(c, "STLS\r\n") && ok(c, l) && net_tls(c, a->in.host))) &&
	    net_secret_ok(c, &a->in) && net_put(c, "USER %s\r\n", a->user) && ok(c, l) &&
	    net_put(c, "PASS %s\r\n", a->pass ? a->pass : "") && ok(c, l))
		return c;
	net_close(c);
	return NULL;
}

int pop_try(Account *a)
{
	Buf l = {0};
	Conn *c = pop_open(a, &l);
	int r = c ? 0 : l.n && starts(l.s, "-ERR") ? -1 : -2;

	if (c)
		net_put(c, "QUIT\r\n");
	net_close(c);
	bfree(&l);
	return r;
}

int pop_fetch(Account *a)
{
	char *seenfile = fmt("%s/.epistle-uidl", a->dir), *p, *save;
	List ids = {0}, nums = {0}, seen = {0};
	Buf l = {0}, file = {0}, mail = {0};
	int got = 0, r = -1, fd = -1;
	Conn *c = NULL;

	if (readfile(seenfile, &file))
		for (p = strtok_r(file.s, "\n", &save); p; p = strtok_r(NULL, "\n", &save))
			push(&seen, sdup(p));
	if ((fd = open(seenfile, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600)) < 0) {
		fail(a, "%s: %s", seenfile, strerror(errno));
		goto out;
	}
	if (!(c = pop_open(a, &l)))
		goto out;
	if (!net_put(c, "UIDL\r\n") || !ok(c, &l))
		goto out;
	while (net_line(c, &l) && strcmp(l.s, ".")) {
		size_t n = strspn(l.s, "0123456789");

		if (!n || l.s[n] != ' ' || !l.s[n + 1]) {
			fail(a, "%s sent a bad message list", a->in.host);
			goto out;
		}
		push(&nums, sndup(l.s, n));
		push(&ids, sdup(trim(l.s + n)));
	}
	if (strcmp(l.s, "."))
		goto out;
	for (int i = 0; i < ids.n; i++) {
		if (!have(&seen, ids.v[i])) {
			char *line;

			if (ids.n > 5)
				post(a, E_STATE, "fetching %d of %d", i + 1, ids.n);
			if (!net_put(c, "RETR %s\r\n", nums.v[i]) || !ok(c, &l))
				goto out;
			mail.n = 0;
			for (;;) {
				if (!net_line(c, &l))
					goto out;
				if (!strcmp(l.s, "."))
					break;
				add(&mail, l.s + (*l.s == '.'), l.n - (*l.s == '.'));
				addc(&mail, '\n');
				if (mail.n > MAX_MAIL) {
					fail(a, "a message is larger than %u MB", MAX_MAIL >> 20);
					goto out;
				}
			}
			if (put(a, "INBOX", &mail, 0, true))
				goto out;
			line = fmt("%s\n", ids.v[i]);
			if (write(fd, line, strlen(line)) != (ssize_t)strlen(line) || fsync(fd)) {
				free(line);
				fail(a, "%s: %s", seenfile, strerror(errno));
				goto out;
			}
			free(line);
			got++;
		}
		/* only reached when the mail and its number are safely on disk */
		if (a->popdelete && (!net_put(c, "DELE %s\r\n", nums.v[i]) || !ok(c, &l)))
			goto out;
	}
	r = net_put(c, "QUIT\r\n") && ok(c, &l) ? 0 : -1;
out:
	net_close(c);
	if (fd >= 0)
		close(fd);
	free(seenfile);
	lfree(&ids);
	lfree(&nums);
	lfree(&seen);
	bfree(&l);
	bfree(&file);
	bfree(&mail);
	return r < 0 && !got ? r : got;
}
