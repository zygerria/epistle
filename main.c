#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>

#include "epistle.h"

static void usage(void)
{
	puts("epistle                     read and write mail\n"
	    "epistle add                 log in to another account\n"
	    "epistle password            enter passwords anew, try them and save them\n"
	    "epistle check               try every account: connect, log in, list folders\n"
	    "epistle [-a FILE] ADDRESS   write a mail (mailto: links work too)\n"
	    "epistle -c FILE ...         use another configuration file");
}

static int byte(int wait)
{
	struct pollfd p = { 0, POLLIN, 0 };
	unsigned char c;

	return poll(&p, 1, wait) > 0 && read(0, &c, 1) == 1 ? c : -1;
}

static bool screen;             /* questions are asked on it, not in the lines of the terminal */

static void tell(const char *f, ...) __attribute__((format(printf, 1, 2)));
static void tell(const char *f, ...)
{
	va_list ap;
	char s[1000];

	va_start(ap, f);
	vsnprintf(s, sizeof s, f, ap);
	va_end(ap);
	if (screen)
		ui_tell(s);
	else
		puts(s);
}

/* a password typed or pasted: its length is shown, Tab shows the rest for a moment. NULL without a terminal */
static char *secret(const char *what, const char *hint)
{
	struct termios old, t;
	struct winsize w;
	char line[1024];
	size_t n = 0;
	int c, cols;

	if (screen)
		return ui_secret(what, hint);
	if (tcgetattr(0, &old))
		return NULL;
	char *full = fmt(*hint ? "%s (%s): " : "%s: ", what, hint);
	const char *question = full;

	cols = !ioctl(1, TIOCGWINSZ, &w) && w.ws_col ? w.ws_col : 80;
	t = old;
	t.c_lflag &= ~(ECHO | ICANON | ISIG | IEXTEN);
	tcsetattr(0, TCSAFLUSH, &t);
	if ((int)strlen(question) + 30 > cols) {
		puts(question);
		question = "> ";
	}
	for (;;) {
		int chars = 0;

		for (size_t i = 0; i < n; i++)
			chars += (line[i] & 0xc0) != 0x80;
		printf("\r\033[K%s", question);
		if (chars)
			printf("%d character%s%s", chars, chars > 1 ? "s" : "", line[n - 1] == ' ' ? ", SPACE at the end" : *line == ' ' ? ", SPACE in front" : "");
		fflush(stdout);
		c = byte(-1);
		if (c == '\r' || c == '\n' || c == -1 || c == 3 || (c == 4 && !n))
			break;
		if (c == 27) {          /* arrow keys, and the marks some terminals put around a paste */
			if (byte(50) == '[')
				while ((c = byte(50)) >= 0 && (c < '@' || c > '~'))
					;
		} else if (c == '\t' && n) {
			line[n] = 0;
			printf("\n%s\n(any key hides it)", line);
			fflush(stdout);
			byte(-1);
			printf("\r\033[%dA\033[J", 1 + (int)(chars * 2 > cols ? (chars + cols - 1) / cols : 1));
		} else if (c == 127 || c == 8) {
			while (n && (line[--n] & 0xc0) == 0x80)
				;
		} else if (c == 21 || c == 23) {
			n = 0;
		} else if (c >= ' ' && n < sizeof line - 1) {
			line[n++] = c;
		}
	}
	line[n] = 0;
	tcsetattr(0, TCSADRAIN, &old);
	puts("");
	free(full);
	char *r = c == -1 || c == 4 || c == 3 ? NULL : sdup(line);
	OPENSSL_cleanse(line, sizeof line);
	if (c == 3)
		exit(130);
	return r;
}

static void forget(char *s)
{
	if (s)
		OPENSSL_cleanse(s, strlen(s));
	free(s);
}

static void choose_passphrase(const char *file)
{
	tell("%sepistle can save this encrypted, so that you type one passphrase at the start instead.\n"
	    "It cannot be recovered when you forget it. Type no to be asked for the password every time.", screen ? "" : "\n");
	for (;;) {
		char *one = secret("New passphrase", "8 characters or more"), *two;
		bool same;

		if (!one)
			return;
		if (!*one) {            /* the line end of a paste is not an answer */
			free(one);
			continue;
		}
		if (!strcmp(one, "no")) {       /* an empty file remembers it */
			free(one);
			if (writefile(file, "", 0, false))
				tell("Not saved. epistle password asks again.");
			return;
		}
		if (strlen(one) < 8) {
			tell("Too short.");
			forget(one);
			continue;
		}
		two = secret("Once more", "");
		same = two && !strcmp(one, two);
		forget(two);
		if (same) {
			if (vault_new(file, one))
				tell("Saved in %s", file);
			else
				tell("%s: %s", file, strerror(errno));
		}
		forget(one);
		if (same || !two)
			return;
		tell("These two differ.");
	}
}

/* mailto:a@b?subject=x&body=y : takes only what cannot surprise, never files */
static Draft *mailto(const char *s)
{
	const char *q = strchr(s, '?');
	Buf dec = {0};
	Draft *d;

	if (!starts(s, "mailto:"))
		return draft_new(accounts[0], s);
	for (const char *p = s + 7; *p; p++) {
		unsigned c;

		if (*p == '%' && sscanf(p + 1, "%2x", &c) == 1 && p[1] && p[2] && c) {
			addc(&dec, c);
			p += 2;
		} else if (p == q) {
			addc(&dec, 1);
		} else {
			addc(&dec, q && p > q && *p == '&' ? 1 : *p);
		}
	}
	add(&dec, "", 0);
	d = draft_new(accounts[0], "");
	for (char *p = dec.s, *n; p; p = n) {
		if ((n = strchr(p, 1)))
			*n++ = 0;
		if (p == dec.s) set(&d->to, clean(p));
		else if (starts(p, "subject=")) set(&d->subject, clean(p + 8));
		else if (starts(p, "cc=")) set(&d->cc, clean(p + 3));
		else if (starts(p, "body=")) set(&d->body, fmt("%s%s", p + 5, d->body));
	}
	bfree(&dec);
	return d;
}

/* fills in the passwords of all accounts without a password-cmd. again: ask for them even when they are saved */
static bool typed, unlocked, locked;

static bool own_password(const Account *a) { return !a->passcmd && (a->in.host || a->out.host); }

static void ask_password(Account *a)
{
	char *q = fmt("Password for %s", a->title), *p = secret(q, a->pass ? "Tab shows it, Enter: as before" : "Tab shows it, Enter: later");

	free(q);
	if (p && *p) {
		forget(a->pass);
		a->pass = p;
		typed = true;
	} else {
		free(p);
	}
}

static void save_passwords(const char *file)
{
	if (typed && unlocked && !vault_save())
		tell("%s: %s", file, strerror(errno));
	else if (typed && !unlocked && !locked)
		choose_passphrase(file);
}

static void passwords(const char *file, bool again)
{
	struct stat st;
	bool exists = !stat(file, &st);
	char *s;
	int need = 0;

	for (int i = 0; i < naccounts; i++)
		need += own_password(accounts[i]);
	if (exists && !st.st_size && again)
		exists = unlink(file) != 0;
	for (int t = 0; need && exists && st.st_size && !unlocked && t < 3; t++) {
		int r;

		s = secret("Passphrase for the saved passwords", "Enter: go on without them");
		if (!s || !*s) {
			free(s);
			break;
		}
		r = vault_open(file, s);
		forget(s);
		unlocked = r > 0;
		if (!unlocked)
			tell("%s", r ? "The file of saved passwords is damaged. Remove it to start over." : "That is not it.");
	}
	locked = exists && !unlocked;
	for (int i = 0; i < naccounts; i++)
		if (own_password(accounts[i]) && (again || !accounts[i]->pass))
			ask_password(accounts[i]);
}

static int check(void)
{
	int bad = 0;

	for (int i = 0; i < naccounts; i++) {
		static const char *const r[] = { "directly", "over Tor", "over i2p", "over the proxy" };
		Account *a = accounts[i];
		Event e = {0};
		bool ok;

		a->be = a->dir ? &maildir_backend : &imap_backend;
		printf("%s %s: ", a->title, r[a->route]);
		fflush(stdout);
		if (a->pop) {
			Conn *c = net_open(a, &a->in);  /* a check must not fetch mail */
			Buf l = {0};

			ok = c && net_line(c, &l) && (starts(l.s, "+OK") || fail(a, "%s", l.s));
			net_close(c);
			bfree(&l);
			puts(ok ? "the POP3 server answers" : a->err);
		} else {
			int r = a->be->open(a);

			for (int t = 0; r == -1 && own_password(a) && isatty(0) && t < 2; t++) {
				char *was = a->pass;

				printf("%s\n", a->err);
				a->pass = NULL;
				ask_password(a);
				if (!a->pass) {
					a->pass = was;
					break;
				}
				forget(was);
				a->be->close(a);
				r = a->be->open(a);
			}
			ok = !r && !a->be->folders(a, &e);
			if (ok)
				printf("fine, %d folders\n", e.n);
			else
				puts(a->err);
			if (r == -1 && own_password(a) && a->pass) {    /* never save one that is wrong */
				forget(a->pass);
				a->pass = NULL;
			}
			a->be->close(a);
		}
		bad += !ok;
	}
	return bad != 0;
}

int main(int argc, char **argv)
{
	char *conf = home("~/.config/epistle/config"), err[600];
	List files = {0};
	const char *to = NULL;
	bool test = false, again = false, add = false, have, tty = isatty(0) && isatty(1);

	/* no memory dump may hold passwords or decrypted mail */
	setrlimit(RLIMIT_CORE, &(struct rlimit){ 0, 0 });
	prctl(PR_SET_DUMPABLE, 0);
	umask(077);
	setlocale(LC_ALL, "");
	if (wcwidth(0x2514) < 1)
		setlocale(LC_CTYPE, "C.UTF-8");
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-c") && i + 1 < argc) set(&conf, sdup(argv[++i]));
		else if (!strcmp(argv[i], "-a") && i + 1 < argc) push(&files, sdup(argv[++i]));
		else if (!strcmp(argv[i], "add")) add = true;
		else if (!strcmp(argv[i], "check")) test = true;
		else if (!strcmp(argv[i], "password")) again = test = true;
		else if (*argv[i] == '-' || to) return usage(), 2;
		else to = argv[i];
	}
	have = !access(conf, F_OK);
	if (!config_load(conf, err, sizeof err) && (have || test || !tty)) {
		fprintf(stderr, "%s\n", err);
		return 1;
	}
	if (!naccounts && (test || !tty)) {
		fprintf(stderr, "%s has no account yet\n", conf);
		return 1;
	}
	if (add && !tty) {
		fputs("epistle add needs a terminal\n", stderr);
		return 1;
	}
	if (ttyname(0))
		setenv("GPG_TTY", ttyname(0), 1);       /* where the PGP password window goes */
	for (int i = 0; i < files.n; i++)
		if (access(files.v[i], R_OK)) {
			perror(files.v[i]);
			return 1;
		}
	if ((add || !naccounts) && !test) {
		if (!ui_open() || !ui_login(conf))
			return 1;
		screen = true;
		typed = own_password(accounts[naccounts - 1]) && accounts[naccounts - 1]->pass;
	}
	if (screen)
		tty_leave();            /* a password-cmd may ask something itself */
	for (int i = 0; i < naccounts; i++) {
		Account *a = accounts[i];

		if (a->passcmd && !a->pass && !get_password(a, true) && !screen)
			fprintf(stderr, "%s: %s\n", a->title, a->err);
	}
	if (screen)
		tty_back();
	char *file = fmt("%s.passwords", conf);

	if (!test && tty && !screen && !(screen = ui_open()))
		return 1;
	passwords(file, again);
	if (test) {
		int r = check();

		for (int i = 0; i < naccounts; i++)
			if (own_password(accounts[i]) && accounts[i]->pass)
				return save_passwords(file), r;
		return r;
	}
	save_passwords(file);
	free(file);
	if (pipe2(event_fd, O_NONBLOCK | O_CLOEXEC))
		return 1;
	Draft *d = to || files.n ? mailto(to ? to : "") : NULL;
	for (int i = 0; i < files.n; i++)
		push(&d->att, sdup(files.v[i]));
	atexit(tmpclean);
	for (int i = 0; i < naccounts; i++)
		worker_start(accounts[i]);
	return ui(d);
}
