#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "epistle.h"

Account **accounts;
int naccounts;
List binds;
char *editor, *browser, *copycmd, *downloads, *contacts;

char *home(const char *path)
{
	const char *h = getenv("HOME");

	if (starts(path, "~/")) {
		if (!h)
			h = getpwuid(getuid())->pw_dir;
		return fmt("%s%s", h, path + 1);
	}
	return sdup(path);
}

bool hidden_host(const char *h) { return ends(h, ".onion") || ends(h, ".i2p"); }

bool loopback(const char *h)
{
	return !strcasecmp(h, "localhost") || !strcmp(h, "::1") ||
	    (starts(h, "127.") && !h[strspn(h, "0123456789.")]);
}

/* imaps://host:993, smtp+plain://name.onion:25, maildir:///path */
bool parse_server(const char *url, Server *s, char **scheme, char **path)
{
	const char *p = strstr(url, "://"), *h, *e, *c;
	char *k;
	bool ok = false;

	if (!p)
		return false;
	k = sndup(url, p - url);
	h = p + 3;
	*scheme = NULL;
	*path = NULL;
	s->tls = STARTTLS;
	if (ends(k, "+plain")) {
		s->tls = PLAIN;
		k[strlen(k) - 6] = 0;
	} else if (ends(k, "s")) {
		s->tls = TLS;
		k[strlen(k) - 1] = 0;
	}
	if (!strcmp(k, "maildir")) {
		*path = home(h);
		*scheme = k;
		return **path == '/';
	}
	if (*h == '[' && (e = strchr(h, ']'))) {
		s->host = sndup(h + 1, e - h - 1);
		c = e[1] == ':' ? e + 1 : NULL;
	} else {
		e = h + strcspn(h, ":/");
		s->host = sndup(h, e - h);
		c = *e == ':' ? e : NULL;
	}
	if (c)
		s->port = sndup(c + 1, strspn(c + 1, "0123456789"));
	else
		s->port = sdup(!strcmp(k, "imap") ? s->tls == TLS ? "993" : "143" :
		    !strcmp(k, "pop3") ? s->tls == TLS ? "995" : "110" :
		    s->tls == TLS ? "465" : s->tls == PLAIN ? "25" : "587");
	ok = (!strcmp(k, "imap") || !strcmp(k, "pop3") || !strcmp(k, "smtp")) && *s->host && *s->port &&
	    !s->host[strspn(s->host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_:")];
	*scheme = k;
	return ok;
}

static bool yes(const char *v) { return !strcasecmp(v, "yes") || !strcasecmp(v, "true") || !strcmp(v, "1"); }

static void split(List *l, const char *v)
{
	while (*v) {
		size_t n = strcspn(v, ",");
		char *s = sndup(v, n);

		if (*trim(s))
			push(l, sdup(trim(s)));
		free(s);
		v += n + (v[n] == ',');
	}
}

static const char *server_line(Account *a, const char *v, bool out)
{
	char *scheme = NULL, *path = NULL;
	Server *s = out ? &a->out : &a->in;
	const char *why = NULL;

	if (!parse_server(v, s, &scheme, &path) || (!strcmp(scheme, "smtp") != out)) {
		why = out ? "wants smtps://host, smtp://host or smtp+plain://name.onion" :
		    "wants imaps://, imap://, pop3s://, pop3:// or maildir:///folder";
	} else if (path) {
		set(&a->dir, path);
		path = NULL;
	} else {
		if (!strcmp(scheme, "pop3"))
			a->pop = true;
		if (s->tls == PLAIN && !hidden_host(s->host) && !loopback(s->host))
			why = "+plain is only for .onion, .i2p and this machine: elsewhere the password would be readable on the way";
	}
	free(scheme);
	free(path);
	return why;
}

static const char *setting(Account *a, const char *k, const char *v)
{
	static const char *const roles[] = { "", "inbox", "sent", "drafts", "trash", "archive", "junk" };
	static const char *const routes[] = { "direct", "tor", "i2p", "socks" };
	const char *why;

	if (!a) {
		if (!strcmp(k, "editor")) set(&editor, sdup(v));
		else if (!strcmp(k, "browser")) set(&browser, sdup(v));
		else if (!strcmp(k, "copy-cmd")) set(&copycmd, sdup(v));
		else if (!strcmp(k, "downloads")) set(&downloads, home(v));
		else if (!strcmp(k, "bind")) push(&binds, sdup(v));
		else if (!strcmp(k, "contacts")) set(&contacts, home(v));
		else return "is not a setting outside an account";
		return NULL;
	}
	for (int i = 1; i < R_ROLES; i++)
		if (!strcmp(k, roles[i])) {
			set(&a->special[i], sdup(v));
			return NULL;
		}
	if (!strcmp(k, "name")) set(&a->name, sdup(v));
	else if (!strcmp(k, "address")) {
		if (!addr_ok(v))
			return "is not a mail address";
		set(&a->address, sdup(v));
	}
	else if (!strcmp(k, "user")) set(&a->user, sdup(v));
	else if (!strcmp(k, "aliases")) split(&a->aliases, v);
	else if (!strcmp(k, "pin")) split(&a->pins, v);
	else if (!strcmp(k, "in") || !strcmp(k, "out")) {
		if ((why = server_line(a, v, *k == 'o')))
			return why;
	}
	else if (!strcmp(k, "route")) {
		for (a->route = 3; a->route >= 0 && strcmp(v, routes[a->route]); a->route--)
			;
		if (a->route < 0)
			return "is one of direct, tor, i2p, socks";
	}
	else if (!strcmp(k, "proxy")) set(&a->proxy, sdup(v));
	else if (!strcmp(k, "password-cmd")) set(&a->passcmd, sdup(v));
	else if (!strcmp(k, "password")) return "is not stored in the clear. Leave it out: epistle asks, and can save it encrypted";
	else if (!strcmp(k, "auth")) {
		if (!(a->oauth = !strcmp(v, "xoauth2")) && strcmp(v, "password"))
			return "is password or xoauth2";
	}
	else if (!strcmp(k, "signature")) set(&a->signature, home(v));
	else if (!strcmp(k, "key")) set(&a->key, sdup(v));
	else if (!strcmp(k, "sign")) a->sign = yes(v);
	else if (!strcmp(k, "encrypt")) a->encrypt = yes(v);
	else if (!strcmp(k, "save-sent")) a->savesent = yes(v);
	else if (!strcmp(k, "mark-read")) a->readmark = yes(v);
	else if (!strcmp(k, "pop-delete")) a->popdelete = yes(v);
	else if (!strcmp(k, "check")) a->check = atoi(v) < 1 ? 1 : atoi(v);
	else return "is not a setting";
	return NULL;
}

/* A hidden address on the wrong route cannot work, and trying would name it to a stranger. */
static const char *check_route(Account *a)
{
	Server *s[2] = { &a->in, &a->out };

	for (int i = 0; i < 2; i++) {
		if (!s[i]->host)
			continue;
		if (a->route < 0)
			a->route = ends(s[i]->host, ".onion") ? TOR : ends(s[i]->host, ".i2p") ? I2P : -1;
	}
	if (a->route < 0)
		a->route = DIRECT;
	for (int i = 0; i < 2; i++) {
		if (!s[i]->host || loopback(s[i]->host))
			continue;
		if (ends(s[i]->host, ".onion") && a->route != TOR && a->route != SOCKS)
			return "has an .onion server, that needs route = tor";
		if (ends(s[i]->host, ".i2p") && a->route != I2P && a->route != SOCKS)
			return "has an .i2p server, that needs route = i2p";
		if (!ends(s[i]->host, ".i2p") && a->route == I2P)
			return "uses route = i2p, which only reaches .i2p servers";
	}
	return NULL;
}

static Account *account(const char *title)
{
	Account *a = grow(NULL, sizeof *a);
	char *id = randhex(16);

	*a = (Account){ .title = sdup(title), .route = -1, .check = 5, .savesent = true,
		.encrypt = true, .readmark = true, .sam = -1 };
	strcpy(a->circuit, id);
	free(id);
	return a;
}

bool config_load(const char *path, char *err, size_t size)
{
	Buf b = {0};
	const char *e;
	bool ok;

	e = getenv("VISUAL");
	editor = sdup(e && *e ? e : (e = getenv("EDITOR")) && *e ? e : "vi");
	downloads = home("~/Downloads");
	contacts = home("~/.config/epistle/contacts");
	if (!readfile(path, &b)) {
		snprintf(err, size, "%s: %s", path, strerror(errno));
		return false;
	}
	ok = config_parse(b.s, path, err, size);
	bfree(&b);
	return ok;
}

bool config_parse(char *text, const char *path, char *err, size_t size)
{
	Account *a = NULL;
	const char *why = NULL;
	char *save, *line;
	int n = 0, was = naccounts;

	for (line = text; line && !why; line = save) {
		char *s, *k, *v;

		if ((save = strchr(line, '\n')))
			*save++ = 0;
		n++;
		s = trim(line);
		if (!*s || *s == '#')
			continue;
		if (*s == '[') {
			s[strcspn(s, "]")] = 0;
			a = account(trim(s + 1));
			accounts = grow(accounts, (naccounts + 1) * sizeof *accounts);
			accounts[naccounts++] = a;
			continue;
		}
		if (!(v = strchr(s, '='))) {
			why = "is not \"setting = value\"";
			snprintf(err, size, "%s, line %d: %.60s %s", path, n, s, why);
			break;
		}
		*v++ = 0;
		k = trim(s);
		if ((why = setting(a, k, trim(v))))
			snprintf(err, size, "%s, line %d: %s %s", path, n, k, why);
	}
	for (int i = was; i < naccounts && !why; i++) {
		a = accounts[i];
		if (!a->address)
			why = "has no address";
		else if (!a->in.host && !a->dir)
			why = "has no in = server";
		else
			why = check_route(a);
		if (why)
			snprintf(err, size, "%s: account [%s] %s", path, a->title, why);
		if (!a->user && a->address)
			a->user = sdup(a->address);
		if (a->pop && !a->dir) {
			char *t = fmt("~/.local/share/epistle/%s", a->title);

			for (char *c = t + 23; *c; c++)
				if (*c == '/' || *c == '.')
					*c = '_';
			a->dir = home(t);
			free(t);
		}
	}
	if (why)
		naccounts = was;
	return !why;
}

/* Settings that are right for a provider, kept here so that nobody has to be asked over the network. */
static const struct { const char *domains, *in, *out, *extra, *hint; } known[] = {
	{ "gmail.com googlemail.com", "imaps://imap.gmail.com", "smtps://smtp.gmail.com", "save-sent = no\n",
	  "Gmail wants an app password: myaccount.google.com/apppasswords" },
	{ "outlook.com hotmail.com live.com msn.com", "imaps://outlook.office365.com", "smtp://smtp-mail.outlook.com",
	  "auth = xoauth2\nsave-sent = no\n",
	  "Outlook takes OAuth tokens only, from a command that prints one (mutt_oauth2.py, oama and pizauth do)" },
	{ "yahoo.com ymail.com", "imaps://imap.mail.yahoo.com", "smtps://smtp.mail.yahoo.com", "", "Yahoo wants an app password" },
	{ "icloud.com me.com mac.com", "imaps://imap.mail.me.com", "smtp://smtp.mail.me.com", "", "iCloud wants an app password" },
	{ "fastmail.com fastmail.fm", "imaps://imap.fastmail.com", "smtps://smtp.fastmail.com", "", "Fastmail wants an app password" },
	{ "proton.me protonmail.com pm.me", "imap://127.0.0.1:1143", "smtp://127.0.0.1:1025", "",
	  "Proton works through Proton Bridge on this machine. Use the password the bridge shows, "
	  "and trust its certificate when asked" },
	{ "gmx.com gmx.net gmx.de", "imaps://imap.gmx.com", "smtps://mail.gmx.com", "", "Turn on IMAP in the GMX settings first" },
	{ "aol.com", "imaps://imap.aol.com", "smtps://smtp.aol.com", "", "AOL wants an app password" },
	{ "zoho.com zohomail.com", "imaps://imap.zoho.com", "smtps://smtp.zoho.com", "", "" },
	{ "disroot.org", "imaps://disroot.org", "smtps://disroot.org", "", "" },
	{ "riseup.net", "imaps://mail.riseup.net", "smtps://mail.riseup.net", "", "" },
	{ "posteo.de posteo.net", "imaps://posteo.de", "smtps://posteo.de", "", "" },
	{ "mailbox.org", "imaps://imap.mailbox.org", "smtps://smtp.mailbox.org", "", "" },
	{ "cock.li cock.lu airmail.cc", "imaps://mail.cock.li", "smtps://mail.cock.li", "", "" },
	{ "mail.i2p i2pmail.org", "pop3+plain://pop.postman.i2p:110", "smtp+plain://smtp.postman.i2p:25", "",
	  "The user name is the part before the @. Accounts are made at hq.postman.i2p" },
	{ "tuta.com tutanota.com tuta.io", NULL, NULL, NULL, "Tuta has no IMAP or SMTP, so no other mail program can use it" },
};

void config_guess(const char *addr, Guess *g)
{
	const char *domain = strrchr(addr, '@');
	bool hidden;

	free(g->user);
	free(g->in);
	free(g->out);
	*g = (Guess){ .extra = "", .hint = "", .user = sdup(addr) };
	domain = domain ? domain + 1 : "";
	for (size_t i = 0; *domain && i < sizeof known / sizeof *known; i++)
		for (const char *p = known[i].domains; *p; p += strcspn(p, " "), p += *p == ' ')
			if (strcspn(p, " ") == strlen(domain) && !strncasecmp(p, domain, strlen(domain))) {
				g->known = true;
				g->hint = known[i].hint;
				if (!known[i].in) {
					g->useless = true;
					break;
				}
				g->in = sdup(known[i].in);
				g->out = sdup(known[i].out);
				g->extra = known[i].extra;
				g->oauth = strstr(g->extra, "xoauth2") != NULL;
			}
	hidden = hidden_host(domain);
	if (!g->in) {
		bool none = g->useless || !strchr(domain, '.');

		g->in = none ? sdup("") : fmt(hidden ? "imap+plain://%s" : "imaps://imap.%s", domain);
		g->out = none ? sdup("") : fmt(hidden ? "smtp+plain://%s" : "smtps://smtp.%s", domain);
	}
	g->route = ends(domain, ".onion") ? TOR : ends(domain, ".i2p") || strstr(g->in, ".i2p:") ? I2P : DIRECT;
	if (strstr(g->in, "postman.i2p"))
		set(&g->user, sndup(addr, strcspn(addr, "@")));
}

bool config_append(const char *path, const char *text)
{
	const char *slash = strrchr(path, '/');
	char *dir = slash ? sndup(path, slash - path) : sdup(".");
	int fd;
	bool ok;

	mkdirs(dir);
	free(dir);
	if ((fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600)) < 0)
		return false;
	ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text) && !fsync(fd);
	return !close(fd) && ok;
}
