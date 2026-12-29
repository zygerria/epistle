/* One thread per account does everything that can be slow. Jobs go in, events come out. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "epistle.h"

int event_fd[2];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static Event *first, **last = &first;

void post_event(Event *e)
{
	e->next = NULL;
	pthread_mutex_lock(&lock);
	*last = e;
	last = &e->next;
	pthread_mutex_unlock(&lock);
	if (write(event_fd[1], "x", 1) < 0) {}  /* full means the screen is already awake */
}

void post(Account *a, int type, const char *f, ...)
{
	Event *e = grow(NULL, sizeof *e);
	va_list ap;
	char *s;

	va_start(ap, f);
	if (vasprintf(&s, f, ap) < 0)
		abort();
	va_end(ap);
	*e = (Event){ .type = type, .a = a, .text = clean(s) };
	free(s);
	post_event(e);
}

Event *event_next(void)
{
	Event *e;

	pthread_mutex_lock(&lock);
	if ((e = first) && !(first = e->next))
		last = &first;
	pthread_mutex_unlock(&lock);
	return e;
}

void event_free(Event *e)
{
	free(e->folder);
	free(e->text);
	free(e->query);
	for (int i = 0; e->dirs && i < e->n; i++)
		free(e->dirs[i].path);
	for (int i = 0; e->m && i < e->n; i++)
		msg_free(e->m[i]);
	free(e->dirs);
	free(e->m);
	bfree(&e->body);
	free(e);
}

void job(Account *a, Job j)
{
	Job *n = grow(NULL, sizeof *n);

	*n = j;
	n->next = NULL;
	pthread_mutex_lock(&a->lock);
	*a->tail = n;
	a->tail = &n->next;
	a->waiting++;
	pthread_mutex_unlock(&a->lock);
	if (write(a->wake[1], "x", 1) < 0) {}
}

static void job_free(Account *a, Job *j)
{
	free(j->folder);
	free(j->arg);
	free(j->uid);
	mail_free(j->mail);
	free(j);
	pthread_mutex_lock(&a->lock);
	a->waiting--;
	pthread_mutex_unlock(&a->lock);
}

/* takes the first job; offline only what works without the mailbox */
static Job *take(Account *a, bool offline)
{
	Job **p, *j;

	pthread_mutex_lock(&a->lock);
	for (p = &a->jobs; (j = *p); p = &j->next)
		if (!offline || j->type == J_SEND || j->type == J_RETRY || j->type == J_QUIT)
			break;
	if (j) {
		*p = j->next;
		if (a->tail == &j->next)
			a->tail = p;
	}
	pthread_mutex_unlock(&a->lock);
	return j;
}

static void drain(int fd)
{
	char junk[64];

	while (read(fd, junk, sizeof junk) == sizeof junk)
		;
}

bool get_password(Account *a, bool tty)
{
	char *argv[] = { "sh", "-c", a->passcmd, NULL };
	Buf out = {0};
	int r;

	if (!a->passcmd)
		return a->pass != NULL;
	r = run(argv, NULL, &out, NULL, 0, NULL, tty);
	if (!r && out.n) {
		out.s[strcspn(out.s, "\r\n")] = 0;
		if (a->pass)
			OPENSSL_cleanse(a->pass, strlen(a->pass));
		set(&a->pass, sdup(out.s));
	}
	if (out.s)
		OPENSSL_cleanse(out.s, out.cap);
	bfree(&out);
	return (!r && a->pass && *a->pass) || fail(a, "password-cmd gave no password (exit code %d)", r);
}


static int send_folders(Account *a)
{
	Event *e = grow(NULL, sizeof *e);
	int r;

	*e = (Event){ .type = E_FOLDERS, .a = a };
	if ((r = a->be->folders(a, e))) {
		event_free(e);
		return r;
	}
	for (int k = 1; k < R_ROLES; k++) {     /* settings beat what the server says */
		if (!a->special[k])
			continue;
		for (int i = 0; i < e->n; i++)
			e->dirs[i].role = !strcmp(e->dirs[i].path, a->special[k]) ? k : e->dirs[i].role == k ? R_NONE : e->dirs[i].role;
	}
	post_event(e);
	return 0;
}

static void pop(Account *a)
{
	int n;

	post(a, E_STATE, "checking");
	n = pop_fetch(a);
	if (n < 0)
		post(a, E_STATE, "offline: %s", a->err);
	else
		post(a, E_STATE, "%s", "");
	if (n > 0) {
		send_folders(a);
		post(a, E_CHANGED, "%s", "");
	}
}

/* j->arg names the folder for the copy, NULL for none */
static void deliver(Account *a, Job *j, bool offline)
{
	int r;

	if (a->oauth && !get_password(a, false))
		r = -1;
	else
		r = smtp_send(a, j->mail);
	Event *e = grow(NULL, sizeof *e);
	*e = (Event){ .type = r ? E_UNSENT : E_SENT, .a = a, .draft = j->draft };
	if (r == -2)
		e->text = fmt("%s after the whole mail was handed over. It may have arrived: ask before sending again", a->err);
	else
		e->text = r ? clean(a->err) : sdup("");
	post_event(e);
	if (!r && j->arg) {
		r = offline ? -2 : a->be->append(a, j->arg, &j->mail->b, SEEN);
		if (r)
			post(a, E_ERROR, "Sent, but no copy was kept in %s: %s", j->arg, offline ? "the mailbox is offline" : a->err);
	}
}

static int perform(Account *a, Job *j)
{
	static const char *const what[] = { [J_FLAG] = "Not marked", [J_MOVE] = "Not moved", [J_COPY] = "Not copied",
		[J_DELETE] = "Not deleted", [J_MKDIR] = "No folder made" };
	Event *e;
	int r = 0;

	switch (j->type) {
	case J_FOLDERS:
		return send_folders(a);
	case J_SYNC:
	case J_FETCH:
		e = grow(NULL, sizeof *e);
		*e = (Event){ .type = j->type == J_SYNC ? E_LIST : E_BODY, .a = a, .folder = sdup(j->folder), .gen = j->gen,
			.query = j->arg ? sdup(j->arg) : NULL, .uid = j->n ? *j->uid : 0, .validity = j->validity };
		r = j->type == J_SYNC ? a->be->sync(a, j, e) : a->be->fetch(a, j, &e->body);
		if (r == -2) {
			event_free(e);
			return r;
		}
		if (r)          /* the event still goes out, so that the screen stops waiting */
			e->text = clean(a->err);
		post_event(e);
		return 0;
	case J_FLAG:
		r = a->be->flag(a, j);
		break;
	case J_MOVE:
	case J_COPY:
	case J_DELETE:
		if (!(r = a->be->move(a, j)) && j->type != J_COPY)
			a->changed = true;      /* the list is read again, whatever the server says */
		break;
	case J_MKDIR:
		if (!(r = a->be->mkdir(a, j->folder)))
			r = send_folders(a);
		break;
	case J_SAVE:
		e = grow(NULL, sizeof *e);
		r = a->be->append(a, j->folder, &j->mail->b, SEEN | DRAFT);
		*e = (Event){ .type = r ? E_UNSAVED : E_SAVED, .a = a, .draft = j->draft, .text = clean(r ? a->err : "") };
		post_event(e);
		return r == -2 ? -3 : 0;
	case J_SEND:
		deliver(a, j, false);
		return 0;
	case J_RETRY:
		if ((r = send_folders(a)))
			return r;
		a->changed = true;
		if (a->pop)
			pop(a);
		return 0;
	}
	if (r) {
		post(a, E_ERROR, "%s: %s", what[j->type], a->err);
		a->changed = true;              /* put back what the screen had already done */
	}
	return r;
}

static void *work(void *arg)
{
	Account *a = arg;
	bool open = false, refused = false;
	int wait = 5;
	Job *j = NULL;

	for (;;) {
		int r;

		if (!open) {
			struct pollfd w = { a->wake[0], POLLIN, 0 };

			if (!refused) {
				post(a, E_STATE, "connecting");
				r = a->oauth && !get_password(a, false) ? -1 : a->be->open(a);
				if (!r && !(r = send_folders(a))) {
					open = true;
					wait = 5;
					a->changed = true;
					post(a, E_STATE, "%s", "");
					if (a->pop)
						pop(a);
					continue;
				}
				if (r == -1) {
					refused = true;         /* never hammer a server with a bad password */
					post(a, E_STATE, "refused");
					post(a, E_LOGIN, "%s", a->err);
				} else {
					post(a, E_STATE, "offline: %s", a->err);
				}
			}
			while ((r = poll(&w, 1, refused ? -1 : wait * 1000)) < 0 && errno == EINTR)
				;
			if (r > 0)
				drain(a->wake[0]);
			else
				wait = wait < 120 ? wait * 2 : 120;
			for (Job *k; (k = take(a, true));) {
				if (k->type == J_QUIT)
					return NULL;
				if (k->type == J_SEND)
					deliver(a, k, true);
				else
					refused = false, wait = 5;
				job_free(a, k);
			}
			continue;
		}
		if (!j)
			j = take(a, false);
		if (j) {
			if (j->type == J_QUIT) {
				a->be->close(a);
				job_free(a, j);
				return NULL;
			}
			r = perform(a, j);
			if (r <= -2) {
				a->be->close(a);
				open = false;
				/* reading again is harmless, moving again may not be */
				if (r == -2 && (j->type == J_SYNC || j->type == J_FETCH || j->type == J_FOLDERS) && j->tries++ < 3)
					continue;
				if (j->type == J_SYNC || j->type == J_FETCH) {
					Event *e = grow(NULL, sizeof *e);

					*e = (Event){ .type = j->type == J_SYNC ? E_LIST : E_BODY, .a = a, .folder = sdup(j->folder),
						.gen = j->gen, .query = j->arg ? sdup(j->arg) : NULL, .text = clean(a->err) };
					post_event(e);
				}
			}
			job_free(a, j);
			j = NULL;
			continue;
		}
		if (a->changed) {
			a->changed = false;
			post(a, E_CHANGED, "%s", "");
		}
		r = a->be->wait(a, a->wake[0]);
		if (r == 1) {
			drain(a->wake[0]);
		} else if (r == 2) {
			a->changed = false;
			post(a, E_CHANGED, "%s", "");
			r = send_folders(a);
		} else if (r == 3) {
			if (!(r = send_folders(a)) && a->pop)
				pop(a);
		}
		if (r == -2) {
			post(a, E_STATE, "offline: %s", a->err);
			a->be->close(a);
			open = false;
		}
	}
}

void worker_start(Account *a)
{
	a->be = a->dir ? &maildir_backend : &imap_backend;
	a->tail = &a->jobs;
	pthread_mutex_init(&a->lock, NULL);
	if (pipe2(a->wake, O_NONBLOCK | O_CLOEXEC) || pthread_create(&a->thread, NULL, work, a))
		abort();
}

time_t day_start(const char *s)
{
	static const char *const f[] = { "%Y-%m-%d", "%Y-%m", "%Y" };

	for (int i = 0; i < 3; i++) {
		struct tm t = { .tm_mday = 1, .tm_isdst = -1 };
		const char *end = strptime(s, f[i], &t);

		if (end && !*end) {
			time_t d = mktime(&t);

			return d > 0 ? d : 0;
		}
	}
	return 0;
}

/* from:ann s:"two words" is:unread rest */
bool next_term(const char **q, char *field, char **text)
{
	static const struct { const char *name; char f; } k[] = {
		{"from:", 'f'}, {"to:", 't'}, {"subject:", 's'}, {"body:", 'b'}, {"is:", 'i'},
		{"since:", 'a'}, {"before:", 'z'},
		{"f:", 'f'}, {"t:", 't'}, {"s:", 's'}, {"b:", 'b'},
	};
	const char *p = *q;
	size_t n;

	*field = 0;
	do {
		p += strspn(p, " \t");
		if (!*p)
			return false;
		for (size_t i = 0; i < sizeof k / sizeof *k; i++)
			if (starts(p, k[i].name)) {
				*field = k[i].f;
				p += strlen(k[i].name);
				break;
			}
		if (*p == '"') {
			n = strcspn(++p, "\"");
			*text = sndup(p, n);
			p += n + (p[n] == '"');
		} else {
			n = strcspn(p, " \t");
			*text = sndup(p, n);
			p += n;
		}
	} while (!n && (free(*text), true));
	*q = p;
	return true;
}
