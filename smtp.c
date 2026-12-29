#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "epistle.h"

char *sasl_plain(const char *user, const char *pass)
{
	Buf b = {0}, o = {0};

	addc(&b, 0);
	adds(&b, user);
	addc(&b, 0);
	adds(&b, pass ? pass : "");
	b64(&o, b.s, b.n, 0);
	OPENSSL_cleanse(b.s, b.n);
	bfree(&b);
	return o.s;
}

char *sasl_xoauth2(const char *user, const char *token)
{
	Buf o = {0};
	char *s = fmt("user=%s\1auth=Bearer %s\1\1", user, token ? token : "");

	b64(&o, s, strlen(s), 0);
	OPENSSL_cleanse(s, strlen(s));
	free(s);
	return o.s;
}

/* reads one answer; caps collects the lines after EHLO. Returns the code, 0 when the link is gone */
static int reply(Conn *c, Buf *caps)
{
	Buf l = {0};
	int code = 0;

	for (;;) {
		if (!net_line(c, &l)) {
			code = 0;
			break;
		}
		if (l.n < 3 || (code = atoi(l.s)) < 200 || code > 599) {
			fail(c->a, "%s: %.120s", c->a->out.host, l.s);
			code = 0;
			break;
		}
		if (caps && l.n > 4) {
			adds(caps, l.s + 4);
			addc(caps, '\n');
		}
		if (l.s[3] != '-') {
			if (code >= 400)
				fail(c->a, "%.300s", l.s);
			break;
		}
	}
	bfree(&l);
	return code;
}

/* "AUTH PLAIN LOGIN": line starts with key, and holds word when that is given */
static bool offers(const Buf *caps, const char *key, const char *word)
{
	for (const char *p = caps->s ? caps->s : ""; *p;) {
		size_t n = strcspn(p, "\n"), k = strlen(key);

		if (n >= k && !strncasecmp(p, key, k) && strchr(" =\n", p[k]) && (!word || find(p + k, n - k, word)))
			return true;
		p += n + 1;
	}
	return false;
}

/* The computer's name is nobody's business: always the same address literal. */
static bool hello(Conn *c, Buf *caps)
{
	caps->n = 0;
	add(caps, "", 0);
	return net_put(c, "EHLO [127.0.0.1]\r\n") && reply(c, caps) == 250;
}

static bool login(Conn *c, Account *a, const Buf *caps)
{
	Buf b = {0};
	char *s;
	int code;

	if (!offers(caps, "AUTH", NULL))        /* some hidden services know you by the address you come from */
		return hidden_host(a->out.host) || loopback(a->out.host) ||
		    fail(a, "%s offers no login", a->out.host);
	if (!net_secret_ok(c, &a->out))
		return false;
	if (a->oauth || offers(caps, "AUTH", "PLAIN")) {
		s = a->oauth ? sasl_xoauth2(a->user, a->pass) : sasl_plain(a->user, a->pass);
		code = net_put(c, "AUTH %s %s\r\n", a->oauth ? "XOAUTH2" : "PLAIN", s) ? reply(c, NULL) : 0;
		OPENSSL_cleanse(s, strlen(s));
		free(s);
		if (code == 334 && net_put(c, "\r\n"))
			code = reply(c, NULL);
		return code == 235;
	}
	if (!offers(caps, "AUTH", "LOGIN"))
		return fail(a, "%s offers no way to log in that I know", a->out.host);
	code = net_put(c, "AUTH LOGIN\r\n") ? reply(c, NULL) : 0;
	for (int i = 0; i < 2 && code == 334; i++) {
		b.n = 0;
		b64(&b, i ? a->pass : a->user, strlen(i ? a->pass : a->user), 0);
		code = net_put(c, "%s\r\n", b.s) ? reply(c, NULL) : 0;
	}
	if (b.s)
		OPENSSL_cleanse(b.s, b.n);
	bfree(&b);
	return code == 235;
}

int smtp_send(Account *a, const Mail *m)
{
	Conn *c;
	Buf caps = {0}, d = {0};
	int code, r = -1;

	if (!a->out.host)
		return fail(a, "this account has no out = server") - 1;
	if (!(c = net_open(a, &a->out)))
		return -1;
	if (reply(c, NULL) != 220 || !hello(c, &caps))
		goto out;
	if (a->out.tls == STARTTLS) {
		if (!offers(&caps, "STARTTLS", NULL)) {
			fail(a, "%s offers no encryption, nothing was sent", a->out.host);
			goto out;
		}
		if (!net_put(c, "STARTTLS\r\n") || reply(c, NULL) != 220 || !net_tls(c, a->out.host) || !hello(c, &caps))
			goto out;
	}
	if (!login(c, a, &caps))
		goto out;
	if (!net_put(c, "MAIL FROM:<%s>\r\n", m->from) || reply(c, NULL) != 250)
		goto out;
	/* one refused address stops the mail, so nobody is left out unnoticed */
	for (int i = 0; i < m->to.n; i++)
		if (!net_put(c, "RCPT TO:<%s>\r\n", m->to.v[i]) || (code = reply(c, NULL)) < 250 || code > 259)
			goto out;
	if (!net_put(c, "DATA\r\n") || reply(c, NULL) != 354)
		goto out;
	for (const char *p = m->b.s, *end = p + m->b.n, *nl; p < end; p = nl) {
		nl = memchr(p, '\n', end - p);
		nl = nl ? nl + 1 : end;
		if (*p == '.')
			addc(&d, '.');
		add(&d, p, nl - p);
	}
	if (d.n < 2 || memcmp(d.s + d.n - 2, "\r\n", 2))
		adds(&d, "\r\n");
	if (!net_write(c, d.s, d.n))    /* without the final dot the server must throw it away */
		goto out;
	r = -2;
	if (net_write(c, ".\r\n", 3)) {
		code = reply(c, NULL);
		r = code >= 200 && code < 300 ? 0 : code ? -1 : -2;
	}
	if (!r)
		net_put(c, "QUIT\r\n");
out:
	net_close(c);
	bfree(&caps);
	bfree(&d);
	return r;
}
