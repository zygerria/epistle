#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/rand.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wchar.h>

#include "epistle.h"

void *grow(void *p, size_t n)
{
	if (!(p = realloc(p, n ? n : 1))) {
		fputs("epistle: out of memory\n", stderr);
		abort();
	}
	return p;
}

char *sndup(const char *s, size_t n)
{
	char *p = grow(NULL, n + 1);

	memcpy(p, s, n);
	p[n] = 0;
	return p;
}

char *sdup(const char *s) { return sndup(s ? s : "", s ? strlen(s) : 0); }

void set(char **p, char *val)
{
	free(*p);
	*p = val;
}

void add(Buf *b, const void *p, size_t n)
{
	if (b->n + n + 1 > b->cap) {
		b->cap = (b->n + n + 1) * 2;
		b->s = grow(b->s, b->cap);
	}
	if (n)
		memcpy(b->s + b->n, p, n);
	b->n += n;
	b->s[b->n] = 0;
}

void adds(Buf *b, const char *s) { add(b, s, strlen(s)); }
void addc(Buf *b, char c) { add(b, &c, 1); }

static char *vfmt(const char *f, va_list ap)
{
	char *s = NULL;

	if (vasprintf(&s, f, ap) < 0)
		abort();
	return s;
}

char *fmt(const char *f, ...)
{
	va_list ap;
	char *s;

	va_start(ap, f);
	s = vfmt(f, ap);
	va_end(ap);
	return s;
}

void addf(Buf *b, const char *f, ...)
{
	va_list ap;
	char *s;

	va_start(ap, f);
	s = vfmt(f, ap);
	va_end(ap);
	adds(b, s);
	free(s);
}

void bfree(Buf *b)
{
	free(b->s);
	*b = (Buf){0};
}

void push(List *l, char *s)
{
	l->v = grow(l->v, (l->n + 2) * sizeof *l->v);
	l->v[l->n++] = s;
	l->v[l->n] = NULL;
}

void lfree(List *l)
{
	for (int i = 0; i < l->n; i++)
		free(l->v[i]);
	free(l->v);
	*l = (List){0};
}

char *trim(char *s)
{
	char *e;

	while (isspace((unsigned char)*s))
		s++;
	for (e = s + strlen(s); e > s && isspace((unsigned char)e[-1]);)
		*--e = 0;
	return s;
}

bool starts(const char *s, const char *prefix) { return !strncasecmp(s, prefix, strlen(prefix)); }

bool ends(const char *s, const char *suffix)
{
	size_t a = strlen(s), b = strlen(suffix);

	return a >= b && !strcasecmp(s + a - b, suffix);
}

const char *find(const char *s, size_t n, const char *needle)
{
	size_t k = strlen(needle);

	for (; n >= k; s++, n--)
		if (!strncasecmp(s, needle, k))
			return s;
	return NULL;
}

int utf8(const char *s, const char *end, uint32_t *c)
{
	unsigned char a = *s;
	int n = a < 0x80 ? 1 : a >= 0xc2 && a < 0xe0 ? 2 : (a & 0xf0) == 0xe0 ? 3 : a >= 0xf0 && a < 0xf5 ? 4 : 0;
	uint32_t v = n == 1 ? a : n == 2 ? a & 31 : n == 3 ? a & 15 : a & 7;

	*c = 0xfffd;
	if (!n || end - s < n)
		return 1;
	for (int i = 1; i < n; i++) {
		if ((s[i] & 0xc0) != 0x80)
			return 1;
		v = v << 6 | (s[i] & 63);
	}
	if ((n == 3 && v < 0x800) || (n == 4 && (v < 0x10000 || v > 0x10ffff)) || (v >= 0xd800 && v < 0xe000))
		return 1;
	*c = v;
	return n;
}

void addu(Buf *b, uint32_t c)
{
	if (c > 0x10ffff || (c >= 0xd800 && c < 0xe000))
		c = 0xfffd;
	if (c < 0x80) {
		addc(b, c);
	} else if (c < 0x800) {
		addc(b, 0xc0 | c >> 6);
		addc(b, 0x80 | (c & 63));
	} else {
		if (c < 0x10000) {
			addc(b, 0xe0 | c >> 12);
		} else {
			addc(b, 0xf0 | c >> 18);
			addc(b, 0x80 | (c >> 12 & 63));
		}
		addc(b, 0x80 | (c >> 6 & 63));
		addc(b, 0x80 | (c & 63));
	}
}

bool printable(uint32_t c)
{
	if (c < 0x20 || (c >= 0x7f && c < 0xa0))
		return false;
	/* direction overrides and invisible characters, used to fake names and to track */
	if (c == 0xad || c == 0x34f || c == 0x61c || (c >= 0x200b && c <= 0x200f) || (c >= 0x2028 && c <= 0x202e) ||
	    (c >= 0x2060 && c <= 0x206f) || c == 0xfeff || (c >= 0xfff9 && c <= 0xfffb) || (c >= 0xe0000 && c <= 0xe0fff))
		return false;
	return wcwidth(c) >= 0;
}

char *clean(const char *s)
{
	Buf b = {0};
	const char *end = s + strlen(s);
	uint32_t c;

	add(&b, "", 0);
	while (s < end) {
		s += utf8(s, end, &c);
		if (c == '\t' || c == '\n' || c == '\r')
			c = ' ';
		if (printable(c) && !(c == ' ' && b.n && b.s[b.n - 1] == ' '))
			addu(&b, c);
	}
	return b.s;
}

static const char b64set[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void b64(Buf *out, const void *p, size_t n, int wrap)
{
	const unsigned char *s = p;
	int col = 0;

	add(out, "", 0);
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = s[i] << 16 | (i + 1 < n ? s[i + 1] << 8 : 0) | (i + 2 < n ? s[i + 2] : 0);
		char q[4] = { b64set[v >> 18], b64set[v >> 12 & 63], i + 1 < n ? b64set[v >> 6 & 63] : '=',
			i + 2 < n ? b64set[v & 63] : '=' };

		add(out, q, 4);
		if (wrap && (col += 4) >= wrap && i + 3 < n) {
			adds(out, "\r\n");
			col = 0;
		}
	}
}

void unb64(Buf *out, const char *p, size_t n)
{
	uint32_t v = 0;
	int bits = 0;

	add(out, "", 0);
	for (size_t i = 0; i < n; i++) {
		const char *at = p[i] ? strchr(b64set, p[i]) : NULL;

		if (p[i] == '=')
			v = bits = 0;           /* two encoded pieces glued together stay readable */
		if (!at)
			continue;
		v = v << 6 | (at - b64set);
		if ((bits += 6) >= 8)
			addc(out, v >> (bits -= 8) & 255);
	}
}

char *randhex(int bytes)
{
	unsigned char raw[32];
	Buf b = {0};

	if (bytes > 32 || RAND_bytes(raw, bytes) != 1)
		abort();
	for (int i = 0; i < bytes; i++)
		addf(&b, "%02x", raw[i]);
	return b.s;
}

bool readfile(const char *path, Buf *out)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	struct stat st;
	char tmp[65536];
	ssize_t n;

	if (fd < 0)
		return false;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
		close(fd);
		errno = EINVAL;
		return false;
	}
	add(out, "", 0);
	while ((n = read(fd, tmp, sizeof tmp)) > 0 && out->n < MAX_MAIL)
		add(out, tmp, n);
	close(fd);
	return n == 0;
}

bool writefile(const char *path, const void *p, size_t n, bool sync)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	const char *s = p;
	bool ok = fd >= 0;

	while (ok && n) {
		ssize_t k = write(fd, s, n);

		if (k < 0 && errno == EINTR)
			continue;
		if ((ok = k > 0)) {
			s += k;
			n -= k;
		}
	}
	if (ok && sync && fsync(fd))
		ok = false;
	if (fd >= 0) {
		if (close(fd))
			ok = false;
		if (!ok)
			unlink(path);
	}
	return ok;
}

bool mkdirs(const char *path)
{
	char *p = sdup(path);
	struct stat st;

	for (char *s = p + 1; *s; s++)
		if (*s == '/') {
			*s = 0;
			mkdir(p, 0700);
			*s = '/';
		}
	mkdir(p, 0700);
	free(p);
	return !stat(path, &st) && S_ISDIR(st.st_mode);
}

static char tmpdir[256];

char *tmppath(const char *suffix)
{
	char *r, *p;

	if (!*tmpdir) {
		const char *base = getenv("XDG_RUNTIME_DIR");

		if (!base || access(base, W_OK))
			base = access("/dev/shm", W_OK) ? "/tmp" : "/dev/shm";
		snprintf(tmpdir, sizeof tmpdir, "%s/epistle.XXXXXX", base);
		if (!mkdtemp(tmpdir)) {
			fprintf(stderr, "epistle: cannot make a private folder in %s\n", base);
			abort();
		}
	}
	r = randhex(6);
	p = fmt("%s/%s%s", tmpdir, r, suffix);
	free(r);
	return p;
}

void tmpclean(void)
{
	struct dirent *e;
	DIR *d;

	if (!*tmpdir || !(d = opendir(tmpdir)))
		return;
	while ((e = readdir(d)))
		if (*e->d_name != '.')
			unlinkat(dirfd(d), e->d_name, 0);
	closedir(d);
	rmdir(tmpdir);
	*tmpdir = 0;
}

/* Runs a program without a shell. in feeds stdin; out, err and status collect
 * what it writes. status_fd is the number the child sees for the status pipe.
 * tty: leave stdin and stderr on the terminal. Returns the exit code, -1 when it did not run. */
int run(char *const argv[], const Buf *in, Buf *out, Buf *err, int status_fd, Buf *status, bool tty)
{
	int pin[2] = {-1, -1}, po[4][2] = {{-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}}, st, live = 0;
	Buf *dst[3] = { out, err, status };
	int num[3] = { 1, 2, status_fd };
	size_t done = 0;
	pid_t pid;

	if (in && pipe2(pin, O_CLOEXEC))
		return -1;
	for (int i = 0; i < 4; i++)     /* the last one reports a failed exec */
		if ((i == 3 || dst[i]) && pipe2(po[i], O_CLOEXEC))
			return -1;
	if (!(pid = fork())) {
		int null = open("/dev/null", O_RDWR);
		int fds[3];

		signal(SIGPIPE, SIG_DFL);
		signal(SIGINT, SIG_DFL);
		if (in)
			dup2(pin[0], 0);
		else if (!tty)
			dup2(null, 0);
		/* move the pipes out of the way before numbering them */
		for (int i = 0; i < 3; i++)
			fds[i] = dst[i] ? fcntl(po[i][1], F_DUPFD_CLOEXEC, 20) : tty || i == 2 ? -1 : null;
		for (int i = 0; i < 3; i++)
			if (fds[i] >= 0)
				dup2(fds[i], num[i]);
		/* gpg always reports to status_fd: never into something we happened to inherit there */
		if (status_fd > 2 && !status)
			dup2(null, status_fd);
		close_range(status_fd > 2 ? status_fd + 1 : 3, ~0U, CLOSE_RANGE_CLOEXEC);
		if (!in && !tty)
			setsid();
		execvp(argv[0], argv);
		if (write(po[3][1], "x", 1) < 0)
			_exit(126);
		_exit(127);
	}
	if (in)
		close(pin[0]);
	for (int i = 0; i < 4; i++)
		if (po[i][1] >= 0)
			close(po[i][1]);
	if (pid < 0) {
		if (in)
			close(pin[1]);
		for (int i = 0; i < 4; i++)
			if (po[i][0] >= 0)
				close(po[i][0]);
		return -1;
	}
	if (in) {
		fcntl(pin[1], F_SETFL, O_NONBLOCK);
		if (!in->n) {
			close(pin[1]);
			pin[1] = -1;
		}
	}
	for (int i = 0; i < 3; i++)
		live += po[i][0] >= 0;
	while (live || pin[1] >= 0) {
		struct pollfd w[4];
		char tmp[65536];

		for (int i = 0; i < 3; i++)
			w[i] = (struct pollfd){ po[i][0], POLLIN, 0 };
		w[3] = (struct pollfd){ pin[1], POLLOUT, 0 };
		if (poll(w, 4, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		for (int i = 0; i < 3; i++)
			if (w[i].fd >= 0 && w[i].revents) {
				ssize_t n = read(po[i][0], tmp, sizeof tmp);

				if (n > 0 && dst[i]->n < 2ul * MAX_MAIL) {
					add(dst[i], tmp, n);
				} else if (n <= 0) {
					close(po[i][0]);
					po[i][0] = -1;
					live--;
				}
			}
		if (w[3].fd >= 0 && w[3].revents) {
			ssize_t n = write(pin[1], in->s + done, in->n - done);

			if (n > 0)
				done += n;
			if (done == in->n || (n < 0 && errno != EAGAIN && errno != EINTR)) {
				close(pin[1]);
				pin[1] = -1;
			}
		}
	}
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR)
		;
	char x;
	bool bad = read(po[3][0], &x, 1) == 1;

	close(po[3][0]);
	return bad || !WIFEXITED(st) ? -1 : WEXITSTATUS(st);
}

const char *nextline(const char *s)
{
	s += strcspn(s, "\n");
	return *s ? s + 1 : s;
}

void spawn(const char *cmd, const char *arg)
{
	pid_t pid = fork();

	if (!pid) {
		int null = open("/dev/null", O_RDWR);
		char *sh = fmt("%s \"$1\"", cmd);

		setsid();
		signal(SIGPIPE, SIG_DFL);
		for (int i = 0; i < 3; i++)
			dup2(null, i);
		close_range(3, ~0U, CLOSE_RANGE_CLOEXEC);
		if (!fork())
			execlp("sh", "sh", "-c", sh, "sh", arg, (char *)NULL);
		_exit(0);
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
}
