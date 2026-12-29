/* LD_PRELOAD: writes down every name looked up and every address connected to */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>

static void note(const char *k, const char *v)
{
	FILE *f = getenv("NETLOG") ? fopen(getenv("NETLOG"), "ae") : NULL;

	if (f) {
		fprintf(f, "%s %s\n", k, v);
		fclose(f);
	}
}

int getaddrinfo(const char *h, const char *s, const struct addrinfo *a, struct addrinfo **r)
{
	int (*real)(const char *, const char *, const struct addrinfo *, struct addrinfo **) = dlsym(RTLD_NEXT, "getaddrinfo");

	note("lookup", h);
	return real(h, s, a, r);
}

int connect(int fd, const struct sockaddr *a, socklen_t n)
{
	int (*real)(int, const struct sockaddr *, socklen_t) = dlsym(RTLD_NEXT, "connect");
	char b[64] = "", *to;
	struct sockaddr_in in;

	/* the usual ports of Tor and i2p lead to the stand-ins, never to the real ones on this machine */
	if (a->sa_family == AF_INET && (in = *(struct sockaddr_in *)a, in.sin_port == htons(9050) || in.sin_port == htons(7656))) {
		if (!(to = getenv(in.sin_port == htons(9050) ? "TORPORT" : "SAMPORT")))
			to = "1";
		in.sin_port = htons(atoi(to));
		a = (struct sockaddr *)&in;
	}

	if (a->sa_family == AF_INET)
		note("connect", inet_ntop(AF_INET, &((struct sockaddr_in *)a)->sin_addr, b, sizeof b));
	else if (a->sa_family == AF_INET6)
		note("connect", inet_ntop(AF_INET6, &((struct sockaddr_in6 *)a)->sin6_addr, b, sizeof b));
	return real(fd, a, n);
}
