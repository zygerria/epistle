#ifndef EPISTLE_H
#define EPISTLE_H

#include <openssl/ssl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define MAX_MAIL (100u << 20)   /* largest message or server reply we accept */
#define PAGE 200                /* headers loaded at a time */

/* ---- util.c ---- */
typedef struct { char *s; size_t n, cap; } Buf;          /* always NUL terminated */
typedef struct { char **v; int n; } List;                /* v[n] is NULL */

void *grow(void *p, size_t n);
char *sdup(const char *s);
char *sndup(const char *s, size_t n);
char *fmt(const char *f, ...) __attribute__((format(printf, 1, 2)));
void set(char **p, char *val);                           /* free the old, own the new */
void add(Buf *b, const void *p, size_t n);
void adds(Buf *b, const char *s);
void addf(Buf *b, const char *f, ...) __attribute__((format(printf, 2, 3)));
void addc(Buf *b, char c);
void bfree(Buf *b);
void push(List *l, char *s);
void lfree(List *l);
char *trim(char *s);
bool starts(const char *s, const char *prefix);          /* ignores ASCII case */
const char *nextline(const char *s);
bool ends(const char *s, const char *suffix);
const char *find(const char *s, size_t n, const char *needle);  /* ignores ASCII case */
int utf8(const char *s, const char *end, uint32_t *c);   /* bytes used, bad bytes give U+FFFD */
void addu(Buf *b, uint32_t c);
bool printable(uint32_t c);                              /* false for controls and bidi tricks */
char *clean(const char *s);                              /* one safe line of UTF-8 */
void b64(Buf *out, const void *p, size_t n, int wrap);
void unb64(Buf *out, const char *p, size_t n);
char *randhex(int bytes);
bool readfile(const char *path, Buf *out);
bool writefile(const char *path, const void *p, size_t n, bool sync);
bool mkdirs(const char *path);
char *tmppath(const char *suffix);                       /* in a private folder in memory when there is one */
void tmpclean(void);
void spawn(const char *cmd, const char *arg);            /* sh runs cmd with arg as its last word, not waited for */
int run(char *const argv[], const Buf *in, Buf *out, Buf *err, int status_fd, Buf *status, bool tty);

/* ---- accounts ---- */
enum { DIRECT, TOR, I2P, SOCKS };
enum { PLAIN, STARTTLS, TLS };
typedef struct { char *host, *port; int tls; } Server;

enum { SEEN = 1, ANSWERED = 2, FLAGGED = 4, DELETED = 8, DRAFT = 16 };
enum { R_NONE, R_INBOX, R_SENT, R_DRAFTS, R_TRASH, R_ARCHIVE, R_JUNK, R_ROLES };

typedef struct Msg {
	uint32_t uid;
	unsigned flags;
	time_t date;
	size_t size;
	char *from, *to, *cc, *subject, *id, *refs;
	bool encrypted, attach, marked;
	char *raw;              /* the whole message once opened */
	size_t rawlen;
	struct Msg *parent;     /* thread, rebuilt by the screen */
	time_t latest;
	int depth;
} Msg;

typedef struct Folder {
	char *path, *name;      /* name on the server, name on the screen */
	int role, unread, total;
	bool select;
	Msg **m;
	int n, cap;
	bool loaded, busy, again, more;
	unsigned gen;           /* goes up with every change made on the screen */
	uint32_t validity;
	char *query;            /* set for search results */
	struct Folder *found;
	int cur, top;
} Folder;

typedef struct { char *path; int role, unread, total; bool select; } Dir;

typedef struct { Buf b; char *from; List to; } Mail;     /* ready to send */

enum { J_FOLDERS, J_SYNC, J_FETCH, J_FLAG, J_MOVE, J_COPY, J_DELETE, J_SEND, J_SAVE, J_MKDIR, J_RETRY, J_QUIT };
typedef struct Job {
	struct Job *next;
	int type;
	char *folder, *arg;     /* arg: destination or search */
	uint32_t *uid;
	int n, tries;
	uint32_t validity;      /* the numbers in uid mean nothing once this has changed */
	unsigned flags, gen;
	bool on, more;
	Mail *mail;
	void *draft;
} Job;

enum { E_STATE, E_NOTE, E_ERROR, E_FOLDERS, E_LIST, E_BODY, E_CHANGED, E_SENT, E_UNSENT, E_SAVED, E_UNSAVED, E_LOGIN };
typedef struct Event {
	struct Event *next;
	int type;
	struct Account *a;
	char *folder, *text, *query;
	Dir *dirs;
	Msg **m;                /* from == NULL when the screen already has the headers */
	int n, total;
	uint32_t uid, validity;
	unsigned gen;
	bool more;
	Buf body;
	void *draft;
} Event;

struct Conn;
struct Account;
typedef struct {            /* 0 fine, -1 refused, -2 connection lost */
	int (*open)(struct Account *);
	void (*close)(struct Account *);
	int (*folders)(struct Account *, Event *);
	int (*sync)(struct Account *, Job *, Event *);
	int (*fetch)(struct Account *, Job *, Buf *);
	int (*flag)(struct Account *, Job *);
	int (*move)(struct Account *, Job *);           /* also copy and delete */
	int (*append)(struct Account *, const char *folder, const Buf *, unsigned flags);
	int (*mkdir)(struct Account *, const char *);
	int (*wait)(struct Account *, int fd);          /* 1 job waiting, 2 the open folder changed, 3 time to check */
} Backend;

typedef struct Account {
	/* settings */
	char *title, *name, *address, *user, *passcmd, *proxy, *signature, *key;
	char *special[R_ROLES];
	List aliases, pins;
	Server in, out;
	char *dir;              /* maildir */
	int route, check;
	bool pop, popdelete, oauth, savesent, sign, encrypt, readmark;
	/* worker thread only, after start */
	const Backend *be;
	void *state;
	char *pass;
	char err[400];
	char cert[65];          /* the certificate that was not trusted */
	bool changed;           /* the open folder is not what the screen shows any more */
	char circuit[33];       /* keeps this account's Tor or i2p traffic apart */
	int sam;
	/* shared, under lock */
	pthread_mutex_t lock;
	Job *jobs, **tail;
	int wake[2], waiting;
	/* screen thread only */
	Folder **f;
	int nf, cur;
	char *state_text;
	pthread_t thread;
} Account;

extern Account **accounts;
extern int naccounts;
extern List binds;                       /* "key command" */
extern char *editor, *browser, *copycmd, *downloads, *contacts;

/* ---- config.c ---- */
bool config_load(const char *path, char *err, size_t n);
bool config_parse(char *text, const char *path, char *err, size_t n);   /* adds accounts; none when something is wrong */
bool config_append(const char *path, const char *text);
typedef struct {            /* what an address says about its servers */
	char *user, *in, *out;
	const char *extra, *hint;       /* further settings, and what to know before logging in */
	int route;
	bool known, oauth, useless;     /* useless: no mail program can use it */
} Guess;
void config_guess(const char *addr, Guess *g);           /* g is zero or an earlier guess */
bool parse_server(const char *url, Server *s, char **scheme, char **path);
bool hidden_host(const char *host);                      /* .onion or .i2p */
bool loopback(const char *host);
char *home(const char *path);                            /* ~/ expanded */

/* ---- net.c ---- */
typedef struct Conn {
	int fd;
	SSL *ssl;
	Account *a;
	char buf[16384];
	size_t pos, len;
} Conn;
Conn *net_open(Account *a, const Server *s);             /* NULL with a->err set */
bool net_tls(Conn *c, const char *host);
bool net_line(Conn *c, Buf *out);                        /* one line, without CRLF */
bool net_read(Conn *c, Buf *out, size_t n);
bool net_write(Conn *c, const void *p, size_t n);
bool net_put(Conn *c, const char *f, ...) __attribute__((format(printf, 2, 3)));
int net_wait(Conn *c, int fd, int seconds);              /* 0 time out, 1 fd, 2 data */
void net_close(Conn *c);
bool net_secret_ok(Conn *c, const Server *s);            /* may a password go over this link */
bool net_https(Account *a, const char *host, const char *path, Buf *out);
bool fail(Account *a, const char *f, ...) __attribute__((format(printf, 2, 3)));

/* ---- imap.c, maildir.c, smtp.c ---- */
extern const Backend imap_backend, maildir_backend;
int smtp_send(Account *a, const Mail *m);                /* 0 sent, -1 not sent, -2 unknown */
char *sasl_plain(const char *user, const char *pass);
char *sasl_xoauth2(const char *user, const char *token);
char *utf7(const char *s, bool encode);                  /* IMAP folder names */
int guess_role(const char *path);
bool next_term(const char **q, char *field, char **text);      /* from:x s:"y z" is:unread word */
time_t day_start(const char *s);                         /* 2026, 2026-03 or 2026-03-05; 0 for anything else */
int pop_try(Account *a);                                 /* only logs in. 0 fine, -1 refused, -2 connection lost */
int pop_fetch(Account *a);                               /* new messages saved, -1 on error */

/* ---- mime.c ---- */
typedef struct Part {
	char *type, *charset, *name, *boundary, *protocol, *format;
	int enc;
	bool attachment;
	const char *hdr, *body; /* point into the parsed text */
	size_t hdrlen, len;
	struct Part *child, *next;
} Part;
Part *mime_parse(const char *raw, size_t n);
void mime_free(Part *p);
void mime_decode(const Part *p, Buf *out);               /* transfer encoding only */
void mime_text(const Part *p, Buf *out);                 /* UTF-8, LF line ends */
char *hdr_get(const char *hdrs, size_t n, const char *name);   /* unfolded, NULL when absent */
char *hdr_text(const char *hdrs, size_t n, const char *name);  /* decoded and clean, "" when absent */
char *param(const char *value, const char *name);
char *rfc2047(const char *s);
void to_utf8(const char *charset, const char *p, size_t n, Buf *out);
bool next_addr(const char **p, char **name, char **email);     /* free both */
char *addr_text(const char *name, const char *email);  /* Ann <a@x>, which next_addr reads back */
bool addr_ok(const char *email);
time_t parse_date(const char *s);
void msg_headers(Msg *m, const char *hdrs, size_t n);
void msg_free(Msg *m);
void qp(Buf *out, const char *s, size_t n);
void put_header(Buf *b, const char *name, const char *value);  /* encoded and folded */
void put_addrs(Buf *b, const char *name, const char *list);

/* ---- html.c ---- */
void html_text(const char *s, size_t n, Buf *out, List *links, int *remote);

/* ---- pgp.c ---- */
typedef struct {
	bool encrypted, decrypted, signed_, good;
	char *who, *fpr, *note; /* note: the one line to show */
	char trust;             /* f, m, u(nknown), n(ever) */
	int hash;
	char *emails;           /* of the signing key, one per line */
} Sig;
void sig_free(Sig *s);
bool pgp_decrypt(const Buf *in, Buf *out, Sig *s);
bool pgp_verify(const Buf *signed_, const Buf *sig, Sig *s);
typedef struct { char *fpr; char trust; } Key;           /* trust: u and f are checked keys */
Key pgp_find(const char *address, bool secret);          /* fpr NULL when there is no usable key */
bool pgp_sign(const Buf *in, const char *key, Buf *out, char **micalg, char **err);
bool pgp_encrypt(const Buf *in, const char *signkey, const List *to, const List *hidden, Buf *out, char **err);
bool pgp_import(const Buf *in, const char *only, char **note);
bool pgp_export(const char *key, Buf *out);
bool pgp_lookup(Account *a, const char *address, char **note);  /* web key directory, over the account's route */
extern void (*tty_leave)(void), (*tty_back)(void);

/* ---- compose.c ---- */
typedef struct Draft {
	Account *a;
	char *from, *to, *cc, *bcc, *subject, *body, *irt, *refs;
	List att;               /* file paths */
	bool keepmeta;          /* leave photos as they are */
	bool sign, encrypt, secret;     /* secret: quotes something that came encrypted */
	char *oldfolder;        /* the saved draft this came from */
	uint32_t olduid, oldvalidity;
	bool chosen;            /* encrypt was set by hand */
	char *refolder;         /* the message this answers */
	uint32_t reuid, revalidity;
	bool sending;
} Draft;
typedef struct {
	Buf text;               /* safe to show; a line starting with \1 \2 \3 is ours: good, bad, note */
	List links;             /* "url", or "url\nwhat the text claimed" */
	Part **att;
	int natt, remote;
	bool encrypted, partial, html, both, receipt;
	Sig sig;                /* of the whole mail */
	char *from, *to, *cc, *subject, *date, *replyto, *irt, *refs, *bcc, *unsub;
	Part *part[64];         /* what att points into */
	Buf keep[64];
	int nkeep;
} View;
View *view_make(const char *raw, size_t n, bool html);
void view_free(View *v);

char *addrs(const char *list);                           /* names decoded, always with the real address */
void draft_free(Draft *d);
Draft *draft_new(Account *a, const char *to);
Draft *draft_reply(Account *a, const Msg *m, const View *v, bool all);
Draft *draft_forward(Account *a, const View *v);
Draft *draft_recall(Account *a, const View *v);
char *att_type(const char *att);                         /* att: "path" or "path\nname" */
const char *att_name(const char *att);
bool strip_image(Buf *b);                                /* removes place, camera and comments; true when it did */
void draft_write(const Draft *d, Buf *out);              /* for the editor */
void draft_read(Draft *d, const char *s);
Mail *draft_mail(const Draft *d, bool save, char **err);
void mail_free(Mail *m);

/* ---- worker.c ---- */
extern int event_fd[2];
void worker_start(Account *a);
void job(Account *a, Job j);                             /* takes ownership of what j points to */
Event *event_next(void);
void event_free(Event *e);
void post(Account *a, int type, const char *f, ...) __attribute__((format(printf, 3, 4)));
void post_event(Event *e);
bool get_password(Account *a, bool tty);

/* ---- saved passwords ---- */
int vault_open(const char *path, const char *phrase);
bool vault_new(const char *path, const char *phrase);
bool vault_save(void);


/* ---- ui.c ---- */
int ui(Draft *first);
bool ui_open(void);
bool ui_login(const char *conf);                         /* sets up an account, tries it and saves it. false: given up */
char *ui_secret(const char *question, const char *hint); /* NULL when given up */
void ui_tell(const char *s);                             /* shown with the next question */

#endif
