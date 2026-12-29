/* Turns a raw mail into text that is safe to show. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "epistle.h"

/* adds text without anything that could drive the terminal or look like our own lines */
static void show(Buf *out, const char *s, size_t n)
{
	const char *end = s + n;
	uint32_t c;

	while (s < end) {
		s += utf8(s, end, &c);
		if (c == '\n')
			addc(out, '\n');
		else if (c == '\t')
			adds(out, "    ");
		else if (printable(c))
			addu(out, c);
	}
	if (out->n && out->s[out->n - 1] != '\n')
		addc(out, '\n');
}

static void ours(Buf *out, char style, const char *s)
{
	addc(out, style);
	show(out, s, strlen(s));
}

static bool sender_matches(const View *v, const Sig *s)
{
	const char *p = v->from ? v->from : "";
	char *n, *e;
	bool hit = false;

	if (next_addr(&p, &n, &e)) {
		for (const char *l = s->emails ? s->emails : ""; *l && !hit;) {
			size_t k = strcspn(l, "\n");

			hit = k == strlen(e) && !strncasecmp(l, e, k);
			l += k + (l[k] == '\n');
		}
		free(n);
		free(e);
	}
	return hit;
}

/* completes the verdict; for the whole mail it stands in the header, else in the text */
static void banner(View *v, Sig *s, bool root)
{
	bool ok = s->encrypted ? s->decrypted : s->good;

	if (s->good && !sender_matches(v, s)) {
		s->good = ok = false;
		set(&s->note, fmt("signed by %s, WHO IS NOT THE SENDER", s->who));
	}
	if (s->signed_ && !s->good)
		ok = false;
	if (s->encrypted)
		set(&s->note, s->decrypted ? fmt("encrypted, %s", s->note ? s->note : "not signed") : fmt("encrypted: %s", s->note));
	if (!root)
		ours(&v->text, ok ? 1 : 2, s->note ? s->note : "");
}

/* headers inside the protected part replace the ones everybody could read or change */
static void headers(View *v, const Part *p, bool inner)
{
	static const char *const name[] = { "From", "To", "Cc", "Subject", "Date", "Reply-To", "In-Reply-To", "References", "Bcc" };
	char **dst[] = { &v->from, &v->to, &v->cc, &v->subject, &v->date, &v->replyto, &v->irt, &v->refs, &v->bcc };

	for (size_t i = 0; i < sizeof name / sizeof *name; i++) {
		char *s = hdr_get(p->hdr, p->hdrlen, name[i]);

		if (s || !inner)
			set(dst[i], i == 3 ? hdr_text(p->hdr, p->hdrlen, "Subject") : s ? sdup(s) : NULL);
		free(s);
	}
}

static bool protected_(const Part *p)
{
	char *ct = hdr_get(p->hdr, p->hdrlen, "Content-Type"), *a = ct ? param(ct, "hp") : NULL,
	    *b = ct ? param(ct, "protected-headers") : NULL;
	bool r = a || b;

	free(ct);
	free(a);
	free(b);
	return r;
}

static void walk(View *v, Part *p, bool root);

static Part *keep(View *v, Buf b)
{
	if (v->nkeep == 64) {
		bfree(&b);
		return NULL;
	}
	v->keep[v->nkeep] = b;
	return v->part[v->nkeep++] = mime_parse(b.s, b.n);
}

static void attach(View *v, Part *p)
{
	v->att = grow(v->att, (v->natt + 1) * sizeof *v->att);
	v->att[v->natt++] = p;
}

static void take_sig(View *v, Sig *s, bool root)
{
	if (root) {
		bool was = v->encrypted;

		sig_free(&v->sig);
		v->sig = *s;
		v->encrypted = was || s->decrypted;
	} else {
		v->encrypted |= s->decrypted;   /* replying must not leak it */
		v->partial = true;
		sig_free(s);
	}
}

static void encrypted(View *v, Part *p, bool root)
{
	Part *data = p->child ? p->child->next : NULL, *in;
	Buf raw = {0}, out = {0};
	Sig s = {0};

	if (!data) {
		ours(&v->text, 2, "encrypted, but the encrypted part is missing");
		return;
	}
	mime_decode(data, &raw);
	pgp_decrypt(&raw, &out, &s);
	bfree(&raw);
	if (!s.decrypted) {
		banner(v, &s, root);
		take_sig(v, &s, root);
		bfree(&out);
		return;
	}
	if ((in = keep(v, out)) && root && protected_(in))
		headers(v, in, true);
	banner(v, &s, root);
	take_sig(v, &s, root);
	if (in)
		walk(v, in, false);
	if (!root)
		ours(&v->text, 3, "end of the encrypted part");
}

static void signed_(View *v, Part *p, bool root)
{
	Part *a = p->child, *b = a ? a->next : NULL;
	Buf text = {0}, sig = {0};
	Sig s = {0};

	if (!b) {
		if (a)
			walk(v, a, false);
		return;
	}
	/* signed text always has CRLF line ends, whatever happened to them on the way */
	for (const char *c = a->hdr, *end = a->body + a->len; c < end; c++) {
		if (*c == '\n' && (c == a->hdr || c[-1] != '\r'))
			addc(&text, '\r');
		addc(&text, *c);
	}
	add(&text, "", 0);
	mime_decode(b, &sig);
	if (p->protocol && !strcasecmp(p->protocol, "application/pgp-signature"))
		pgp_verify(&text, &sig, &s);
	else
		s = (Sig){ .signed_ = true, .note = sdup("signed with S/MIME, which I cannot check") };
	if (root && s.good && protected_(a))
		headers(v, a, true);
	banner(v, &s, root);
	take_sig(v, &s, root);
	walk(v, a, false);
	if (!root)
		ours(&v->text, 3, "end of the signed part");
	bfree(&text);
	bfree(&sig);
}

/* old style PGP, pasted into the text */
static bool inline_pgp(View *v, const Buf *t)
{
	static const char *const mark[][2] = {
		{ "-----BEGIN PGP MESSAGE-----", "-----END PGP MESSAGE-----" },
		{ "-----BEGIN PGP SIGNED MESSAGE-----", "-----END PGP SIGNATURE-----" },
	};

	for (int i = 0; i < 2; i++) {
		const char *a = strstr(t->s, mark[i][0]), *z = a ? strstr(a, mark[i][1]) : NULL;
		Buf in = {0}, out = {0};
		Sig s = {0};

		if (!z || (a > t->s && a[-1] != '\n'))
			continue;
		z += strlen(mark[i][1]);
		show(&v->text, t->s, a - t->s);
		add(&in, a, z - a);
		addc(&in, '\n');
		pgp_decrypt(&in, &out, &s);
		banner(v, &s, false);
		show(&v->text, out.s, out.n);
		ours(&v->text, 3, "end of the PGP text");
		take_sig(v, &s, false);
		show(&v->text, z, strlen(z));
		bfree(&in);
		bfree(&out);
		return true;
	}
	return false;
}

static void text(View *v, Part *p)
{
	Buf t = {0};

	mime_text(p, &t);
	if (!strcmp(p->type, "text/html")) {
		Buf h = {0};

		html_text(t.s, t.n, &h, &v->links, &v->remote);
		show(&v->text, h.s, h.n);
		bfree(&h);
	} else if (!inline_pgp(v, &t)) {
		show(&v->text, t.s, t.n);
	}
	bfree(&t);
}

static bool blank(const Part *p)
{
	Buf t = {0};
	bool r;

	mime_text(p, &t);
	r = !t.s[strspn(t.s, " \t\r\n")];
	bfree(&t);
	return r;
}

static void walk(View *v, Part *p, bool root)
{
	if (!strcmp(p->type, "multipart/encrypted")) {
		encrypted(v, p, root);
	} else if (!strcmp(p->type, "multipart/signed")) {
		signed_(v, p, root);
	} else if (!strcmp(p->type, "multipart/alternative")) {
		Part *plain = NULL, *html = NULL, *rich = NULL;

		for (Part *c = p->child; c; c = c->next) {
			if (!strcmp(c->type, "text/plain") && !blank(c)) plain = c;
			else if (!strcmp(c->type, "text/html")) html = c;
			else if (starts(c->type, "multipart/")) rich = c;
			else if (!starts(c->type, "text/")) attach(v, c);
		}
		if (rich && !html)
			html = rich;
		v->both |= plain && html;
		if ((plain && !(v->html && html)) || html)
			walk(v, plain && !(v->html && html) ? plain : html, false);
	} else if (starts(p->type, "multipart/")) {
		for (Part *c = p->child; c; c = c->next)
			walk(v, c, false);
	} else if (!strcmp(p->type, "message/rfc822") && p->child) {
		char *f = hdr_text(p->child->hdr, p->child->hdrlen, "From"), *s = hdr_text(p->child->hdr, p->child->hdrlen, "Subject"),
		    *l = fmt("attached mail from %s: %s", f, s);

		ours(&v->text, 3, l);
		walk(v, p->child, false);
		attach(v, p);
		free(f);
		free(s);
		free(l);
	} else if ((!strcmp(p->type, "text/plain") || !strcmp(p->type, "text/html")) && !p->attachment) {
		text(v, p);
	} else if (p->len) {
		attach(v, p);
	}
}

/* plain addresses in the text become links too */
static void find_links(View *v)
{
	for (const char *p = v->text.s; (p = strstr(p, "http")); ) {
		size_t n = strcspn(p, " \n<>\"|"), i;
		char *u;

		if ((!starts(p, "http://") && !starts(p, "https://")) || n < 11 || (p > v->text.s && isalnum((unsigned char)p[-1]))) {
			p += 4;
			continue;
		}
		while (n && strchr(".,;:!?)]'*_", p[n - 1]))
			n--;
		u = sndup(p, n);
		p += n;
		for (i = 0; i < (size_t)v->links.n && strcmp(v->links.v[i], u); i++)
			;
		if (i < (size_t)v->links.n)
			free(u);
		else
			push(&v->links, u);
	}
}

View *view_make(const char *raw, size_t n, bool html)
{
	View *v = grow(NULL, sizeof *v);
	Buf copy = {0};
	Part *p;
	char *s;

	*v = (View){ .html = html };
	add(&copy, raw, n);
	add(&v->text, "", 0);
	p = keep(v, copy);
	headers(v, p, false);
	v->receipt = (s = hdr_get(p->hdr, p->hdrlen, "Disposition-Notification-To")) != NULL;
	free(s);
	v->unsub = hdr_get(p->hdr, p->hdrlen, "List-Unsubscribe");
	walk(v, p, true);
	find_links(v);
	return v;
}

void view_free(View *v)
{
	if (!v)
		return;
	for (int i = 0; i < v->nkeep; i++) {
		mime_free(v->part[i]);
		if (v->keep[i].s)
			OPENSSL_cleanse(v->keep[i].s, v->keep[i].n);
		bfree(&v->keep[i]);
	}
	if (v->text.s)
		OPENSSL_cleanse(v->text.s, v->text.n);
	bfree(&v->text);
	lfree(&v->links);
	free(v->att);
	sig_free(&v->sig);
	free(v->from);
	free(v->to);
	free(v->cc);
	free(v->subject);
	free(v->date);
	free(v->replyto);
	free(v->irt);
	free(v->refs);
	free(v->bcc);
	free(v->unsub);
	free(v);
}
