/* OpenPGP through the gpg program. gpg never goes online by itself here: that would
 * tell a key server whose mail is being read, and on the open internet. */
#include <ctype.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "epistle.h"

void (*tty_leave)(void), (*tty_back)(void);

static int gpg(const List *extra, const Buf *in, Buf *out, Buf *err, Buf *status, bool secret)
{
	static const char *const base[] = { "gpg", "--batch", "--no-tty", "--status-fd", "3", "--disable-dirmngr",
		"--no-auto-key-locate", "--no-auto-key-retrieve", "--display-charset", "utf-8", "--no-emit-version", "--no-comments" };
	List l = {0};
	int r;

	for (size_t i = 0; i < sizeof base / sizeof *base; i++)
		push(&l, (char *)base[i]);
	for (int i = 0; i < extra->n; i++)
		push(&l, extra->v[i]);
	if (secret && tty_leave)        /* the password window may be drawn on this terminal */
		tty_leave();
	r = run(l.v, in, out, err, 3, status, false);
	if (secret && tty_back)
		tty_back();
	free(l.v);
	return r;
}

static void args(List *l, const char *s)        /* words separated by spaces */
{
	while (*s) {
		size_t n = strcspn(s, " ");

		push(l, sndup(s, n));
		s += n + (s[n] == ' ');
	}
}

/* field i of a "a:b:c" line, unescaped */
static char *colon(const char *l, int i)
{
	Buf b = {0};

	add(&b, "", 0);
	while (i-- && l)
		if ((l = strchr(l, ':')))
			l++;
	for (; l && *l && *l != ':' && *l != '\n'; l++)
		if (*l == '\\' && l[1] == 'x' && isxdigit((unsigned char)l[2]) && isxdigit((unsigned char)l[3])) {
			char h[3] = { l[2], l[3], 0 };

			addc(&b, strtol(h, NULL, 16));
			l += 3;
		} else {
			addc(&b, *l);
		}
	return b.s;
}



static void list(const char *what, bool secret, Buf *out)
{
	List l = {0};

	args(&l, secret ? "--with-colons --list-secret-keys --" : "--with-colons --list-keys --");
	push(&l, sdup(what));
	gpg(&l, NULL, out, NULL, NULL, false);
	lfree(&l);
	add(out, "", 0);
}

static int rank(char t) { return t == 'u' ? 4 : t == 'f' ? 3 : t == 'm' ? 2 : strchr("-qo", t) ? 1 : 0; }

Key pgp_find(const char *address, bool secret)
{
	Buf out = {0};
	char *pat = strchr(address, '@') ? fmt("<%s>", address) : sdup(address);
	Key best = { NULL, 0 };
	int ties = 0;

	list(pat, secret, &out);
	for (const char *p = out.s; *p;) {
		char *cap, *fpr = NULL, valid = 0;
		bool usable;

		if (!starts(p, "pub:") && !starts(p, "sec:")) {
			p = nextline(p);
			continue;
		}
		cap = colon(p, 11);
		usable = strchr(cap, secret ? 'S' : 'E') && !strchr(cap, 'D');
		free(cap);
		for (p = nextline(p); *p && !starts(p, "pub:") && !starts(p, "sec:"); p = nextline(p)) {
			if (starts(p, "fpr:") && !fpr)
				fpr = colon(p, 9);
			if (starts(p, "uid:")) {
				char *u = colon(p, 9), *v = colon(p, 1), *n, *e;
				const char *q = u;

				if ((!strchr(address, '@') || (next_addr(&q, &n, &e) ? !strcasecmp(e, address) : false)) &&
				    rank(*v) > rank(valid))
					valid = *v;
				free(u);
				free(v);
			}
		}
		if (fpr && usable && rank(valid)) {
			ties = rank(valid) == rank(best.trust) ? ties + 1 : rank(valid) > rank(best.trust) ? 0 : ties;
			if (rank(valid) > rank(best.trust)) {
				set(&best.fpr, sdup(fpr));
				best.trust = valid;
			}
		}
		free(fpr);
	}
	/* two unchecked keys for one address: one may be a fake, so neither is taken */
	if (ties && rank(best.trust) < 3) {
		set(&best.fpr, NULL);
		best.trust = '2';
	}
	free(pat);
	bfree(&out);
	return best;
}

void sig_free(Sig *s)
{
	free(s->who);
	free(s->fpr);
	free(s->note);
	free(s->emails);
	*s = (Sig){0};
}

static const char *trustword(char t)
{
	return t == 'f' || t == 'u' ? "key checked" : t == 'm' ? "key partly checked" : t == 'n' ? "KEY NOT TO BE TRUSTED" : "key not checked";
}

static void verdict(const Buf *status, Sig *s)
{
	bool bad = false, damaged = false, missing = false;
	const char *why = NULL;
	char *id = NULL;

	for (const char *p = status->s ? status->s : ""; *p; p = nextline(p)) {
		const char *k = p + 9, *rest;
		size_t n;

		if (!starts(p, "[GNUPG:] "))
			continue;
		n = strcspn(k, " \n");
		rest = k[n] == ' ' ? k + n + 1 : k + n;
#define IS(x) (n == sizeof x - 1 && !memcmp(k, x, n))
		if (IS("BEGIN_DECRYPTION") || IS("ENC_TO")) s->encrypted = true;
		else if (IS("DECRYPTION_OKAY")) s->decrypted = true;
		else if (IS("DECRYPTION_FAILED")) damaged = true;
		else if (IS("NO_SECKEY") && !why) why = "no secret key for this mail";
		else if (IS("NEWSIG")) s->signed_ = true;
		else if (IS("GOODSIG") || IS("BADSIG") || IS("EXPSIG") || IS("EXPKEYSIG") || IS("REVKEYSIG")) {
			const char *name = rest + strcspn(rest, " \n");
			char *t = sndup(name, strcspn(name, "\n"));

			s->signed_ = true;
			set(&s->who, clean(trim(t)));
			free(t);
			if (IS("GOODSIG")) s->good = true;
			else bad = true;
			why = IS("BADSIG") ? "BAD SIGNATURE, the text was changed. Claims to be" : IS("EXPSIG") ? "signature expired," :
			    IS("EXPKEYSIG") ? "signed with an expired key," : IS("REVKEYSIG") ? "signed with a REVOKED key," : why;
		} else if (IS("ERRSIG")) {
			s->signed_ = true;
			bad = missing = true;
			set(&id, sndup(rest, strcspn(rest, " \n")));
		} else if (IS("VALIDSIG")) {
			char *l = sndup(rest, strcspn(rest, "\n")), *save, *f = strtok_r(l, " ", &save), *last = f;

			for (int i = 0; f; f = strtok_r(NULL, " ", &save), i++) {
				last = f;
				if (i == 7)
					s->hash = atoi(f);
			}
			set(&s->fpr, sdup(last));       /* of the main key */
			free(l);
		} else if (starts(k, "TRUST_")) {
			s->trust = IS("TRUST_ULTIMATE") || IS("TRUST_FULLY") ? 'f' : IS("TRUST_MARGINAL") ? 'm' : IS("TRUST_NEVER") ? 'n' : 'u';
		}
#undef IS
	}
	if (damaged)
		s->decrypted = false;
	if (bad || !s->fpr)
		s->good = false;
	if (s->good) {
		Buf out = {0}, em = {0};

		add(&em, "", 0);
		list(s->fpr, false, &out);
		for (const char *p = out.s; *p; p = nextline(p))
			if (starts(p, "uid:")) {
				char *u = colon(p, 9), *v = colon(p, 1), *n, *e;
				const char *q = u;

				if (!strchr("rei", *v ? *v : '-') && next_addr(&q, &n, &e)) {
					addf(&em, "%s\n", e);
					free(n);
					free(e);
				}
				free(u);
				free(v);
			}
		s->emails = em.s;
		bfree(&out);
		s->note = fmt("good signature, %s (%s)", s->who, trustword(s->trust));
	} else if (s->signed_) {
		s->note = missing ? fmt("signed, but the key %s is not here", id ? id : "") :
		    fmt("%s %s", why ? why : "signature could not be checked,", s->who ? s->who : "");
	} else if (s->encrypted && !s->decrypted) {
		s->note = sdup(why ? why : "could not be decrypted");
	}
	free(id);
}

bool pgp_decrypt(const Buf *in, Buf *out, Sig *s)
{
	Buf status = {0}, err = {0};
	List l = {0};

	args(&l, "--decrypt");
	gpg(&l, in, out, &err, &status, true);
	lfree(&l);
	verdict(&status, s);
	if (!s->encrypted && s->signed_)        /* clear-signed text */
		s->decrypted = s->good || s->fpr || out->n;
	else if (!s->encrypted && !s->note)
		s->note = sdup("not a PGP message, or a damaged one");
	/* gpg may hand out text that failed its integrity check: never show that */
	if (!s->decrypted)
		out->n = 0;
	add(out, "", 0);
	bfree(&status);
	bfree(&err);
	return s->decrypted;
}

bool pgp_verify(const Buf *text, const Buf *sig, Sig *s)
{
	Buf status = {0}, err = {0}, out = {0};
	char *p = tmppath(".sig");
	List l = {0};

	if (writefile(p, sig->s, sig->n, false)) {
		args(&l, "--verify --");
		push(&l, sdup(p));
		push(&l, sdup("-"));
		gpg(&l, text, &out, &err, &status, false);
		lfree(&l);
	}
	unlink(p);
	free(p);
	verdict(&status, s);
	if (!s->note)
		s->note = sdup("signature could not be read");
	s->signed_ = true;
	bfree(&status);
	bfree(&err);
	bfree(&out);
	return s->good;
}

/* what gpg said last, for the status line */
static char *complaint(const Buf *err)
{
	const char *best = "gpg did not run";

	for (const char *p = err->s ? err->s : ""; *p; p = nextline(p))
		if (starts(p, "gpg: "))
			best = p + 5;
	char *t = sndup(best, strcspn(best, "\n")), *r = clean(t);

	free(t);
	return r;
}

bool pgp_sign(const Buf *in, const char *key, Buf *out, char **micalg, char **err)
{
	static const char *const names[] = { [1] = "md5", [2] = "sha1", [3] = "ripemd160", [8] = "sha256", [9] = "sha384",
		[10] = "sha512", [11] = "sha224", [12] = "sha3-256", [14] = "sha3-512" };
	Buf status = {0}, e = {0};
	List l = {0};
	const char *p;
	int h = 0, r;

	args(&l, "--armor --detach-sign --local-user");
	push(&l, sdup(key));
	r = gpg(&l, in, out, &e, &status, true);
	lfree(&l);
	if (status.s && (p = strstr(status.s, "SIG_CREATED ")))
		sscanf(p, "SIG_CREATED %*s %*s %d", &h);
	if (h < 0 || h >= (int)(sizeof names / sizeof *names) || !names[h])
		h = 0;
	if (!r && out->n && h)
		*micalg = fmt("pgp-%s", names[h]);
	else
		*err = complaint(&e);
	bfree(&status);
	bfree(&e);
	return !*err;
}

bool pgp_encrypt(const Buf *in, const char *signkey, const List *to, const List *hidden, Buf *out, char **err)
{
	Buf status = {0}, e = {0};
	List l = {0};
	int r;

	/* the keys were chosen by fingerprint and shown, so gpg need not ask about them */
	args(&l, "--armor --encrypt --trust-model always");
	for (int i = 0; i < to->n; i++) {
		push(&l, sdup("--recipient"));
		push(&l, sdup(to->v[i]));
	}
	for (int i = 0; i < hidden->n; i++) {
		push(&l, sdup("--hidden-recipient"));
		push(&l, sdup(hidden->v[i]));
	}
	if (signkey) {
		args(&l, "--sign --local-user");
		push(&l, sdup(signkey));
	}
	r = gpg(&l, in, out, &e, &status, signkey != NULL);
	lfree(&l);
	if (r || !out->n || !status.s || !strstr(status.s, "END_ENCRYPTION"))
		*err = complaint(&e);
	bfree(&status);
	bfree(&e);
	return !*err;
}

bool pgp_import(const Buf *in, const char *only, char **note)
{
	Buf status = {0}, e = {0}, out = {0};
	List l = {0};
	int n = 0, fresh = 0;
	char *fpr = NULL;

	args(&l, "--import-options import-clean --import");
	if (only && addr_ok(only)) {    /* a server for one address may only give keys for that address */
		push(&l, NULL);
		l.v[l.n - 1] = l.v[l.n - 2];
		l.v[l.n - 2] = fmt("--import-filter=keep-uid=mbox = %s", only);
	}
	gpg(&l, in, &out, &e, &status, false);
	lfree(&l);
	for (const char *p = status.s ? status.s : ""; *p; p = nextline(p))
		if (starts(p, "[GNUPG:] IMPORT_OK ")) {
			const char *f = strchr(p + 19, ' ');

			n++;
			fresh += atoi(p + 19) != 0;
			if (f)
				set(&fpr, sndup(f + 1, strcspn(f + 1, " \n")));
		}
	*note = n ? fmt("%s %s. Compare the fingerprint with its owner before you trust it", fresh ? "Key added:" : "Key was here already:", fpr) :
	    fmt("No key added: %s", e.s && *e.s ? "nothing usable in it" : "gpg did not run");
	free(fpr);
	bfree(&status);
	bfree(&e);
	bfree(&out);
	return n > 0;
}

bool pgp_export(const char *key, Buf *out)
{
	Buf e = {0}, st = {0};
	List l = {0};

	args(&l, "--armor --export-options export-minimal --export");
	push(&l, sdup(key));
	gpg(&l, NULL, out, &e, &st, false);
	lfree(&l);
	bfree(&e);
	bfree(&st);
	return out->n > 0;
}

bool pgp_lookup(Account *a, const char *address, char **note)
{
	static const char z[] = "ybndrfg8ejkmcpqxot1uwisza345h769";
	const char *at = strrchr(address, '@');
	unsigned char md[20];
	char hash[33] = "", *host, *path, *domain, *local;
	Buf key = {0};
	bool ok;

	if (!at || !addr_ok(address))
		return *note = sdup("not a mail address"), false;
	local = sndup(address, at - address);
	domain = sdup(at + 1);
	for (char *p = local; *p; p++)
		*p = tolower((unsigned char)*p);
	for (char *p = domain; *p; p++)
		*p = tolower((unsigned char)*p);
	EVP_Digest(local, strlen(local), md, NULL, EVP_sha1(), NULL);
	for (int i = 0; i < 32; i++) {
		int bit = i * 5, v = md[bit / 8] << 8 | (bit / 8 + 1 < 20 ? md[bit / 8 + 1] : 0);

		hash[i] = z[v >> (11 - bit % 8) & 31];
	}
	/* the local part goes into a URL */
	Buf q = {0};
	add(&q, "", 0);
	for (const char *p = address; p < at; p++)
		addf(&q, isalnum((unsigned char)*p) || strchr("-._~", *p) ? "%c" : "%%%02X", (unsigned char)*p);
	host = fmt("openpgpkey.%s", domain);
	path = fmt("/.well-known/openpgpkey/%s/hu/%s?l=%s", domain, hash, q.s);
	ok = net_https(a, host, path, &key);
	if (!ok) {
		set(&path, fmt("/.well-known/openpgpkey/hu/%s?l=%s", hash, q.s));
		key.n = 0;
		ok = net_https(a, domain, path, &key);
	}
	if (ok)
		ok = pgp_import(&key, address, note);
	else
		*note = fmt("%s publishes no key for this address (%s)", domain, a->err);
	bfree(&key);
	bfree(&q);
	free(host);
	free(path);
	free(domain);
	free(local);
	return ok;
}
