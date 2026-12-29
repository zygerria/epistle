/* HTML mail to text. It cannot load anything: there is no code here that could. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "epistle.h"

static const struct { const char *name; uint32_t c; } entities[] = {
	{"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}, {"nbsp", ' '}, {"copy", 0xa9}, {"reg", 0xae},
	{"trade", 0x2122}, {"hellip", 0x2026}, {"mdash", 0x2014}, {"ndash", 0x2013}, {"lsquo", 0x2018}, {"rsquo", 0x2019},
	{"ldquo", 0x201c}, {"rdquo", 0x201d}, {"sbquo", 0x201a}, {"bdquo", 0x201e}, {"laquo", 0xab}, {"raquo", 0xbb},
	{"bull", 0x2022}, {"middot", 0xb7}, {"euro", 0x20ac}, {"pound", 0xa3}, {"yen", 0xa5}, {"cent", 0xa2}, {"sect", 0xa7},
	{"deg", 0xb0}, {"times", 0xd7}, {"plusmn", 0xb1}, {"frac12", 0xbd}, {"larr", 0x2190}, {"rarr", 0x2192},
	{"uarr", 0x2191}, {"darr", 0x2193}, {"check", 0x2713}, {"auml", 0xe4}, {"ouml", 0xf6}, {"uuml", 0xfc},
	{"Auml", 0xc4}, {"Ouml", 0xd6}, {"Uuml", 0xdc}, {"szlig", 0xdf}, {"eacute", 0xe9}, {"egrave", 0xe8}, {"ecirc", 0xea},
	{"agrave", 0xe0}, {"aacute", 0xe1}, {"acirc", 0xe2}, {"aring", 0xe5}, {"aelig", 0xe6}, {"ccedil", 0xe7},
	{"iacute", 0xed}, {"oacute", 0xf3}, {"ocirc", 0xf4}, {"oslash", 0xf8}, {"uacute", 0xfa}, {"ntilde", 0xf1},
	{"zwnj", 0x200c}, {"zwj", 0x200d}, {"shy", 0xad}, {"ensp", ' '}, {"emsp", ' '}, {"thinsp", ' '},
	{"iexcl", 0xa1}, {"iquest", 0xbf}, {"para", 0xb6},
};

static size_t entity(const char *s, const char *end, uint32_t *c)
{
	const char *p = s + 1;
	size_t n;

	if (p < end && *p == '#') {
		char num[12] = "", *stop;
		bool hex = ++p < end && (*p == 'x' || *p == 'X');

		p += hex;
		for (n = 0; p + n < end && n < 8 && isxdigit((unsigned char)p[n]); n++)
			num[n] = p[n];
		*c = strtoul(num, &stop, hex ? 16 : 10);
		if (stop == num)
			return 0;
		p += stop - num;
		return p - s + (p < end && *p == ';');
	}
	for (n = 0; p + n < end && n < 10 && isalnum((unsigned char)p[n]); n++)
		;
	for (size_t i = 0; i < sizeof entities / sizeof *entities; i++)
		if (strlen(entities[i].name) == n && !memcmp(entities[i].name, p, n)) {
			*c = entities[i].c;
			return 1 + n + (p + n < end && p[n] == ';');
		}
	return 0;
}

static void unescape(Buf *b, const char *s, size_t n)
{
	const char *end = s + n;
	uint32_t c;
	size_t k;

	add(b, "", 0);
	while (s < end) {
		if (*s == '&' && (k = entity(s, end, &c))) {
			addu(b, c);
			s += k;
		} else {
			addc(b, *s++);
		}
	}
}

/* value of an attribute inside <...>, NULL when absent */
static char *attr(const char *s, const char *end, const char *name)
{
	while (s < end) {
		const char *k, *v;
		size_t kn, vn;

		while (s < end && (isspace((unsigned char)*s) || *s == '/'))
			s++;
		for (k = s; s < end && !isspace((unsigned char)*s) && *s != '=' && *s != '/'; s++)
			;
		kn = s - k;
		while (s < end && isspace((unsigned char)*s))
			s++;
		v = "";
		vn = 0;
		if (s < end && *s == '=') {
			for (s++; s < end && isspace((unsigned char)*s); s++)
				;
			if (s < end && (*s == '"' || *s == '\'')) {
				char q = *s++;

				for (v = s; s < end && *s != q; s++)
					;
				vn = s - v;
				s += s < end;
			} else {
				for (v = s; s < end && !isspace((unsigned char)*s); s++)
					;
				vn = s - v;
			}
		} else if (!kn) {
			s++;
		}
		if (kn == strlen(name) && !strncasecmp(k, name, kn)) {
			Buf b = {0};

			unescape(&b, v, vn);
			return b.s;
		}
	}
	return NULL;
}

/* host part of a link or of a text that looks like one */
static char *host(const char *s)
{
	const char *p = strstr(s, "://"), *at;
	size_t n;

	p = p ? p + 3 : s;
	n = strcspn(p, "/?# ");
	if ((at = memchr(p, '@', n))) {
		n -= at + 1 - p;
		p = at + 1;
	}
	n = strcspn(p, ":/?# ") < n ? strcspn(p, ":/?# ") : n;
	if (n > 4 && !strncasecmp(p, "www.", 4)) {
		p += 4;
		n -= 4;
	}
	return sndup(p, n);
}

/* the text says one site, the link goes to another */
static bool lies(const char *text, const char *url)
{
	char *t = clean(text), *a = host(trim(t)), *b = host(url), *dot = strrchr(a, '.');
	size_t na = strlen(a), nb = strlen(b);
	bool site = starts(url, "http") && dot && dot > a && strlen(dot) >= 3 && !strchr(trim(t), ' ') &&
	    !strchr(trim(t), '@') && !a[strspn(a, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-")];
	bool same = !strcasecmp(a, b) || (nb > na && b[nb - na - 1] == '.' && !strcasecmp(b + nb - na, a)) ||
	    (na > nb && nb && a[na - nb - 1] == '.' && !strcasecmp(a + na - nb, b));

	free(t);
	free(a);
	free(b);
	return site && !same;
}

typedef struct { Buf *out; int nl, quote, pre; bool space, started; } Out;

static void brk(Out *o, int lines) { if (o->started && o->nl < lines) o->nl = lines; o->space = false; }

static void emit(Out *o, uint32_t c)
{
	if (o->nl || !o->started) {
		for (int i = 0; i < o->nl; i++)
			addc(o->out, '\n');
		for (int i = 0; i < o->quote && i < 10; i++)
			adds(o->out, "> ");
		o->nl = 0;
		o->space = false;
		o->started = true;
	} else if (o->space) {
		addc(o->out, ' ');
	}
	o->space = false;
	addu(o->out, c);
}

static void say(Out *o, const char *s)
{
	const char *end = s + strlen(s);
	uint32_t c;

	while (s < end) {
		s += utf8(s, end, &c);
		if (c == ' ')
			o->space = true;
		else if (printable(c))
			emit(o, c);
	}
}

void html_text(const char *s, size_t n, Buf *out, List *links, int *remote)
{
	const char *end = s + n;
	Out o = { .out = out };
	char skip[16] = "", *href = NULL;
	int depth = 0, list[16], nlist = 0;
	size_t mark = 0;

	add(out, "", 0);
	while (s < end) {
		const char *t, *e;
		char name[16] = "";
		bool close;
		size_t k = 0;
		uint32_t c;

		if (*s != '<' || s + 1 >= end || !(isalpha((unsigned char)s[1]) || strchr("/!?", s[1]))) {
			int used;

			if (*s == '&' && (k = entity(s, end, &c)))
				s += k;
			else {
				used = utf8(s, end, &c);
				s += used;
			}
			if (*skip)
				continue;
			if (o.pre && c == '\n') {
				if (o.started)
					o.nl++;
			} else if (o.pre && (c == ' ' || c == '\t')) {
				emit(&o, ' ');
			} else if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == 0xa0) {
				o.space = o.started && !o.nl;
			} else if (printable(c)) {
				emit(&o, c);
			}
			continue;
		}
		if (end - s >= 4 && !memcmp(s, "<!--", 4)) {
			const char *x = memmem(s + 4, end - s - 4, "-->", 3);

			s = x ? x + 3 : end;
			continue;
		}
		t = s + 1;
		close = *t == '/';
		t += close;
		while (t + k < end && k < sizeof name - 1 && isalnum((unsigned char)t[k])) {
			name[k] = tolower((unsigned char)t[k]);
			k++;
		}
		t += k;
		for (e = t; e < end && *e != '>'; e++)          /* a > inside quotes does not count */
			if ((*e == '"' || *e == '\'') && e > t && (e[-1] == '=' || isspace((unsigned char)e[-1]))) {
				const char *q = memchr(e + 1, *e, end - e - 1);

				if (!q)
					break;
				e = q;
			}
		if (e < end && *e != '>')
			e = memchr(e, '>', end - e) ? (const char *)memchr(e, '>', end - e) : end;
		s = e < end ? e + 1 : end;
		if (*skip) {
			if (!strcmp(name, skip) && !(e > t && e[-1] == '/')) {
				depth += close ? -1 : 1;
				if (depth <= 0)
					*skip = 0;
			}
			continue;
		}
		static const char *const empty[] = { "img", "br", "hr", "input", "meta", "link", "wbr", "col", "area", "base" };
		bool isempty = false;

		for (size_t i = 0; i < sizeof empty / sizeof *empty; i++)
			isempty |= !strcmp(name, empty[i]);
		if (!close && !isempty) {
			char *style = attr(t, e, "style");
			bool hide = !strcmp(name, "head") || !strcmp(name, "template");

			if (style) {
				Buf v = {0};

				add(&v, "", 0);
				for (char *x = style; *x; x++)
					if (!isspace((unsigned char)*x))
						addc(&v, *x);
				hide |= find(v.s, v.n, "display:none") || find(v.s, v.n, "visibility:hidden");
				bfree(&v);
				free(style);
			}
			if (!strcmp(name, "script") || !strcmp(name, "style") || !strcmp(name, "title")) {
				char stop[20];          /* anything goes in there, even half a tag */

				snprintf(stop, sizeof stop, "</%s", name);
				s = find(s, end - s, stop);
				if (!s)
					s = end;
				continue;
			}
			if (hide && !(e > t && e[-1] == '/')) {
				strcpy(skip, name);
				depth = 1;
				continue;
			}
		}
		if (!strcmp(name, "br")) {
			if (o.started)
				o.nl++;
			o.space = false;
		} else if (!strcmp(name, "p") || !strcmp(name, "table") || (name[0] == 'h' && isdigit((unsigned char)name[1]))) {
			brk(&o, 2);
		} else if (!strcmp(name, "div") || !strcmp(name, "tr") || !strcmp(name, "dt") || !strcmp(name, "dd") ||
		    !strcmp(name, "section") || !strcmp(name, "article") || !strcmp(name, "header") || !strcmp(name, "footer")) {
			brk(&o, 1);
		} else if ((!strcmp(name, "td") || !strcmp(name, "th")) && close) {
			o.space = o.started && !o.nl;
		} else if (!strcmp(name, "blockquote")) {
			brk(&o, 1);
			o.quote += close ? -(o.quote > 0) : 1;
		} else if (!strcmp(name, "pre")) {
			brk(&o, 1);
			o.pre += close ? -(o.pre > 0) : 1;
		} else if (!strcmp(name, "ul") || !strcmp(name, "ol")) {
			brk(&o, 1);
			if (close)
				nlist -= nlist > 0;
			else if (nlist < 16)
				list[nlist++] = *name == 'o';
		} else if (!strcmp(name, "li")) {
			brk(&o, 1);
			if (!close) {
				char bullet[24] = "* ";

				for (int i = 1; i < nlist; i++) {
					emit(&o, ' ');
					emit(&o, ' ');
				}
				if (nlist && list[nlist - 1])
					snprintf(bullet, sizeof bullet, "%d. ", list[nlist - 1]++);
				say(&o, bullet);
			}
		} else if (!strcmp(name, "hr")) {
			brk(&o, 1);
			say(&o, "--------");
			brk(&o, 1);
		} else if (!strcmp(name, "img")) {
			char *src = attr(t, e, "src"), *alt = attr(t, e, "alt");

			if (src && (starts(src, "http") || starts(src, "//")))
				++*remote;
			if (alt && *trim(alt))
				say(&o, trim(alt));
			free(src);
			free(alt);
		} else if (!strcmp(name, "a")) {
			if (href) {     /* the number goes after the text */
				char num[16];
				bool lie = lies(out->s + mark, href);

				snprintf(num, sizeof num, lie ? "[%d!]" : "[%d]", links->n + 1);
				say(&o, num);
				if (lie) {
					char *shown = clean(out->s + mark);

					shown[strcspn(shown, "[")] = 0;
					push(links, fmt("%s\n%s", href, trim(shown)));
					free(shown);
				} else {
					push(links, sdup(href));
				}
				set(&href, NULL);
			}
			if (!close) {
				href = attr(t, e, "href");
				if (href && !starts(href, "http://") && !starts(href, "https://") && !starts(href, "mailto:"))
					set(&href, NULL);
				if (href)
					set(&href, clean(href));
				if (o.nl || o.space) {
					bool sp = o.space && !o.nl;

					o.space = false;
					for (; o.nl; o.nl--)
						addc(out, '\n');
					for (int i = 0; i < o.quote && i < 10 && !sp; i++)
						adds(out, "> ");
					if (sp)
						addc(out, ' ');
				}
				mark = out->n;
			}
		}
	}
	free(href);
	addc(out, '\n');
}
