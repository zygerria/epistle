/* What must hold, checked on known input and then on thousands of broken variants of it. */
#include <assert.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "epistle.h"

#define EQ(a, b) do { char *x_ = (a); const char *y_ = (b); if (!x_ || strcmp(x_, y_)) { \
	fprintf(stderr, "%s:%d: got \"%s\", want \"%s\"\n", __FILE__, __LINE__, x_ ? x_ : "(null)", y_); exit(1); } free(x_); } while (0)
#define OK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static char *one(const char *list, int want, bool name)
{
	char *n, *e, *r = NULL;

	for (int i = 0; next_addr(&list, &n, &e); i++) {
		if (i == want)
			r = sdup(name ? n : e);
		free(n);
		free(e);
	}
	return r;
}

static char *html(const char *s, List *l, int *remote)
{
	Buf b = {0};

	html_text(s, strlen(s), &b, l, remote);
	return b.s;
}

static const char *sample[] = {
	"From: =?utf-8?Q?J=C3=B6rg?= <j@x.org>\r\nTo: a@b.c, \"Doe, J\" <d@e.f>\r\nSubject: =?utf-8?B?w6Q=?= =?utf-8?B?w7Y=?=\r\n"
	"Date: Thu, 1 Jan 2026 10:00:00 +0200\r\nMessage-ID: <1@x>\r\nReferences: <0@x> <2@x>\r\nMIME-Version: 1.0\r\n"
	"Content-Type: multipart/mixed; boundary=\"b\"\r\n\r\npre\r\n--b\r\nContent-Type: multipart/alternative; boundary=c\r\n\r\n"
	"--c\r\nContent-Type: text/plain; charset=iso-8859-1; format=flowed\r\nContent-Transfer-Encoding: quoted-printable\r\n\r\n"
	"gr=FC=DFe =\r\nhttps://a.example/x?utm_source=1&b=2 \r\n> q\r\n--c\r\nContent-Type: text/html\r\n\r\n"
	"<div style='display:none'>hid</div><p>Hi <a href=\"http://evil.example/\">www.bank.example</a><img src=http://t.example/p.gif></p>\r\n--c--\r\n"
	"--b\r\nContent-Type: application/pdf; name*0*=utf-8''f%C3%B6; name*1=o.pdf\r\nContent-Transfer-Encoding: base64\r\n"
	"Content-Disposition: attachment\r\n\r\nSGVsbG8=\r\n--b\r\nContent-Type: message/rfc822\r\n\r\nSubject: inner\r\n\r\nbody\r\n--b--\r\nepi\r\n",
	"Content-Type: multipart/signed; protocol=\"application/pgp-signature\"; boundary=s\n\n--s\nContent-Type: text/plain\n\nx\n--s\n"
	"Content-Type: application/pgp-signature\n\n-----BEGIN PGP SIGNATURE-----\n--s--\n",
	"Subject: x\n\n<html><table><tr><td>a<td>b</table><ul><li>1<ul><li>2</ul></ul><blockquote>q&nbsp;&#x202e;&amp;&bogus;</blockquote><pre> x\n  y</pre>",
};

static void headers_and_text(void)
{
	Part *p = mime_parse(sample[0], strlen(sample[0]));
	View *v;
	Buf t = {0};

	EQ(hdr_text(p->hdr, p->hdrlen, "from"), "Jörg <j@x.org>");
	EQ(hdr_text(p->hdr, p->hdrlen, "Subject"), "äö");
	EQ(hdr_text(p->hdr, p->hdrlen, "X-None"), "");
	OK(!strcmp(p->child->type, "multipart/alternative"));
	mime_text(p->child->child, &t);
	OK(!strcmp(t.s, "grüße https://a.example/x?utm_source=1&b=2 \n> q\n"));
	t.n = 0;
	OK(!strcmp(p->child->next->name, "föo.pdf") && p->child->next->attachment);
	mime_decode(p->child->next, &t);
	OK(!strcmp(t.s, "Hello"));
	OK(!strcmp(p->child->next->next->child->hdr + 9, "inner\r\n\r\nbody\r\n--b--\r\nepi\r\n") && !p->child->next->next->next);
	mime_free(p);
	bfree(&t);
	v = view_make(sample[0], strlen(sample[0]), false);
	OK(strstr(v->text.s, "grüße") && !strstr(v->text.s, "Hi") && v->both && v->natt == 2 && !v->remote);
	view_free(v);
	v = view_make(sample[0], strlen(sample[0]), true);
	OK(strstr(v->text.s, "Hi www.bank.example[1!]") && !strstr(v->text.s, "hid") && v->remote == 1);
	OK(!strcmp(v->links.v[0], "http://evil.example/\nwww.bank.example"));
	view_free(v);

	EQ(rfc2047("=?utf-8?Q?=C3?= =?utf-8?Q?=A9?= x"), "é x");
	EQ(rfc2047("a =?x?= b"), "a =?x?= b");
	EQ(one("Ann <a@b>, \"B, C\" <c@d>; e@f (Eve)", 1, true), "B, C");
	EQ(one("Ann <a@b>, \"B, C\" <c@d>; e@f (Eve)", 2, false), "e@f");
	EQ(one("friends: a@b, c@d;", 0, false), "a@b");
	EQ(one("\"a@bank.example\" <evil@x.org>", 0, false), "evil@x.org");
	EQ(clean("a\x1b[31m\r\nb\xe2\x80\xae" "c\xff"), "a[31m b" "c\xef\xbf\xbd");
	OK(parse_date("Thu, 1 Jan 2026 10:00:00 +0200") == 1767254400);
	OK(parse_date("1 Jan 26 08:00 GMT") == 1767254400);
	OK(parse_date("rubbish") == 0);
	EQ(addr_text("Ann B", "a@b"), "Ann B <a@b>");
	EQ(addr_text("", "a@b"), "a@b");
	EQ(one(addrs("\"B, \\\"C\\\" <x@y>\" <c@d>, e@f"), 0, true), "B, \"C\" <x@y>");  /* reads back as one person */
	EQ(one(addrs("\"B, \\\"C\\\" <x@y>\" <c@d>, e@f"), 1, false), "e@f");
	OK(day_start("2026-03-05") - day_start("2026-03") == 4 * 86400 && day_start("2026") == day_start("2026-01-01"));
	OK(!day_start("soon") && !day_start("") && !day_start("26") && !day_start("2026-13") && !day_start("2026-03-05x"));
	OK(addr_ok("a.b+c@x-y.org") && !addr_ok("a@b>\r\nDATA") && !addr_ok("a b@c") && !addr_ok("@x") && !addr_ok("a@") && !addr_ok("a@b@c"));
}

static void folders_and_search(void)
{
	const char *q = "from:ann s:\"two words\" is:unread \"\" rest";
	char f, *t;

	EQ(utf7("Entwürfe & Müll/日本😀", true), "Entw&APw-rfe &- M&APw-ll/&ZeVnLNg93gA-");
	EQ(utf7("Entw&APw-rfe &- M&APw-ll/&ZeVnLNg93gA-", false), "Entwürfe & Müll/日本😀");
	OK(next_term(&q, &f, &t) && f == 'f'); EQ(t, "ann");
	OK(next_term(&q, &f, &t) && f == 's'); EQ(t, "two words");
	OK(next_term(&q, &f, &t) && f == 'i'); EQ(t, "unread");
	OK(next_term(&q, &f, &t)); EQ(t, "rest");
	OK(!next_term(&q, &f, &t));
	OK(guess_role("INBOX.Sent") == R_SENT && guess_role("[Gmail]/Spam") == R_JUNK && guess_role("Lists/inbox") == R_NONE);
}

static void html_cases(void)
{
	List l = {0};
	int r = 0;

	EQ(html("<p>a  b</p><p>c</p>", &l, &r), "a b\n\nc\n");
	EQ(html("x<script>if (a<b) evil()</script>y<style>p{}</style>", &l, &r), "xy\n");
	EQ(html("a<!-- <b> -->b&lt;i&gt;&eacute;", &l, &r), "ab<i>é\n");
	EQ(html("<blockquote>q<br>r</blockquote>z", &l, &r), "> q\n> r\nz\n");
	EQ(html("<ol><li>a<li>b</ol>", &l, &r), "1. a\n2. b\n");
	EQ(html("<a href='javascript:x'>j</a> <a href='https://sub.x.org/p'>x.org</a>", &l, &r), "j x.org[1]\n");
	OK(l.n == 1 && !r);
	lfree(&l);
}

/* R4 and R6: what goes out */
static void outgoing(void)
{
	Account a = { .title = "t", .address = "me@x.org", .name = "Mé", .route = DIRECT };
	Draft *d = draft_new(&a, "Ann <ann@a.org>");
	char host[256], *err = NULL;
	View *v;
	Mail *m;

	draft_read(d, "To: Ann <ann@a.org>\nBcc: secret@b.org\nSubject: Grüße\r\nX: y\n\nHallo ä\nFrom here\n.dot \nend");
	m = draft_mail(d, false, &err);
	OK(m && !err && m->to.n == 2 && !strcmp(m->to.v[1], "secret@b.org") && !strcmp(m->from, "me@x.org"));
	OK(!strstr(m->b.s, "secret@") && !strstr(m->b.s, "Bcc"));
	OK(strstr(m->b.s, " +0000\r\n") && !strstr(m->b.s, "User-Agent") && !strstr(m->b.s, "X-Mailer") && !strcasestr(m->b.s, "epistle"));
	gethostname(host, sizeof host);
	OK(!strstr(m->b.s, host));
	OK(strstr(m->b.s, "\r\n=46rom here\r\n=2Edot=20\r\n"));
	for (const char *p = m->b.s; *p; p++)
		OK((unsigned char)*p < 127 && (*p != '\n' || p[-1] == '\r'));
	v = view_make(m->b.s, m->b.n, false);
	OK(!strcmp(v->text.s, "Hallo ä\nFrom here\n.dot \nend\n") && !strcmp(v->subject, "Grüße"));
	view_free(v);
	mail_free(m);
	/* the draft copy keeps Bcc */
	m = draft_mail(d, true, &err);
	OK(m && strstr(m->b.s, "Bcc: secret@b.org\r\n"));
	mail_free(m);
	/* a line break in a field must not become a header or a command */
	set(&d->subject, sdup("x\r\nBcc: all@b.org"));
	set(&d->irt, sdup("<a@b>\r\nX-Evil: 1"));
	m = draft_mail(d, false, &err);
	OK(m && !strstr(m->b.s, "\nBcc") && !strstr(m->b.s, "\nX-Evil"));
	mail_free(m);
	set(&d->to, sdup("<a@b.org>, <x@y> RCPT\r\nTO:<z@z>"));
	OK((m = draft_mail(d, false, &err)) == NULL || !strstr(m->to.v[m->to.n - 1], "\r"));
	mail_free(m);
	set(&err, NULL);
	set(&d->to, sdup("nobody"));
	set(&d->bcc, sdup(""));
	OK(!draft_mail(d, false, &err) && err);
	free(err);
	draft_free(d);
}

static void images(void)
{
	static const char jpg[] = "\xff\xd8\xff\xe0\0\x04JF\xff\xe1\0\x22""Exif\0\0II\x2a\0\x08\0\0\0\x01\0\x12\x01\x03\0\x01\0\0\0\x06\0\0\0\0\0\0\0"
	    "\xff\xfe\0\x08SECRET\xff\xdb\0\x03q\xff\xda\0\x02scan\xff\xd9";
	static const char png[] = "\x89PNG\r\n\x1a\n\0\0\0\x01IHDRxCRC1\0\0\0\x06tEXtSECRETCRC2\0\0\0\0IENDCRC3";
	Buf b = {0};

	add(&b, jpg, sizeof jpg - 1);
	OK(strip_image(&b) && !memmem(b.s, b.n, "SECRET", 6) && !memmem(b.s, b.n, "II\x2a", 3));
	OK(!memcmp(b.s, "\xff\xd8\xff\xe1\0\x22", 6) && b.s[2 + 29] == 6 && !memcmp(b.s + b.n - 6, "scan\xff\xd9", 6));
	OK(memmem(b.s, b.n, "\xff\xdb\0\x03q", 5));
	bfree(&b);
	add(&b, png, sizeof png - 1);
	OK(strip_image(&b) && b.n == 8 + 13 + 12 && !memmem(b.s, b.n, "SECRET", 6));
	bfree(&b);
}

/* R1 and R2: what a configuration may not say */
static void settings(void)
{
	static const struct { const char *in, *extra; int route; } t[] = {
		{ "imaps://mail.example", "", DIRECT },
		{ "imaps://mail.example", "route = tor", TOR },
		{ "imap+plain://abc.onion", "", TOR },
		{ "imap+plain://abc.onion", "route = direct", -1 },
		{ "imap+plain://abc.onion", "route = i2p", -1 },
		{ "pop3+plain://pop.postman.i2p", "out = smtp+plain://smtp.postman.i2p", I2P },
		{ "pop3+plain://pop.postman.i2p", "out = smtps://smtp.example", -1 },
		{ "pop3+plain://pop.postman.i2p", "route = tor", -1 },
		{ "imap+plain://mail.example", "", -1 },
		{ "imap+plain://mail.example", "route = tor", -1 },
		{ "imap+plain://127.0.0.1.evil.example", "", -1 },
		{ "imap://127.0.0.1:1143", "", DIRECT },
		{ "imaps://mail.example", "password = x", -1 },
		{ "smtps://mail.example", "", -1 },
		{ "imaps://mail example", "", -1 },
	};

	for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
		char err[600], *s = fmt("[a]\naddress = a@b.c\nin = %s\n%s\n", t[i].in, t[i].extra), p[] = "/tmp/epXXXXXX";
		int fd = mkstemp(p);
		bool ok;

		OK(write(fd, s, strlen(s)) > 0);
		close(fd);
		naccounts = 0;
		ok = config_load(p, err, sizeof err);
		unlink(p);
		if (ok != (t[i].route >= 0) || (ok && accounts[0]->route != t[i].route)) {
			fprintf(stderr, "settings %zu: %s %s: %s\n", i, t[i].in, t[i].extra, ok ? "accepted" : err);
			exit(1);
		}
		free(s);
	}
}

/* saved passwords: only the right passphrase, an unchanged file, and the same servers give one back */
static void vault(void)
{
	static const char conf[] = "[a]\naddress = a@b.c\nuser = ann\nin = imaps://%s\n[b]\naddress = b@b.c\nin = imaps://two.example\npassword-cmd = echo x\n";
	char d[] = "/tmp/epvXXXXXX", err[600];
	Buf f = {0};

	OK(mkdtemp(d));
	char *file = fmt("%s/v", d), *c = fmt("%s/c", d);

	for (int i = 0; i < 2; i++) {
		char *s = fmt(conf, i ? "evil.example" : "one.example");

		unlink(c);
		OK(writefile(c, s, strlen(s), false));
		free(s);
		naccounts = 0;
		OK(config_load(c, err, sizeof err) && naccounts == 2);
		if (!i) {
			OK(!vault_save());
			accounts[0]->pass = sdup("p\xc3\xa4ss\tw=rd ");
			accounts[1]->pass = sdup("from-command");
			OK(vault_new(file, "long enough") && readfile(file, &f));
			OK(!memmem(f.s, f.n, "ss\tw", 4) && !memmem(f.s, f.n, "ann", 3) && !memmem(f.s, f.n, "one.ex", 6));
			set(&accounts[0]->pass, NULL);
			set(&accounts[1]->pass, NULL);
			OK(vault_open(file, "long enougH") == 0 && !accounts[0]->pass);
			OK(vault_open(file, "long enough") == 1 && !strcmp(accounts[0]->pass, "p\xc3\xa4ss\tw=rd ") && !accounts[1]->pass);
			/* the same content never looks the same twice */
			Buf g = {0};
			OK(vault_save() && readfile(file, &g) && g.n == f.n && memcmp(g.s + 24, f.s + 24, f.n - 24));
			bfree(&g);
			set(&accounts[0]->pass, NULL);
			for (size_t k = 0; k < f.n; k += k < 40 ? 9 : 17) {
				char *bad = fmt("%s/bad", d);

				f.s[k] ^= 1;
				OK(writefile(bad, f.s, f.n, false) && vault_open(bad, "long enough") < 1 && !accounts[0]->pass);
				f.s[k] ^= 1;
				unlink(bad);
				free(bad);
			}
		} else {
			OK(vault_open(file, "long enough") == 1 && !accounts[0]->pass);
		}
	}
	bfree(&f);
	unlink(file);
	unlink(c);
	OK(!rmdir(d));
	free(file);
	free(c);
}

static uint32_t seed = 1;
static uint32_t rnd(uint32_t n) { seed = seed * 1103515245 + 12345; return (seed >> 8) % n; }

/* R6: no input may crash it, and none may put a control character on the screen */
static void fuzz(int rounds)
{
	static const char *const bits[] = { "--b", "\r\n", "\n\n", "=?utf-8?B?", "?=", "&#x1b;", "\x1b[2J", "\xe2\x80\xae", "\"", ";", "=", "<a href=", ">",
		"boundary=", "charset=\"utf-7\"", "charset=ISO-2022-CN-EXT", "<", "\1", "(", "%", "''", "\xff", "Content-Type: multipart/mixed; boundary=b\n" };

	for (int r = 0; r < rounds; r++) {
		const char *s = sample[r % 200 == 0 ? 1 : r % 3 == 2 ? 2 : 0];  /* 1 starts gpg, which is slow */
		Buf b = {0};
		View *v;

		add(&b, s, strlen(s));
		for (int k = rnd(12); k >= 0 && b.n; k--) {
			size_t at = rnd(b.n), n = rnd(60) + 1;

			if (n > b.n - at)
				n = b.n - at;
			switch (rnd(4)) {
			case 0: b.s[at] = rnd(256); break;
			case 1: memmove(b.s + at, b.s + at + n, b.n - at - n + 1); b.n -= n; break;
			default: {
				const char *x = bits[rnd(sizeof bits / sizeof *bits)];
				Buf c = {0};

				add(&c, b.s, at);
				adds(&c, x);
				add(&c, b.s + at, b.n - at);
				bfree(&b);
				b = c;
			}
			}
		}
		char *exact = memcpy(malloc(b.n ? b.n : 1), b.s, b.n);  /* no NUL behind it: overruns show */

		v = view_make(exact, b.n, r & 1);
		for (const char *p = v->text.s; *p; p++)
			OK((unsigned char)*p >= ' ' || *p == '\n' || (*p <= 3 && (p == v->text.s || p[-1] == '\n')));
		OK(!strstr(v->text.s, "\xe2\x80\xae"));
		for (const char *p = v->subject; *p; p++)
			OK((unsigned char)*p >= ' ');
		view_free(v);
		Msg m = {0};
		msg_headers(&m, exact, b.n);
		msg_free(memcpy(malloc(sizeof m), &m, sizeof m));
		strip_image(&b);
		free(exact);
		bfree(&b);
	}
}

int main(int argc, char **argv)
{
	if (!setlocale(LC_ALL, "C.UTF-8"))
		return 77;
	char ring[] = "/tmp/epgXXXXXX";
	setenv("GNUPGHOME", mkdtemp(ring), 1);          /* never the real keyring */
	headers_and_text();
	folders_and_search();
	html_cases();
	outgoing();
	images();
	settings();
	vault();
	fuzz(argc > 1 ? atoi(argv[1]) : 20000);
	tmpclean();
	char *rm = fmt("rm -r %s", ring);
	OK(!system(rm));
	free(rm);
	puts("unit: all fine");
	return 0;
}
