/* Connections: direct, Tor, i2p, SOCKS5, and TLS on top. An account has one
 * route and there is no second try over another one. */
#include <errno.h>
#include <netdb.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "epistle.h"

bool fail(Account *a, const char *f, ...)
{
	va_list ap;

	va_start(ap, f);
	vsnprintf(a->err, sizeof a->err, f, ap);
	va_end(ap);
	return false;
}

static void patience(int fd, int seconds)
{
	struct timeval tv = { .tv_sec = seconds };

	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

static int slow(const Account *a) { return a->route == I2P ? 180 : a->route == DIRECT ? 45 : 120; }

static int tcp(Account *a, const char *host, const char *port)
{
	struct addrinfo hints = { .ai_socktype = SOCK_STREAM }, *res, *p;
	int fd = -1, e, on = 1;

	/* a hidden name handed to DNS would tell the resolver who you write to */
	if (hidden_host(host)) {
		fail(a, "%s needs its own network, set route = tor or i2p", host);
		return -1;
	}
	if ((e = getaddrinfo(host, port, &hints, &res))) {
		fail(a, "%s: %s", host, gai_strerror(e));
		return -1;
	}
	for (p = res; p; p = p->ai_next) {
		if ((fd = socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC, p->ai_protocol)) < 0)
			continue;
		patience(fd, 20);
		if (!connect(fd, p->ai_addr, p->ai_addrlen))
			break;
		e = errno;
		close(fd);
		fd = -1;
	}
	freeaddrinfo(res);
	if (fd < 0)
		fail(a, "%s:%s: %s", host, port, e == EINPROGRESS ? "no answer" : strerror(e));
	else
		setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof on);
	return fd;
}

static bool put(int fd, const void *p, size_t n) { return send(fd, p, n, MSG_NOSIGNAL) == (ssize_t)n; }
static bool get(int fd, void *p, size_t n) { return recv(fd, p, n, MSG_WAITALL) == (ssize_t)n; }

/* splits host:port, both must be there */
static bool hostport(const char *s, char *host, size_t n, const char **port)
{
	const char *c = strrchr(s, ':');

	if (!c || !c[1] || (size_t)(c - s) >= n)
		return false;
	memcpy(host, s, c - s);
	host[c - s] = 0;
	*port = c + 1;
	return true;
}

static int socks(Account *a, const char *host, const char *port)
{
	static const char *const why[] = { "", "general failure", "not allowed", "network unreachable",
		"host unreachable", "refused by the server", "timed out", "", "" };
	const char *proxy = a->proxy ? a->proxy : a->route == TOR ? "127.0.0.1:9050" : "127.0.0.1:1080", *pp;
	unsigned char b[600];
	size_t n = strlen(host);
	int fd, tor = a->route == TOR, num = atoi(port);
	char ph[256];

	if (n > 255 || num < 1 || num > 65535 || !hostport(proxy, ph, sizeof ph, &pp)) {
		fail(a, "bad host, port or proxy");
		return -1;
	}
	if ((fd = tcp(a, ph, pp)) < 0) {
		fail(a, tor ? "Tor is not running at %s. Nothing was sent another way" : "no proxy at %s", proxy);
		return -1;
	}
	patience(fd, slow(a));
	b[0] = 5, b[1] = 1, b[2] = tor ? 2 : 0;
	if (!put(fd, b, 3) || !get(fd, b, 2) || b[0] != 5 || b[1] != (tor ? 2 : 0))
		goto bad;
	if (tor) {      /* a name of its own gives every account a circuit of its own */
		int k = snprintf((char *)b, sizeof b, "\1%c%s\1x", (int)strlen(a->circuit), a->circuit);

		if (!put(fd, b, k) || !get(fd, b, 2) || b[1])
			goto bad;
	}
	memcpy(b, "\5\1\0\3", 4);
	b[4] = n;
	memcpy(b + 5, host, n);
	b[5 + n] = num >> 8;
	b[6 + n] = num & 255;
	if (!put(fd, b, 7 + n) || !get(fd, b, 5))
		goto bad;
	if (b[1]) {
		fail(a, "%s over %s: %s", host, tor ? "Tor" : "the proxy", b[1] < 9 ? why[b[1]] :
		    b[1] == 0xf0 ? "this onion address was not found" : b[1] == 0xf4 ? "this onion address needs a key" :
		    b[1] == 0xf6 ? "bad onion address" : "not reachable");
		close(fd);
		return -1;
	}
	n = b[3] == 1 ? 5 : b[3] == 4 ? 17 : b[4] + 2;
	if (get(fd, b, n))
		return fd;
bad:
	fail(a, "%s answered in a way that is not SOCKS5", proxy);
	close(fd);
	return -1;
}

/* one SAM command; the reply is read byte by byte so nothing of the stream is lost */
static bool ask(int fd, const char *cmd, char *reply, size_t size)
{
	size_t n = 0;

	*reply = 0;
	if (!put(fd, cmd, strlen(cmd)))
		return false;
	while (n < size - 1 && get(fd, reply + n, 1) && reply[n] != '\n')
		n++;
	reply[n] = 0;
	return strstr(reply, " RESULT=OK") != NULL;
}

static int sam_open(Account *a, char *reply, size_t size)
{
	const char *sam = a->proxy ? a->proxy : "127.0.0.1:7656", *port;
	char host[256];
	int fd;

	if (!hostport(sam, host, sizeof host, &port) || (fd = tcp(a, host, port)) < 0) {
		fail(a, "no i2p router with SAM at %s. Nothing was sent another way", sam);
		return -1;
	}
	patience(fd, slow(a));
	if (ask(fd, "HELLO VERSION MIN=3.1 MAX=3.3\n", reply, size))
		return fd;
	fail(a, "the i2p router refused SAM");
	close(fd);
	return -1;
}

static int sam(Account *a, const char *host, const char *port)
{
	char cmd[2048], reply[4096], *dest;
	bool fresh = a->sam < 0, ok;
	int fd;

	if (host[strcspn(host, " \t\r\n=\"")])
		return fail(a, "bad host name"), -1;
	if (fresh) {    /* a throwaway address per account, so a server cannot link two accounts */
		if ((fd = sam_open(a, reply, sizeof reply)) < 0)
			return -1;
		snprintf(cmd, sizeof cmd, "SESSION CREATE STYLE=STREAM ID=%s DESTINATION=TRANSIENT "
		    "SIGNATURE_TYPE=7 i2cp.leaseSetEncType=6,4 inbound.quantity=2 outbound.quantity=2\n", a->circuit);
		if (!ask(fd, cmd, reply, sizeof reply)) {
			close(fd);
			return fail(a, "the i2p router made no tunnel: %.80s", clean(reply)), -1;
		}
		a->sam = fd;
	}
	snprintf(cmd, sizeof cmd, "NAMING LOOKUP NAME=%s\n", host);
	for (int tries = 0;; tries++) {
		if ((fd = sam_open(a, reply, sizeof reply)) < 0)
			return -1;
		ok = ask(fd, cmd, reply, sizeof reply);
		close(fd);
		if (ok)
			break;
		if (tries == 4)
			return fail(a, "%s is not in the i2p address book", host), -1;
		sleep(4);
	}
	if (!(dest = strstr(reply, " VALUE=")))
		return fail(a, "bad answer from the i2p router"), -1;
	dest += 7;
	dest[strcspn(dest, " \r")] = 0;
	if (snprintf(cmd, sizeof cmd, "STREAM CONNECT ID=%s DESTINATION=%s SILENT=false TO_PORT=%d\n",
	    a->circuit, dest, atoi(port)) >= (int)sizeof cmd)
		return fail(a, "i2p address too long"), -1;
	if ((fd = sam_open(a, reply, sizeof reply)) < 0)
		return -1;
	if (ask(fd, cmd, reply, sizeof reply))
		return fd;
	close(fd);
	if (strstr(reply, "INVALID_ID")) {      /* the router was restarted */
		close(a->sam);
		a->sam = -1;
		if (!fresh)
			return sam(a, host, port);
	}
	return fail(a, "%s does not answer over i2p%s", host,
	    fresh ? ", new tunnels need a minute or two" : ""), -1;
}

static SSL_CTX *ctx;
static pthread_once_t once = PTHREAD_ONCE_INIT;

static void tls_init(void)
{
	if (!(ctx = SSL_CTX_new(TLS_client_method())))
		abort();
	SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
	SSL_CTX_set_default_verify_paths(ctx);
	SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
	SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET);     /* a ticket would link two circuits */
}

/* Lets the handshake finish so the fingerprint can be shown, and keeps the first
 * problem. net_tls refuses the link before a single byte of ours goes over it. */
static int note(int ok, X509_STORE_CTX *x)
{
	SSL *ssl = X509_STORE_CTX_get_ex_data(x, SSL_get_ex_data_X509_STORE_CTX_idx());
	int *e = SSL_get_app_data(ssl);

	if (!ok && !*e)
		*e = X509_STORE_CTX_get_error(x);
	return 1;
}

bool net_tls(Conn *c, const char *host)
{
	unsigned char md[32];
	unsigned len = 0;
	int bad = 0;
	char hex[65];
	X509 *cert;

	/* anything already received was not protected and may be planted */
	if (c->pos != c->len)
		return fail(c->a, "%s sent data before encryption began, hung up", host);
	pthread_once(&once, tls_init);
	c->ssl = SSL_new(ctx);
	SSL_set_fd(c->ssl, c->fd);
	if (!loopback(host))
		SSL_set_tlsext_host_name(c->ssl, host);
	if (!SSL_set1_host(c->ssl, host))
		return fail(c->a, "bad host name");
	SSL_set_app_data(c->ssl, &bad);
	SSL_set_verify(c->ssl, SSL_VERIFY_PEER, note);
	ERR_clear_error();
	if (SSL_connect(c->ssl) != 1) {
		const char *why = ERR_reason_error_string(ERR_peek_error());

		return fail(c->a, "%s: no encrypted connection (%s)", host, why ? why : "hung up");
	}
	SSL_set_app_data(c->ssl, NULL);
	cert = SSL_get0_peer_certificate(c->ssl);
	if (!cert || !X509_digest(cert, EVP_sha256(), md, &len) || len != 32)
		return fail(c->a, "%s showed no certificate", host);
	for (int i = 0; i < 32; i++)
		sprintf(hex + i * 2, "%02x", md[i]);
	for (int i = 0; i < c->a->pins.n; i++)
		if (!strcasecmp(c->a->pins.v[i], hex))
			return true;
	if (c->a->pins.n)
		return fail(c->a, "%s: certificate is not the pinned one, it is %s", host, hex);
	if (!bad)
		bad = SSL_get_verify_result(c->ssl);
	if (bad) {
		strcpy(c->a->cert, hex);
		return fail(c->a, "%s: %s. If you know it is yours: pin = %s", host, X509_verify_cert_error_string(bad), hex);
	}
	return true;
}

Conn *net_open(Account *a, const Server *s)
{
	Conn *c;
	int fd;

	/* a program on this machine, such as Proton Bridge, is reached without the network */
	fd = loopback(s->host) || a->route == DIRECT ? tcp(a, s->host, s->port) :
	    a->route == I2P ? sam(a, s->host, s->port) : socks(a, s->host, s->port);
	if (fd < 0)
		return NULL;
	patience(fd, slow(a));
	c = grow(NULL, sizeof *c);
	*c = (Conn){ .fd = fd, .a = a };
	if (s->tls == TLS && !net_tls(c, s->host)) {
		net_close(c);
		return NULL;
	}
	return c;
}

bool net_secret_ok(Conn *c, const Server *s)
{
	if (!c->a->pass || !*c->a->pass)        /* the server would call it a wrong password */
		return fail(c->a, "no password was entered, so none was sent");
	if (c->ssl || hidden_host(s->host) || loopback(s->host))
		return true;
	return fail(c->a, "%s: no encryption, so the password was not sent", s->host);
}

void net_close(Conn *c)
{
	if (!c)
		return;
	if (c->ssl) {
		if (SSL_is_init_finished(c->ssl))
			SSL_shutdown(c->ssl);
		SSL_free(c->ssl);
	}
	close(c->fd);
	OPENSSL_cleanse(c, sizeof *c);
	free(c);
}

static bool more(Conn *c)
{
	ssize_t n;

	ERR_clear_error();
	do
		n = c->ssl ? SSL_read(c->ssl, c->buf, sizeof c->buf) : recv(c->fd, c->buf, sizeof c->buf, 0);
	while (n < 0 && !c->ssl && errno == EINTR);
	c->pos = 0;
	c->len = n > 0 ? n : 0;
	return n > 0 || fail(c->a, "connection lost");
}

bool net_line(Conn *c, Buf *out)
{
	out->n = 0;
	add(out, "", 0);
	for (;;) {
		char *p, *nl;
		size_t n;

		if (c->pos == c->len && !more(c))
			return false;
		p = c->buf + c->pos;
		nl = memchr(p, '\n', c->len - c->pos);
		n = nl ? (size_t)(nl - p) : c->len - c->pos;
		add(out, p, n);
		c->pos += n + !!nl;
		if (nl) {
			if (out->n && out->s[out->n - 1] == '\r')
				out->s[--out->n] = 0;
			return true;
		}
		if (out->n > MAX_MAIL / 4)
			return fail(c->a, "the server sent an endless line");
	}
}

bool net_read(Conn *c, Buf *out, size_t n)
{
	while (n) {
		size_t k;

		if (c->pos == c->len && !more(c))
			return false;
		k = c->len - c->pos < n ? c->len - c->pos : n;
		add(out, c->buf + c->pos, k);
		c->pos += k;
		n -= k;
	}
	return true;
}

bool net_write(Conn *c, const void *p, size_t n)
{
	const char *s = p;

	ERR_clear_error();
	while (n) {
		int want = n > 65536 ? 65536 : n;
		ssize_t k = c->ssl ? SSL_write(c->ssl, s, want) : send(c->fd, s, want, MSG_NOSIGNAL);

		if (k < 0 && !c->ssl && errno == EINTR)
			continue;
		if (k <= 0)
			return fail(c->a, "connection lost");
		s += k;
		n -= k;
	}
	return true;
}

bool net_put(Conn *c, const char *f, ...)
{
	va_list ap;
	char *s;
	bool ok;
	int n;

	va_start(ap, f);
	n = vasprintf(&s, f, ap);
	va_end(ap);
	if (n < 0)
		abort();
	ok = net_write(c, s, n);
	OPENSSL_cleanse(s, n);
	free(s);
	return ok;
}

int net_wait(Conn *c, int fd, int seconds)
{
	struct pollfd w[2] = { { fd, POLLIN, 0 }, { c ? c->fd : -1, POLLIN, 0 } };
	int n;

	if (c && (c->pos < c->len || (c->ssl && SSL_pending(c->ssl))))
		return 2;
	while ((n = poll(w, 2, seconds * 1000)) < 0 && errno == EINTR)
		;
	return n <= 0 ? 0 : w[0].revents ? 1 : 2;
}

bool net_https(Account *a, const char *host, const char *path, Buf *out)
{
	Server s = { (char *)host, "443", TLS };
	Buf line = {0};
	bool ok = false;
	List pins = a->pins;
	Conn *c;

	a->pins = (List){0};    /* pins are for the mail server */
	c = net_open(a, &s);
	a->pins = pins;
	if (!c)
		return false;
	if (net_put(c, "GET %s HTTP/1.0\r\nHost: %s\r\n\r\n", path, host) && net_line(c, &line)) {
		ok = starts(line.s, "HTTP/1.") && strstr(line.s, " 200");
		if (!ok)
			fail(a, "%s: %.60s", host, clean(line.s));
		while (ok && (ok = net_line(c, &line)) && line.n)
			;
		add(out, "", 0);
		while (ok && out->n < 1 << 20 && more(c))
			add(out, c->buf + c->pos, c->len - c->pos);
	}
	bfree(&line);
	net_close(c);
	return ok;
}
