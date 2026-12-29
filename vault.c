/* Passwords saved on disk, encrypted with a passphrase: scrypt makes the key, AES-256-GCM hides and seals.
 * File: "epistle1", salt 16, nonce 12, encrypted lines "login servers TAB password", seal 16 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include "epistle.h"

enum { MAGIC = 8, SALT = 16, NONCE = 12, SEAL = 16, HEAD = MAGIC + SALT + NONCE };

static char *vault;                     /* the file, once it is open */
static unsigned char key[32], salt[SALT];

static bool make_key(const char *phrase)
{
	return EVP_PBE_scrypt(phrase, strlen(phrase), salt, SALT, 1 << 17, 8, 1, 1 << 28, key, sizeof key) == 1;
}

/* in and out may not overlap; seal is written when enc, else checked */
static bool gcm(bool enc, const unsigned char *head, const void *in, size_t n, void *out, unsigned char *seal)
{
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	unsigned char end[16];
	int k;
	bool ok = c && n < 1 << 20 && EVP_CipherInit_ex(c, EVP_aes_256_gcm(), NULL, key, head + MAGIC + SALT, enc) &&
	    EVP_CipherUpdate(c, NULL, &k, head, HEAD) && EVP_CipherUpdate(c, out, &k, in, n) &&
	    (enc || EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_SET_TAG, SEAL, seal)) && EVP_CipherFinal_ex(c, end, &k) == 1 &&
	    (!enc || EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_GCM_GET_TAG, SEAL, seal));

	EVP_CIPHER_CTX_free(c);
	return ok;
}

static bool ours(const Account *a) { return !a->passcmd && (a->in.host || a->out.host); }

/* a password belongs to a login and its servers: with another server in the configuration it is asked for again */
static char *owner(const Account *a)
{
#define S(x) ((x) ? (x) : "-")
	return fmt("%s %s:%s %s:%s", S(a->user), S(a->in.host), S(a->in.port), S(a->out.host), S(a->out.port));
}

/* gives every account without a password its saved one. 1 fine, 0 wrong passphrase, -1 not such a file */
int vault_open(const char *path, const char *phrase)
{
	Buf f = {0};
	size_t n;
	char *text;
	int r = -1;

	if (!readfile(path, &f) || f.n < HEAD + SEAL || memcmp(f.s, "epistle1", MAGIC)) {
		bfree(&f);
		return r;
	}
	n = f.n - HEAD - SEAL;
	text = grow(NULL, n + 1);
	memcpy(salt, f.s + MAGIC, SALT);
	r = make_key(phrase) && gcm(false, (unsigned char *)f.s, f.s + HEAD, n, text, (unsigned char *)f.s + HEAD + n);
	text[r ? n : 0] = 0;
	for (int i = 0; r && i < naccounts; i++) {
		char *who = owner(accounts[i]);
		size_t w = strlen(who);

		for (char *l = text, *e; ours(accounts[i]) && !accounts[i]->pass && (e = strchr(l, '\n')); l = e + 1)
			if ((size_t)(e - l) > w && !memcmp(l, who, w) && l[w] == '\t')
				set(&accounts[i]->pass, sndup(l + w + 1, e - l - w - 1));
		free(who);
	}
	if (r)
		set(&vault, sdup(path));
	OPENSSL_cleanse(text, n);
	free(text);
	bfree(&f);
	return r;
}

bool vault_new(const char *path, const char *phrase)
{
	if (RAND_bytes(salt, SALT) != 1 || !make_key(phrase))
		return false;
	set(&vault, sdup(path));
	return vault_save();
}

/* writes the passwords of all accounts; false when nothing is open */
bool vault_save(void)
{
	size_t max = 1, n = 0;
	char *text, *tmp;
	unsigned char *f;
	bool ok;

	if (!vault)
		return false;
	for (int i = 0; i < naccounts; i++)
		if (ours(accounts[i]) && accounts[i]->pass) {
			char *who = owner(accounts[i]);

			max += strlen(who) + strlen(accounts[i]->pass) + 2;
			free(who);
		}
	text = grow(NULL, max);                 /* once: growing would leave copies behind */
	for (int i = 0; i < naccounts; i++)
		if (ours(accounts[i]) && accounts[i]->pass) {
			char *who = owner(accounts[i]);

			n += sprintf(text + n, "%s\t%s\n", who, accounts[i]->pass);
			free(who);
		}
	f = grow(NULL, HEAD + n + SEAL);
	memcpy(f, "epistle1", MAGIC);
	memcpy(f + MAGIC, salt, SALT);
	tmp = fmt("%s.new", vault);
	unlink(tmp);
	ok = RAND_bytes(f + MAGIC + SALT, NONCE) == 1 && gcm(true, f, text, n, f + HEAD, f + HEAD + n) &&
	    writefile(tmp, f, HEAD + n + SEAL, true) && !rename(tmp, vault);
	OPENSSL_cleanse(text, max);
	free(text);
	free(tmp);
	free(f);
	return ok;
}
