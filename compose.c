#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "epistle.h"

void draft_free(Draft *d)
{
	if (!d)
		return;
	free(d->from);
	free(d->to);
	free(d->cc);
	free(d->bcc);
	free(d->subject);
	free(d->body);
	free(d->irt);
	free(d->refs);
	free(d->oldfolder);
	free(d->refolder);
	lfree(&d->att);
	free(d);
}

void mail_free(Mail *m)
{
	if (!m)
		return;
	bfree(&m->b);
	free(m->from);
	lfree(&m->to);
	free(m);
}

static char *me(const Account *a, const char *address)
{
	return addr_text(a->name ? a->name : "", address);
}

Draft *draft_new(Account *a, const char *to)
{
	Draft *d = grow(NULL, sizeof *d);
	Buf sig = {0};

	*d = (Draft){ .a = a, .from = me(a, a->address), .to = sdup(to), .cc = sdup(""), .bcc = sdup(""),
		.subject = sdup(""), .sign = a->sign, .encrypt = a->encrypt };
	if (a->signature && readfile(a->signature, &sig) && sig.n)
		d->body = fmt("\n\n-- \n%s", sig.s);
	else
		d->body = sdup("");
	bfree(&sig);
	return d;
}

static bool mine(const Account *a, const char *address)
{
	if (!strcasecmp(address, a->address))
		return true;
	for (int i = 0; i < a->aliases.n; i++)
		if (!strcasecmp(address, a->aliases.v[i]))
			return true;
	return false;
}

/* everyone in list except me and those in out already */
static void others(const Account *a, const char *list, Buf *out, const char *already)
{
	char *n, *e;

	while (next_addr(&list, &n, &e)) {
		if (!mine(a, e) && !find(out->s, out->n, e) && !find(already, strlen(already), e)) {
			char *s = addr_text(n, e);

			addf(out, "%s%s", out->n ? ", " : "", s);
			free(s);
		}
		free(n);
		free(e);
	}
}

/* the text without our own lines */
static char *body_of(const View *v, const char *prefix)
{
	Buf b = {0};

	add(&b, "", 0);
	for (const char *p = v->text.s; *p;) {
		size_t n = strcspn(p, "\n");

		if ((unsigned char)*p > 3)
			addf(&b, "%s%s%.*s\n", prefix, *prefix && *p != '>' && n ? " " : "", (int)n, p);
		p += n + (p[n] == '\n');
	}
	return b.s;
}

Draft *draft_reply(Account *a, const Msg *m, const View *v, bool all)
{
	Draft *d = draft_new(a, "");
	Buf to = {0}, cc = {0}, body = {0};
	const char *p = v->to ? v->to : "", *f = v->from ? v->from : "";
	char *n, *e, *q, when[32] = "";
	time_t t = parse_date(v->date ? v->date : "");
	struct tm tm;

	add(&to, "", 0);
	add(&cc, "", 0);
	others(a, v->replyto && *v->replyto ? v->replyto : f, &to, "");
	if (!to.n) {                    /* answering my own mail goes to the same people again */
		others(a, p, &to, "");
		if (!to.n)
			adds(&to, a->address);
	}
	if (all) {
		others(a, p, &cc, to.s);
		others(a, v->cc ? v->cc : "", &cc, to.s);
	}
	/* answer from the address it was sent to */
	for (int i = 0; i < 2; i++) {
		p = i ? v->cc ? v->cc : "" : v->to ? v->to : "";
		while (next_addr(&p, &n, &e)) {
			if (mine(a, e))
				set(&d->from, me(a, e));
			free(n);
			free(e);
		}
	}
	set(&d->to, to.s);
	set(&d->cc, cc.s);
	set(&d->subject, fmt("%s%s", starts(v->subject, "re:") ? "" : "Re: ", v->subject));
	if (m->id) {
		d->irt = sdup(m->id);
		d->refs = fmt("%s %s", v->refs ? v->refs : v->irt ? v->irt : "", m->id);
	}
	if (t && gmtime_r(&t, &tm))
		strftime(when, sizeof when, "On %Y-%m-%d, ", &tm);
	n = e = NULL;
	if (next_addr(&f, &n, &e))
		addf(&body, "%s%s wrote:\n", when, *n ? n : e);
	free(n);
	free(e);
	q = body_of(v, ">");
	adds(&body, q);
	free(q);
	adds(&body, d->body);
	set(&d->body, body.s);
	d->secret = v->encrypted;
	d->encrypt |= v->encrypted;
	return d;
}

static void take_attachments(Draft *d, const View *v)
{
	for (int i = 0; i < v->natt; i++) {
		Buf b = {0};
		char *p = tmppath("");

		mime_decode(v->att[i], &b);
		if (writefile(p, b.s, b.n, false))
			push(&d->att, fmt("%s\n%s", p, v->att[i]->name && *v->att[i]->name ? v->att[i]->name :
			    !strcmp(v->att[i]->type, "message/rfc822") ? "mail.eml" : "unnamed"));
		free(p);
		bfree(&b);
	}
}

Draft *draft_forward(Account *a, const View *v)
{
	Draft *d = draft_new(a, "");
	char *q = body_of(v, ""), *from = rfc2047(v->from ? v->from : ""), *to = rfc2047(v->to ? v->to : "");

	set(&d->subject, fmt("%s%s", starts(v->subject, "fwd:") ? "" : "Fwd: ", v->subject));
	set(&d->body, fmt("%s\n\n---- Forwarded mail ----\nFrom: %s\nTo: %s\nDate: %s\nSubject: %s\n\n%s", d->body, from, to,
	    v->date ? v->date : "", v->subject, q));
	free(q);
	free(from);
	free(to);
	take_attachments(d, v);
	d->secret = v->encrypted;
	d->encrypt |= v->encrypted;
	return d;
}

char *addrs(const char *list)
{
	Buf b = {0};
	char *n, *e, *s;

	add(&b, "", 0);
	while (list && next_addr(&list, &n, &e)) {
		s = addr_text(n, e);
		addf(&b, "%s%s", b.n ? ", " : "", s);
		free(s);
		free(n);
		free(e);
	}
	return b.s;
}

Draft *draft_recall(Account *a, const View *v)
{
	Draft *d = draft_new(a, "");

	if (v->from)
		set(&d->from, addrs(v->from));
	set(&d->to, addrs(v->to));
	set(&d->cc, addrs(v->cc));
	set(&d->bcc, addrs(v->bcc));
	set(&d->subject, sdup(!strcmp(v->subject, "[...]") ? "" : v->subject));
	set(&d->body, body_of(v, ""));
	if (v->irt)
		d->irt = sdup(v->irt);
	if (v->refs)
		d->refs = sdup(v->refs);
	d->secret = v->encrypted;
	d->encrypt |= v->encrypted;
	take_attachments(d, v);
	return d;
}

void draft_write(const Draft *d, Buf *out)
{
	addf(out, "From: %s\nTo: %s\nCc: %s\nBcc: %s\nSubject: %s\n\n%s", d->from, d->to, d->cc, d->bcc, d->subject, d->body);
}

void draft_read(Draft *d, const char *s)
{
	static const char *const name[] = { "From", "To", "Cc", "Bcc", "Subject" };
	char **dst[] = { &d->from, &d->to, &d->cc, &d->bcc, &d->subject };
	const char *b = s;
	Buf u = {0};

	while (*b && *b != '\n' && !(*b == '\r' && b[1] == '\n'))
		b = nextline(b);
	for (int i = 0; i < 5; i++) {
		char *v = hdr_get(s, b - s, name[i]);

		if (v || i)             /* a deleted From line keeps the old sender */
			set(dst[i], v ? clean(v) : sdup(""));
		free(v);
	}
	if (*b)
		b = nextline(b);
	to_utf8("utf-8", b, strlen(b), &u);
	set(&d->body, u.s);
}

const char *att_name(const char *att)
{
	const char *n = strchr(att, '\n'), *s = strrchr(att, '/');

	return n ? n + 1 : s ? s + 1 : att;
}

char *att_type(const char *att)
{
	static const char *const t[][2] = {
		{".txt", "text/plain"}, {".html", "text/html"}, {".jpg", "image/jpeg"}, {".jpeg", "image/jpeg"}, {".png", "image/png"},
		{".gif", "image/gif"}, {".webp", "image/webp"}, {".svg", "image/svg+xml"}, {".pdf", "application/pdf"},
		{".zip", "application/zip"}, {".gz", "application/gzip"}, {".xz", "application/x-xz"}, {".zst", "application/zstd"},
		{".tar", "application/x-tar"}, {".json", "application/json"}, {".patch", "text/x-patch"}, {".diff", "text/x-diff"},
		{".c", "text/x-c"}, {".h", "text/x-c"}, {".md", "text/markdown"}, {".csv", "text/csv"}, {".mp3", "audio/mpeg"},
		{".ogg", "audio/ogg"}, {".flac", "audio/flac"}, {".mp4", "video/mp4"}, {".webm", "video/webm"}, {".mkv", "video/x-matroska"},
		{".odt", "application/vnd.oasis.opendocument.text"}, {".eml", "application/octet-stream"}, {".asc", "application/pgp-keys"},
		{".docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
		{".xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
	};

	for (size_t i = 0; i < sizeof t / sizeof *t; i++)
		if (ends(att_name(att), t[i][0]))
			return sdup(t[i][1]);
	return sdup("application/octet-stream");
}

static uint32_t be(const char *s) { const unsigned char *p = (const void *)s; return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

/* 1 to 8 from an Exif block, so that a photo does not arrive on its side */
static int orientation(const char *s, size_t n)
{
	const unsigned char *p = (const void *)s;
	bool le;
	size_t at, k;

	if (n < 20 || memcmp(s, "Exif\0\0", 6))
		return 1;
	p += 6;
	n -= 6;
	le = *p == 'I';
#define U16(o) (le ? p[(o) + 1] << 8 | p[o] : p[o] << 8 | p[(o) + 1])
	at = le ? (size_t)p[7] << 24 | p[6] << 16 | p[5] << 8 | p[4] : be((const char *)p + 4);
	if (at > n - 2)
		return 1;
	k = U16(at);
	for (at += 2; k-- && at + 12 <= n; at += 12)
		if (U16(at) == 0x112)
			return U16(at + 8) >= 1 && U16(at + 8) <= 8 ? U16(at + 8) : 1;
#undef U16
	return 1;
}

bool strip_image(Buf *b)
{
	Buf o = {0};
	size_t at;
	bool cut = false;

	if (b->n > 4 && !memcmp(b->s, "\xff\xd8\xff", 3)) {
		int turn = 1;

		for (at = 2; at + 4 <= b->n && b->s[at] == '\xff';) {
			unsigned char t = b->s[at + 1];
			size_t len = ((unsigned char)b->s[at + 2] << 8 | (unsigned char)b->s[at + 3]) + 2;

			if (t == 0xda || len < 4 || at + len > b->n)
				break;
			if (t == 0xe1 && turn == 1)
				turn = orientation(b->s + at + 4, len - 4);
			/* APP0 shape, APP2 colours and APP14 Adobe colours are needed to draw it */
			if ((t >= 0xe0 && t <= 0xef && t != 0xe0 && t != 0xee &&
			    !(t == 0xe2 && len > 15 && !memcmp(b->s + at + 4, "ICC_PROFILE", 11))) || t == 0xfe)
				cut = true;
			else
				add(&o, b->s + at, len);
			at += len;
		}
		if (cut) {
			Buf n = {0};
			char exif[] = "\xff\xe1\0\x22""Exif\0\0MM\0\x2a\0\0\0\x08\0\x01\x01\x12\0\x03\0\0\0\x01\0\0\0\0\0\0\0\0";
			/* a phone may add a second picture after the end, with its own data */
			const char *end = b->s + b->n, *e = b->s + at;

			while ((e = memmem(e, end - e, "\xff\xd9", 2)) && end - e > 5 && memcmp(e + 2, "\xff\xd8\xff", 3))
				e += 2;
			if (e)
				end = e + 2;
			add(&n, "\xff\xd8", 2);
			if (turn > 1) {
				exif[4 + 6 + 8 + 2 + 9] = turn;
				add(&n, exif, 36);
			}
			add(&n, o.s, o.n);
			add(&n, b->s + at, end - (b->s + at));
			bfree(b);
			*b = n;
		}
	} else if (b->n > 8 && !memcmp(b->s, "\x89PNG\r\n\x1a\n", 8)) {
		add(&o, b->s, 8);
		for (at = 8; at + 12 <= b->n;) {
			size_t len = (size_t)be(b->s + at) + 12;
			const char *t = b->s + at + 4;

			if (len > b->n - at)
				break;
			if (!memcmp(t, "tEXt", 4) || !memcmp(t, "zTXt", 4) || !memcmp(t, "iTXt", 4) || !memcmp(t, "eXIf", 4) || !memcmp(t, "tIME", 4))
				cut = true;
			else
				add(&o, b->s + at, len);
			at += len;
			if (!memcmp(t, "IEND", 4))
				break;
		}
		if (cut) {
			bfree(b);
			*b = o;
			return true;
		}
	}
	bfree(&o);
	return cut;
}

static void text_part(Buf *out, const char *s)
{
	size_t col = 0;
	bool plain = true;

	for (const char *p = s; *p; p++) {
		if (*p == '\n') {
			plain &= !(p > s && (p[-1] == ' ' || p[-1] == '\t'));
			col = 0;
			continue;
		}
		plain &= *p == '\t' || (*p >= ' ' && *p <= '~');
		if (!col && (*p == '.' || starts(p, "From ")))
			plain = false;
		if (++col > 200)
			plain = false;
	}
	adds(out, plain ? "Content-Transfer-Encoding: 7bit\r\n\r\n" : "Content-Transfer-Encoding: quoted-printable\r\n\r\n");
	if (!plain) {
		qp(out, s, strlen(s));
	} else {
		for (; *s; s++) {
			if (*s == '\n')
				addc(out, '\r');
			addc(out, *s);
		}
	}
	if (out->s[out->n - 1] != '\n')
		adds(out, "\r\n");
}

static bool addresses(Mail *m, const char *list, List *each, char **err)
{
	char *n, *e;

	while (next_addr(&list, &n, &e)) {
		bool twice = false, ok = addr_ok(e);

		for (int i = 0; i < m->to.n; i++)
			twice |= !strcasecmp(m->to.v[i], e);
		if (!ok) {
			char *c = clean(e);

			set(err, fmt("\"%s\" is not a mail address I can send to", c));
			free(c);
		} else {
			push(each, sdup(e));
			if (!twice)
				push(&m->to, sdup(e));
		}
		free(n);
		free(e);
		if (!ok)
			return false;
	}
	return true;
}

/* the text and files as one MIME part; hp is "cipher", "clear" or NULL */
static bool payload(const Draft *d, const char *hp, const char *headers, const char *outer, Buf *out, char **err)
{
	char *b = randhex(16), *more = hp ? fmt("; hp=\"%s\"; protected-headers=\"v1\"", hp) : sdup("");
	bool ok = true;

	if (hp)
		adds(out, headers);
	if (hp && !strcmp(hp, "cipher"))        /* RFC 9788: what the outside says, line by line */
		for (const char *p = outer; *p;) {
			size_t n = strcspn(p, "\n") + 1;

			addf(out, "%s%.*s", *p == ' ' ? "" : "HP-Outer: ", (int)n, p);
			p += n;
		}
	if (!d->att.n) {
		addf(out, "Content-Type: text/plain; charset=utf-8%s\r\n", more);
		text_part(out, d->body);
	} else {
		addf(out, "Content-Type: multipart/mixed; boundary=\"%s\"%s\r\n\r\n--%s\r\nContent-Type: text/plain; charset=utf-8\r\n", b, more, b);
		text_part(out, d->body);
	}
	for (int i = 0; i < d->att.n && ok; i++) {
		char *path = sndup(d->att.v[i], strcspn(d->att.v[i], "\n")), *type = att_type(d->att.v[i]);
		const char *name = att_name(d->att.v[i]);
		Buf f = {0};

		if ((ok = readfile(path, &f))) {
			if (!d->keepmeta)
				strip_image(&f);
			addf(out, "\r\n--%s\r\nContent-Type: %s\r\nContent-Transfer-Encoding: base64\r\nContent-Disposition: attachment;\r\n filename*=utf-8''", b, type);
			for (const char *c = name; *c; c++)
				addf(out, strchr("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._", *c) ? "%c" : "%%%02X", (unsigned char)*c);
			adds(out, "\r\n\r\n");
			b64(out, f.s, f.n, 76);
			adds(out, "\r\n");
		} else {
			*err = fmt("%s: %s", path, strerror(errno));
		}
		bfree(&f);
		free(path);
		free(type);
	}
	if (d->att.n)
		addf(out, "\r\n--%s--\r\n", b);
	free(b);
	free(more);
	return ok;
}

/* the key for an address: the account's own setting, or the one gpg has */
static char *own_key(const Draft *d, const char *from)
{
	Key k = pgp_find(d->a->key ? d->a->key : from, true);

	return k.fpr;
}

Mail *draft_mail(const Draft *d, bool save, char **err)
{
	Mail *m = grow(NULL, sizeof *m);
	List to = {0}, cc = {0}, bcc = {0}, keys = {0}, hidden = {0};
	Buf in = {0}, head = {0}, outer = {0}, part = {0};
	char *n = NULL, *self = NULL, *b = randhex(16), *id = randhex(16), date[64], *micalg = NULL;
	const char *p = d->from;
	time_t now = time(NULL);
	struct tm tm;
	bool sign = d->sign && !save, ok = false;

	*m = (Mail){0};
	*err = NULL;
	if (!next_addr(&p, &n, &m->from) || !addr_ok(m->from)) {
		*err = sdup("The From line has no usable address");
		goto out;
	}
	if (!save) {
		if (!addresses(m, d->to, &to, err) || !addresses(m, d->cc, &cc, err) || !addresses(m, d->bcc, &bcc, err))
			goto out;
		if (!m->to.n) {
			*err = sdup("Nobody to send it to");
			goto out;
		}
	}
	/* UTC and a random id: no time zone, no computer name, no program name */
	gmtime_r(&now, &tm);
	strftime(date, sizeof date, "%a, %d %b %Y %H:%M:%S +0000", &tm);
	put_addrs(&head, "From", d->from);
	put_addrs(&head, "To", d->to);
	put_addrs(&head, "Cc", d->cc);
	if (save)
		put_addrs(&head, "Bcc", d->bcc);
	put_header(&head, "Subject", d->subject);
	addf(&head, "Date: %s\r\nMessage-ID: <%s@%s>\r\n", date, id, strrchr(m->from, '@') + 1);
	if (d->irt)
		put_header(&head, "In-Reply-To", d->irt);
	if (d->refs)
		put_header(&head, "References", d->refs);
	/* the same for everyone to see, less what encryption can hide */
	for (const char *l = head.s; *l;) {
		size_t k = strcspn(l, "\n") + 1;

		while (l[k] == ' ')
			k += strcspn(l + k, "\n") + 1;
		if (!d->encrypt || starts(l, "From:") || starts(l, "Date:") || starts(l, "Message-ID:") ||
		    (!save && !starts(l, "Subject:")))
			add(&outer, l, k);
		else if (starts(l, "Subject:"))
			adds(&outer, "Subject: [...]\r\n");
		l += k;
	}
	if ((sign || d->encrypt) && !(self = own_key(d, m->from)) && (sign || save)) {
		*err = fmt("There is no secret PGP key for %s", m->from);
		goto out;
	}
	if (!payload(d, d->encrypt ? "cipher" : sign ? "clear" : NULL, head.s, outer.s, &in, err))
		goto out;
	add(&m->b, outer.s, outer.n);
	adds(&m->b, "MIME-Version: 1.0\r\n");
	if (d->encrypt) {
		if (self)               /* so that the copy in Sent can be read */
			push(&keys, sdup(self));
		for (int i = 0; i < to.n + cc.n + bcc.n; i++) {
			bool hide = i >= to.n + cc.n;
			const char *who = i < to.n ? to.v[i] : hide ? bcc.v[i - to.n - cc.n] : cc.v[i - to.n];
			Key k = pgp_find(who, false);

			if (!k.fpr) {
				*err = fmt("No usable PGP key for %s. Nothing was sent", who);
				goto out;
			}
			push(hide ? &hidden : &keys, k.fpr);
		}
		if (!pgp_encrypt(&in, sign ? self : NULL, &keys, &hidden, &part, err))
			goto out;
		addf(&m->b, "Content-Type: multipart/encrypted; protocol=\"application/pgp-encrypted\";\r\n boundary=\"%s\"\r\n\r\n"
		    "--%s\r\nContent-Type: application/pgp-encrypted\r\n\r\nVersion: 1\r\n\r\n"
		    "--%s\r\nContent-Type: application/octet-stream\r\n\r\n", b, b, b);
	} else if (sign) {
		if (!pgp_sign(&in, self, &part, &micalg, err))
			goto out;
		addf(&m->b, "Content-Type: multipart/signed; protocol=\"application/pgp-signature\";\r\n micalg=%s; boundary=\"%s\"\r\n\r\n--%s\r\n", micalg, b, b);
		add(&m->b, in.s, in.n);
		addf(&m->b, "\r\n--%s\r\nContent-Type: application/pgp-signature\r\n\r\n", b);
	} else {
		add(&m->b, in.s, in.n);
	}
	for (const char *c = part.s ? part.s : ""; *c; c++) {
		if (*c == '\n' && (c == part.s || c[-1] != '\r'))
			addc(&m->b, '\r');
		addc(&m->b, *c);
	}
	if (part.n)
		addf(&m->b, "\r\n--%s--\r\n", b);
	ok = true;
out:
	if (in.s)
		OPENSSL_cleanse(in.s, in.n);
	bfree(&in);
	bfree(&head);
	bfree(&outer);
	bfree(&part);
	lfree(&to);
	lfree(&cc);
	lfree(&bcc);
	lfree(&keys);
	lfree(&hidden);
	free(n);
	free(self);
	free(b);
	free(id);
	free(micalg);
	if (!ok) {
		mail_free(m);
		m = NULL;
	}
	return m;
}
