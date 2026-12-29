/* Reads mail as strangers write it: every length is checked, nothing is trusted. */
#include <ctype.h>
#include <errno.h>
#include <iconv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "epistle.h"

enum { E_NONE, E_QP, E_B64 };
#define MAX_DEPTH 20
#define MAX_PARTS 1000

void to_utf8(const char *charset, const char *p, size_t n, Buf *out)
{
	char name[40] = "", tmp[4096], *in = (char *)p;
	iconv_t cd = (iconv_t)-1;

	add(out, "", 0);
	/* the name comes from the mail: only plain names reach iconv, never a path or a //flag */
	if (charset && strlen(charset) < sizeof name && !charset[strspn(charset,
	    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_:")])
		strcpy(name, charset);
	if (!strcasecmp(name, "us-ascii") || !strcasecmp(name, "iso-8859-1") || !strcasecmp(name, "ascii"))
		strcpy(name, "windows-1252");
	if (!*name || !strcasecmp(name, "utf-8") || !strcasecmp(name, "utf8") ||
	    (cd = iconv_open("UTF-8", name)) == (iconv_t)-1) {
		const char *end = p + n;
		uint32_t c;

		while (p < end) {
			p += utf8(p, end, &c);
			addu(out, c);
		}
		return;
	}
	while (n) {
		char *o = tmp;
		size_t left = sizeof tmp;

		if (iconv(cd, &in, &n, &o, &left) == (size_t)-1 && errno != E2BIG && n) {
			add(out, tmp, o - tmp);
			addu(out, 0xfffd);
			in++;
			n--;
			continue;
		}
		add(out, tmp, o - tmp);
	}
	iconv_close(cd);
}

static void unqp(Buf *out, const char *p, size_t n, bool header)
{
	static const char hex[] = "0123456789abcdef";

	add(out, "", 0);
	for (size_t i = 0; i < n; i++) {
		if (p[i] == '=' && i + 2 < n + 0 && isxdigit((unsigned char)p[i + 1]) && isxdigit((unsigned char)p[i + 2])) {
			addc(out, (strchr(hex, tolower((unsigned char)p[i + 1])) - hex) << 4 |
			    (strchr(hex, tolower((unsigned char)p[i + 2])) - hex));
			i += 2;
		} else if (p[i] == '=' && !header) {
			size_t j = i + 1;

			while (j < n && (p[j] == ' ' || p[j] == '\t' || p[j] == '\r'))
				j++;
			if (j < n && p[j] == '\n')
				i = j;
			else if (j < n)
				addc(out, '=');
			else
				i = n;
		} else {
			addc(out, header && p[i] == '_' ? ' ' : p[i]);
		}
	}
}

/* =?charset?q?text?= ; neighbours with one charset are joined before converting,
 * because some senders cut a character in half */
char *rfc2047(const char *s)
{
	Buf out = {0}, raw = {0};
	char *cs = NULL;
	const char *gap = NULL;

	add(&out, "", 0);
	while (*s) {
		const char *a, *b, *e, *w;

		if (s[0] == '=' && s[1] == '?' && (a = strchr(s + 2, '?')) && a[1] && a[2] == '?' &&
		    strchr("bBqQ", a[1]) && (e = strstr(a + 3, "?=")) && a - s < 60 &&
		    !memchr(a + 3, ' ', e - a - 3)) {
			char *c = sndup(s + 2, a - s - 2);

			c[strcspn(c, "*")] = 0;
			b = a + 3;
			if (cs && strcasecmp(cs, c)) {
				to_utf8(cs, raw.s, raw.n, &out);
				raw.n = 0;
			}
			set(&cs, c);
			if (tolower((unsigned char)a[1]) == 'b')
				unb64(&raw, b, e - b);
			else
				unqp(&raw, b, e - b, true);
			s = gap = e + 2;
			continue;
		}
		if (cs) {       /* white space between two encoded words does not count */
			w = s + strspn(s, " \t\r\n");
			if (s == gap && w > s && w[0] == '=' && w[1] == '?') {
				s = w;
				gap = NULL;
				continue;
			}
			to_utf8(cs, raw.s ? raw.s : "", raw.n, &out);
			raw.n = 0;
			set(&cs, NULL);
		}
		addc(&out, *s++);
	}
	if (cs)
		to_utf8(cs, raw.s ? raw.s : "", raw.n, &out);
	free(cs);
	bfree(&raw);
	return out.s;
}

/* end of one header line including its folded lines */
static const char *hdr_end(const char *p, const char *end)
{
	for (;;) {
		p = memchr(p, '\n', end - p);
		if (!p)
			return end;
		if (++p == end || (*p != ' ' && *p != '\t'))
			return p;
	}
}

char *hdr_get(const char *h, size_t n, const char *name)
{
	const char *end = h + n, *next;
	size_t k = strlen(name);

	for (; h < end; h = next) {
		const char *c = h + k;

		next = hdr_end(h, end);
		if ((size_t)(next - h) <= k || strncasecmp(h, name, k))
			continue;
		while (c < next && (*c == ' ' || *c == '\t'))
			c++;
		if (c == next || *c++ != ':')
			continue;
		Buf b = {0};

		add(&b, "", 0);
		for (; c < next; c++)
			if (*c != '\r' && *c != '\n' && *c)
				addc(&b, *c == '\t' ? ' ' : *c);
		char *r = sdup(trim(b.s));

		bfree(&b);
		return r;
	}
	return NULL;
}

char *hdr_text(const char *h, size_t n, const char *name)
{
	char *v = hdr_get(h, n, name), *d, *r;

	if (!v)
		return sdup("");
	d = rfc2047(v);
	Buf u = {0};
	to_utf8("utf-8", d, strlen(d), &u);
	r = clean(u.s);
	bfree(&u);
	free(d);
	free(v);
	return r;
}

/* one parameter of Content-Type or Content-Disposition, with RFC 2231 pieces */
char *param(const char *v, const char *name)
{
	Buf b = {0};
	char *cs = NULL, *r = NULL;
	size_t k = strlen(name);
	bool hit = false, coded = false;

	v += strcspn(v, ";");
	while (*v) {
		const char *key, *ke;
		bool ours, pct = false;
		Buf val = {0};

		v += strspn(v, "; \t");
		key = v;
		v += strcspn(v, "=;");
		if (*v != '=') {
			if (!*v)
				break;
			continue;
		}
		ke = v++;
		while (ke > key && ke[-1] == ' ')
			ke--;
		ours = (size_t)(ke - key) >= k && !strncasecmp(key, name, k) && ((size_t)(ke - key) == k || key[k] == '*');
		if (ours && ke - key > (long)k)
			pct = ke[-1] == '*';
		add(&val, "", 0);
		v += strspn(v, " \t");
		if (*v == '"') {
			for (v++; *v && *v != '"'; v++) {
				if (*v == '\\' && v[1])
					v++;
				addc(&val, *v);
			}
			v += strcspn(v, ";");
		} else {
			size_t n = strcspn(v, ";");

			add(&val, v, n);
			v += n;
			set(&val.s, sdup(trim(val.s)));
			val.n = strlen(val.s);
			val.cap = val.n + 1;
		}
		if (ours) {
			char *p = val.s;

			if (pct) {
				char *q = strchr(p, '\''), *q2 = q ? strchr(q + 1, '\'') : NULL;

				if (!hit && q2) {
					set(&cs, sndup(p, q - p));
					p = q2 + 1;
				}
				coded = true;
				for (; *p; p++)
					if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
						char h[3] = { p[1], p[2], 0 };

						addc(&b, strtol(h, NULL, 16));
						p += 2;
					} else {
						addc(&b, *p);
					}
			} else {
				adds(&b, p);
			}
			hit = true;
		}
		bfree(&val);
	}
	if (hit) {
		Buf u = {0};

		add(&b, "", 0);
		if (coded)
			to_utf8(cs, b.s, b.n, &u);
		else
			add(&u, b.s, b.n);
		r = coded ? sdup(u.s) : rfc2047(u.s);
		bfree(&u);
	}
	free(cs);
	bfree(&b);
	return r;
}

static Part *parse(const char *raw, size_t n, int depth, int *count, const char *deftype)
{
	Part *p = grow(NULL, sizeof *p);
	const char *end = raw + n, *b = raw;
	char *v, *t;

	*p = (Part){ .hdr = raw };
	++*count;
	while (b < end) {               /* headers end at the first empty line */
		const char *nl = memchr(b, '\n', end - b);

		if (*b == '\n' || (*b == '\r' && b + 1 < end && b[1] == '\n')) {
			break;
		}
		b = nl ? nl + 1 : end;
	}
	p->hdrlen = b - raw;
	if (b < end)
		b += *b == '\r' ? 2 : 1;
	p->body = b;
	p->len = end - b;
	v = hdr_get(p->hdr, p->hdrlen, "Content-Type");
	t = sdup(v && *v ? v : deftype);
	t[strcspn(t, "; \t")] = 0;
	for (char *c = t; *c; c++)
		*c = tolower((unsigned char)*c);
	p->type = t;
	if (v) {
		p->charset = param(v, "charset");
		p->name = param(v, "name");
		p->boundary = param(v, "boundary");
		p->protocol = param(v, "protocol");
		p->format = param(v, "format");
		free(v);
	}
	if ((v = hdr_get(p->hdr, p->hdrlen, "Content-Disposition"))) {
		char *f = param(v, "filename");

		if (f)
			set(&p->name, f);
		p->attachment = starts(v, "attachment");
		free(v);
	}
	if (p->name)
		set(&p->name, clean(p->name));
	if ((v = hdr_get(p->hdr, p->hdrlen, "Content-Transfer-Encoding"))) {
		p->enc = starts(v, "base64") ? E_B64 : starts(v, "quoted-printable") ? E_QP : E_NONE;
		free(v);
	}
	if (depth >= MAX_DEPTH)
		return p;
	if (!strcmp(p->type, "message/rfc822") && p->enc == E_NONE) {
		p->child = parse(p->body, p->len, depth + 1, count, "text/plain");
	} else if (starts(p->type, "multipart/") && p->boundary && *p->boundary) {
		size_t k = strlen(p->boundary);
		const char *start = NULL, *line, *next;
		Part **tail = &p->child;
		const char *def = !strcmp(p->type, "multipart/digest") ? "message/rfc822" : "text/plain";

		for (line = p->body; line <= end; line = next) {
			const char *nl = line < end ? memchr(line, '\n', end - line) : NULL;
			bool last = false, hit = (size_t)(end - line) >= k + 2 && line[0] == '-' && line[1] == '-' &&
			    !memcmp(line + 2, p->boundary, k);

			next = nl ? nl + 1 : end + 1;
			if (hit) {
				const char *r = line + 2 + k, *stop = nl ? nl : end;

				last = stop - r >= 2 && r[0] == '-' && r[1] == '-';
				if (last)
					r += 2;
				while (r < stop && (*r == ' ' || *r == '\t' || *r == '\r'))
					r++;
				hit = r == stop;
			}
			if (!hit && nl)
				continue;
			if (start && *count < MAX_PARTS) {
				const char *e = hit ? line : end;

				if (hit && e > start && e[-1] == '\n')
					e--;
				if (hit && e > start && e[-1] == '\r')
					e--;
				*tail = parse(start, e - start, depth + 1, count, def);
				tail = &(*tail)->next;
			}
			if (!hit || last)
				break;
			start = next > end ? end : next;
		}
	}
	return p;
}

Part *mime_parse(const char *raw, size_t n)
{
	int count = 0;

	return parse(raw, n, 0, &count, "text/plain");
}

void mime_free(Part *p)
{
	while (p) {
		Part *next = p->next;

		mime_free(p->child);
		free(p->type);
		free(p->charset);
		free(p->name);
		free(p->boundary);
		free(p->protocol);
		free(p->format);
		free(p);
		p = next;
	}
}

void mime_decode(const Part *p, Buf *out)
{
	if (p->enc == E_B64)
		unb64(out, p->body, p->len);
	else if (p->enc == E_QP)
		unqp(out, p->body, p->len, false);
	else
		add(out, p->body, p->len);
}

/* format=flowed: a line ending in a space goes on in the next one */
static void unflow(Buf *b)
{
	Buf o = {0};
	char *s = b->s, *nl;
	int quote = -1;

	add(&o, "", 0);
	for (; *s; s = nl) {
		int q = 0;
		size_t n;

		nl = s + strcspn(s, "\n");
		n = nl - s;
		if (*nl)
			nl++;
		while (n && *s == '>')
			q++, s++, n--;
		if (n && *s == ' ')
			s++, n--;
		if (quote != q) {
			if (quote >= 0)
				addc(&o, '\n');
			for (int i = 0; i < q; i++)
				addc(&o, '>');
			if (q)
				addc(&o, ' ');
		}
		add(&o, s, n);
		if (n && s[n - 1] == ' ' && !(n == 3 && !memcmp(s, "-- ", 3))) {
			quote = q;
		} else {
			addc(&o, '\n');
			quote = -1;
		}
	}
	bfree(b);
	*b = o;
}

void mime_text(const Part *p, Buf *out)
{
	Buf raw = {0}, u = {0};
	size_t w = 0;

	mime_decode(p, &raw);
	to_utf8(p->charset, raw.s, raw.n, &u);
	for (size_t i = 0; i < u.n; i++)
		if (u.s[i] && u.s[i] != '\r')
			u.s[w++] = u.s[i];
	u.s[u.n = w] = 0;
	if (p->format && !strcasecmp(p->format, "flowed") && !strcmp(p->type, "text/plain"))
		unflow(&u);
	add(out, u.s, u.n);
	bfree(&raw);
	bfree(&u);
}

bool next_addr(const char **pp, char **name, char **email)
{
	const char *p = *pp;
	Buf n = {0}, e = {0};
	bool angle = false, seen = false;
	int comment = 0;

	*name = *email = NULL;
	for (;;) {
		p += strspn(p, " \t\r\n,;");
		if (!*p) {
			*pp = p;
			return false;
		}
		add(&n, "", 0);
		add(&e, "", 0);
		for (; *p; p++) {
			if (comment) {
				if (*p == '\\' && p[1])
					p++;
				else
					comment += *p == '(' ? 1 : *p == ')' ? -1 : 0;
				if (comment)
					addc(&n, *p);
			} else if (*p == '"' && !angle) {
				for (p++; *p && *p != '"'; p++) {
					if (*p == '\\' && p[1])
						p++;
					addc(&n, *p);
				}
				if (!*p)
					break;
			} else if (*p == '(' && !angle) {
				comment = 1;
				if (n.n && n.s[n.n - 1] != ' ')
					addc(&n, ' ');
			} else if (*p == '<') {
				angle = seen = true;
				e.n = 0;
			} else if (*p == '>') {
				angle = false;
			} else if ((*p == ',' || *p == ';') && !angle) {
				break;
			} else if (*p == ':' && !angle && !strchr(n.s, '@')) {
				n.n = 0;        /* "group:" */
				n.s[0] = 0;
			} else {
				addc(angle ? &e : &n, *p);
			}
		}
		if (!seen) {            /* no <>: the word with the @ is the address */
			char *s = trim(n.s), *at = strchr(s, '@');

			if (at) {
				char *a = at, *z = at;

				while (a > s && a[-1] != ' ')
					a--;
				z += strcspn(z, " ");
				e.n = 0;
				add(&e, a, z - a);
				memset(a, ' ', z - a);
			}
		}
		*pp = p;
		if (e.n) {
			*email = sdup(trim(e.s));
			char *d = rfc2047(trim(n.s));
			*name = clean(d);
			free(d);
			set(name, sdup(trim(*name)));
			bfree(&n);
			bfree(&e);
			return true;
		}
		n.n = 0;
		e.n = 0;
		seen = angle = false;
		comment = 0;
		if (!*p) {
			bfree(&n);
			bfree(&e);
			return false;
		}
	}
}

char *addr_text(const char *name, const char *email)
{
	Buf b = {0};

	if (!*name)
		return sdup(email);
	if (!strpbrk(name, ",;:<>@()\"\\"))     /* quotes only where the name would be read as something else */
		return fmt("%s <%s>", name, email);
	addc(&b, '"');
	for (; *name; name++) {
		if (*name == '"' || *name == '\\')
			addc(&b, '\\');
		addc(&b, *name);
	}
	addf(&b, "\" <%s>", email);
	return b.s;
}

/* what may go into RCPT TO:<...> */
bool addr_ok(const char *s)
{
	const char *at = strrchr(s, '@');

	if (!at || at == s || !at[1] || strlen(s) > 254)
		return false;
	for (; *s; s++)
		if (*s <= ' ' || *s > '~' || strchr("<>\"\\(),;:[]", *s) || (*s == '@' && s != at))
			return false;
	return at[1] != '.' && at[1] != '-';
}

time_t parse_date(const char *s)
{
	static const char months[] = "janfebmaraprmayjunjulaugsepoctnovdec";
	struct tm t = {0};
	char mon[4] = "", zone[8] = "";
	const char *c = strchr(s, ','), *m;
	int off = 0, n;

	if (c)
		s = c + 1;
	n = sscanf(s, " %2d %3s %4d %2d:%2d:%2d %7s", &t.tm_mday, mon, &t.tm_year, &t.tm_hour, &t.tm_min, &t.tm_sec, zone);
	if (n == 5) {   /* no seconds */
		t.tm_sec = 0;
		sscanf(s, " %*d %*s %*d %*d:%*d %7s", zone);
	}
	if (n < 5 || strlen(mon) != 3)
		return 0;
	for (int i = 0; mon[i]; i++)
		mon[i] = tolower((unsigned char)mon[i]);
	if (!(m = strstr(months, mon)) || (m - months) % 3)
		return 0;
	t.tm_mon = (m - months) / 3;
	if (t.tm_year < 100)
		t.tm_year += t.tm_year < 70 ? 2000 : 1900;
	t.tm_year -= 1900;
	if ((*zone == '+' || *zone == '-') && sscanf(zone + 1, "%4d", &off) == 1)
		off = (off / 100 * 60 + off % 100) * (*zone == '-' ? -60 : 60);
	else if (*zone == 'E' || *zone == 'C' || *zone == 'M' || *zone == 'P')
		off = -3600 * ((*zone == 'E' ? 5 : *zone == 'C' ? 6 : *zone == 'M' ? 7 : 8) - (zone[1] == 'D'));
	return timegm(&t) - off;
}

void msg_headers(Msg *m, const char *h, size_t n)
{
	char *v, *irt;

	set(&m->from, hdr_get(h, n, "From"));
	set(&m->to, hdr_get(h, n, "To"));
	set(&m->cc, hdr_get(h, n, "Cc"));
	if (!m->from)
		m->from = sdup("");
	set(&m->subject, hdr_text(h, n, "Subject"));
	v = hdr_get(h, n, "Message-ID");
	if (v) {
		char *a = strchr(v, '<'), *z = a ? strchr(a, '>') : NULL;

		set(&m->id, z ? sndup(a, z - a + 1) : NULL);
		free(v);
	}
	v = hdr_get(h, n, "References");
	irt = hdr_get(h, n, "In-Reply-To");
	set(&m->refs, fmt("%s %s", irt && !(v && strstr(v, irt)) ? irt : "", v ? v : ""));
	if (irt && v && !strstr(v, irt))        /* the direct parent goes last */
		set(&m->refs, fmt("%s %s", v, irt));
	free(v);
	free(irt);
	if ((v = hdr_get(h, n, "Content-Type"))) {
		m->encrypted = starts(v, "multipart/encrypted");
		m->attach = starts(v, "multipart/mixed");
		free(v);
	}
}

void msg_free(Msg *m)
{
	if (!m)
		return;
	free(m->from);
	free(m->to);
	free(m->cc);
	free(m->subject);
	free(m->id);
	free(m->refs);
	free(m->raw);
	free(m);
}

/* ---- writing ---- */

/* Quoted-printable that survives relays unchanged, so signatures stay valid. */
void qp(Buf *out, const char *s, size_t n)
{
	int col = 0;

	for (size_t i = 0; i < n; i++) {
		unsigned char c = s[i];
		bool eol = i + 1 == n || s[i + 1] == '\n' || (s[i + 1] == '\r' && i + 2 < n && s[i + 2] == '\n');
		bool code = c == '=' || c > 126 || (c < 32 && c != '\t') || ((c == ' ' || c == '\t') && eol) ||
		    (!col && (c == '.' || (c == 'F' && n - i > 4 && !memcmp(s + i, "From ", 5))));

		if (c == '\r' && i + 1 < n && s[i + 1] == '\n')
			continue;
		if (c == '\n') {
			adds(out, "\r\n");
			col = 0;
			continue;
		}
		if (col + (code ? 3 : 1) > 75) {
			adds(out, "=\r\n");
			col = 0;
		}
		if (code)
			addf(out, "=%02X", c);
		else
			addc(out, c);
		col += code ? 3 : 1;
	}
}

static bool ascii(const char *s)
{
	for (; *s; s++)
		if (*s < ' ' || *s > '~')
			return false;
	return true;
}

/* one value, as encoded words when it needs them */
static void word(Buf *b, const char *s)
{
	const char *end = s + strlen(s);
	uint32_t c;

	if (ascii(s) && !strstr(s, "=?")) {
		adds(b, s);
		return;
	}
	for (bool first = true; s < end; first = false) {
		const char *p = s;

		while (p < end) {
			int k = utf8(p, end, &c);

			if (p + k - s > 42)
				break;
			p += k;
		}
		adds(b, first ? "=?utf-8?B?" : "\r\n =?utf-8?B?");
		b64(b, s, p - s, 0);
		adds(b, "?=");
		s = p;
	}
}

void put_header(Buf *b, const char *name, const char *value)
{
	char *v = clean(value);         /* no line break can get in */

	addf(b, "%s: ", name);
	if (ascii(v) && !strstr(v, "=?")) {
		size_t col = strlen(name) + 2;

		for (char *w = v; *w;) {        /* fold at spaces */
			size_t n = strcspn(w + 1, " ") + 1;

			if (col + n > 76 && col > strlen(name) + 2 && *w == ' ') {
				adds(b, "\r\n");
				col = 0;
			}
			add(b, w, n);
			col += n;
			w += n;
		}
	} else {
		word(b, v);
	}
	adds(b, "\r\n");
	free(v);
}

void put_addrs(Buf *b, const char *name, const char *list)
{
	char *n, *e;
	bool any = false;

	while (next_addr(&list, &n, &e)) {
		addf(b, any ? ",\r\n " : "%s: ", name);
		any = true;
		if (*n) {
			if (!ascii(n)) {
				word(b, n);
			} else {
				addc(b, '"');
				for (char *c = n; *c; c++) {
					if (*c == '"' || *c == '\\')
						addc(b, '\\');
					addc(b, *c);
				}
				addc(b, '"');
			}
			addf(b, " <%s>", e);
		} else {
			adds(b, e);
		}
		free(n);
		free(e);
	}
	if (any)
		adds(b, "\r\n");
}
