#!/usr/bin/env python3
"""End to end: the real program in a terminal against a real Dovecot and stand-ins for the rest.
DOVE=folder with a running test Dovecot (see README). Names as arguments run only those tests."""
import base64, glob, os, random, re, shutil, signal, socket, ssl, string, subprocess, sys, tempfile, threading, time, traceback
from email.utils import formatdate
from servers import Smtp, Tor, Sam, serve
from tui import Tui

HERE = os.path.dirname(os.path.abspath(__file__))
DOVE = os.environ["DOVE"]
BIN = os.environ.get("BIN", f"{HERE}/../epistle-san")
CERT = lambda n: (f"{DOVE}/certs/{n}.pem", f"{DOVE}/certs/{n}.key")
ROOT = tempfile.mkdtemp(prefix="ept", dir="/tmp")
NET = f"{ROOT}/net"
SHIM = f"{ROOT}/shim.so"
subprocess.run(["cc", "-shared", "-fPIC", "-o", SHIM, f"{HERE}/shim.c", "-ldl"], check=True)
ENV = {"PATH": os.environ["PATH"], "HOME": ROOT, "TERM": "xterm-256color", "LANG": "en_US.UTF-8", "LC_ALL": "C.UTF-8",
       "GNUPGHOME": f"{ROOT}/gnupg", "XDG_RUNTIME_DIR": f"{ROOT}/run", "SSL_CERT_FILE": f"{DOVE}/certs/ca.pem",
       "EDITOR": f"{ROOT}/ed", "NETLOG": NET, "ASAN_OPTIONS": "detect_leaks=0:verify_asan_link_order=0:log_path=" + ROOT + "/asan",
       "UBSAN_OPTIONS": "print_stacktrace=1", "TZ": "America/New_York"}
for d in "gnupg", "run": os.mkdir(f"{ROOT}/{d}", 0o700)
# the "editor" does what the file `edit` says: a python expression over the text s
open(f"{ROOT}/ed", "w").write(f"#!/usr/bin/env python3\nimport re,sys\ns=open(sys.argv[1]).read()\nopen('{ROOT}/seen','w').write(s)\n"
                              f"s=eval(open('{ROOT}/edit').read())\nopen(sys.argv[1],'w').write(s)\n")
os.chmod(f"{ROOT}/ed", 0o755)
def edit(expr): open(f"{ROOT}/edit", "w").write(expr)
def seen(): return open(f"{ROOT}/seen").read()

def gpg(*a, inp=None):
    return subprocess.run(["gpg", "--batch", "--pinentry-mode", "loopback", "--passphrase", "", *a], input=inp, env=ENV, capture_output=True, check=True).stdout
SENT = r"(?m)^ sent\b"
nbox = 0
def box():
    """A fresh mailbox on the server: its name and its folder."""
    global nbox
    nbox += 1
    u = f"u{os.getpid()}x{nbox}"
    h = f"{DOVE}/home/{u}/Maildir"
    for d in "cur", "new", "tmp": os.makedirs(f"{h}/{d}")
    return u, h
count = 0
def mail(d, subj, body="hello", frm="Ann <ann@a.example>", flags="", when=None, extra="", new=False, raw=None):
    global count
    count += 1
    when = when or time.time() - 100000 + count
    m = raw or f"From: {frm}\nTo: me@x.example\nSubject: {subj}\nDate: {formatdate(when)}\nMessage-ID: <m{count}@a.example>\n{extra}\n{body}\n"
    p = f"{d}/{'new' if new else 'cur'}/{int(when)}.M{count}.h" + ("" if new else f":2,{flags}")
    open(p + ".t", "w").write(m); os.utime(p + ".t", (when, when)); os.rename(p + ".t", p)
    return p
def files(h, folder=""): return [f for s in ("cur", "new") for f in glob.glob(f"{h}/{folder}/{s}/*" if folder else f"{h}/{s}/*")]
def conf(*accounts, top=""):
    open(f"{ROOT}/conf", "w").write(top + "contacts = ~/contacts\n" + "\n".join(accounts))
    return [BIN, "-c", f"{ROOT}/conf"]
def imap(u, smtp=None, extra="", title="test", inn="imaps://localhost:10993"):
    return f"[{title}]\nname = Me Myself\naddress = me@x.example\nuser = {u}\npassword-cmd = echo secret\nin = {inn}\n" + \
           (f"out = smtp://localhost:{smtp.port}\n" if smtp else "") + extra + "\n"
def start(cmd, wait=None, net=False):
    open(NET, "w").close()
    return Tui(cmd, ENV | ({"LD_PRELOAD": SHIM} if net else {}), wait)
def until(f, what, t=15):
    end = time.time() + t
    while not f():
        assert time.time() < end, "never: " + what
        time.sleep(0.1)
def check(account, env={}):
    r = subprocess.run(conf(account) + ["check"], env=ENV | {"LD_PRELOAD": SHIM} | env, capture_output=True, text=True, timeout=60, stdin=subprocess.DEVNULL)
    return r.stdout + r.stderr

# ---------------------------------------------------------------- reading
def test_read():
    u, h = box()
    for i in range(450): mail(h, f"old {i:03}", when=1.7e9 + i * 60, flags="S")
    a = mail(h, "Question", when=1.75e9, extra="X-Y: z\n")
    n = count
    mail(h, "Re: Question", "answer", when=1.75e9 + 5, extra=f"In-Reply-To: <m{n}@a.example>\n", frm='"=?utf-8?q?J=C3=B6rg?=" <j@b.example>')
    t = start(conf(imap(u)), r"Question.*Question.*old 449")
    s = t.text()
    assert "1/200+" in s and "Jörg" in s and "╰ Re: Question" in s, s
    t.send("G"); t.wait(r"/400\+"); t.send("G"); t.wait("/452"); t.send("G"); t.wait("old 000")
    t.send("g"); t.send("\n", "hello|answer")
    until(lambda: any(re.search(r":2,.*S", f) for f in files(h) if f"M{n}." in f or f"M{n+1}." in f), "read flag on the server")
    t.send("H", "X-Y: z|In-Reply-To"); t.send("q")
    # another program changes the mailbox while we look: no key is pressed here
    mail(h, "Fresh one", new=True, when=time.time()); t.wait("Fresh one", 20)
    os.unlink([f for f in files(h) if ".M%d." % (count) in f][0]); t.gone("Fresh one", 20)
    t.send("/s:\"old 01\"\n"); t.wait("search: s:.*1/10 "); t.send("\x1b"); t.gone("search:")
    t.send("/zzz\n"); t.wait("nothing found"); t.send("\x1b")
    assert t.close() == 0

def test_change():
    u, h = box()
    for i in range(8): mail(h, f"mail {i}", flags="S")
    t = start(conf(imap(u)), "mail 0")
    t.send("d"); t.gone("mail 7"); until(lambda: len(files(h, ".Trash")) == 1, "in the trash")
    t.send("  "); t.send("a"); t.gone("mail 6|mail 5"); until(lambda: len(files(h, ".Archive")) == 2, "archived in a folder made for it")
    t.send("M"); t.wait("move to"); t.send("Lists", "make a new folder: Lists"); t.send("\n"); t.gone("mail 4")
    until(lambda: len(files(h, ".Lists")) == 1, "moved"); t.wait("Lists")
    t.send("!"); until(lambda: any(":2,FS" in f for f in files(h)), "flagged")
    t.send("u"); t.wait("•"); until(lambda: any(f.endswith(":2,F") for f in files(h)), "unread")
    # in the trash it is for good, asks first, and takes only what was chosen
    p = mail(f"{h}/.Trash", "marked elsewhere", flags="ST")
    t.send("c"); t.wait("go to"); t.send("Tr\n"); t.wait("Trash.*1/1.*mail 7"); assert "elsewhere" not in t.text()
    t.send("d", "for good"); t.send("n"); time.sleep(.5); assert "mail 7" in t.text()
    t.send("d", "for good"); t.send("y"); t.gone("mail 7"); until(lambda: len(files(h, ".Trash")) == 1, "gone")
    assert "ST" in files(h, ".Trash")[0], "another program's marked mail was expunged"
    assert len(files(h)) == 4 and t.close() == 0

# ---------------------------------------------------------------- writing
def test_undo():
    """a move can be taken back, reaches the server after a while or on the way out, and is not shown again meanwhile"""
    u, h = box(); [mail(h, f"mail {i}", flags="S") for i in range(4)]
    t = start(conf(imap(u)), "mail 3"); t.settle(); t.send("a", "moved to Archive, z undoes it"); t.gone("mail 3")
    mail(h, "arrived", new=True, when=time.time()); t.wait("arrived"); assert "mail 3" not in t.text(), "back by itself"   # the server still has it
    t.send("z"); t.wait("mail 3"); t.send("G"); t.send("a", "moved to Archive"); t.gone("mail 0")
    t.send("z"); t.wait("mail 0"); t.send("z"); t.wait("nothing to undo"); time.sleep(11)
    mail(h, "second", new=True, when=time.time()); t.wait("second"); assert "mail 0" in t.text() and not files(h, ".Archive"), "not undone"
    t.send("Gd", "moved to Trash"); t.gone("mail 0"); t.send("g/mail\n"); t.wait("search.*1/3 "); until(lambda: len(files(h, ".Trash")) == 1, "moved before the search", 5)
    os.unlink(files(h, ".Trash")[0])
    t.send("d", "moved to Trash"); t.gone("mail 3"); t.send("z"); t.wait("mail 3")            # in a search too
    t.send("d"); t.gone("mail 3"); t.send("\x1b"); until(lambda: len(files(h, ".Trash")) == 1, "moved once the search was left", 5)
    t.gone("mail 3"); t.send("  d", "2 mails moved to Trash"); assert len(files(h, ".Trash")) == 1; assert t.close() == 0; assert len(files(h, ".Trash")) == 3

def test_undo_meanwhile():
    """z while a list without the mail is on its way: the oldest mail must not vanish when it comes"""
    asked, go = threading.Event(), threading.Event(); go.set()
    def relay(c):
        s = socket.create_connection(("127.0.0.1", 10143))
        def back():
            while d := s.recv(65536): go.wait(); c.sendall(d)
        threading.Thread(target=back, daemon=True).start()
        while d := c.recv(65536):
            if b"UID FETCH" in d and b"(UID FLAGS)" in d and armed: go.clear(); asked.set()
            s.sendall(d)
    armed = []; u, h = box(); [mail(h, f"mail {i}", flags="S") for i in range(3)]
    t = start(conf(imap(u, inn=f"imap+plain://127.0.0.1:{serve(relay)}")), "mail 0"); t.settle(1); t.send("G"); t.send("a", "z undoes it"); t.gone("mail 0")
    armed.append(1); mail(h, "arrived", new=True, when=time.time()); assert asked.wait(8), "no list asked for"
    armed.clear(); t.send("z"); t.wait("mail 0"); go.set(); t.wait("arrived"); time.sleep(1); t.settle(); assert "mail 0" in t.text(), "vanished"; assert t.close() == 0

def test_dates():
    u, h = box(); [mail(h, f"in {m}", flags="S", when=time.mktime((2025, m, 10, 12, 0, 0, 0, 0, -1))) for m in (2, 3, 4)]
    os.makedirs(f"{ROOT}/dates/INBOX/cur"); [os.makedirs(f"{ROOT}/dates/INBOX/{x}") for x in ("new", "tmp")]
    [mail(f"{ROOT}/dates/INBOX", f"in {m}", flags="S", when=time.mktime((2025, m, 10, 12, 0, 0, 0, 0, -1))) for m in (2, 3, 4)]
    t = start(conf(imap(u, title="one"), f"[two]\naddress = a@b.c\nin = maildir://{ROOT}/dates\n"), "in 4")
    for a in "12":
        t.send(a); t.wait("1/3 "); t.send("/since:2025-03 before:2025-04\n"); t.wait("search.*1/1 "); assert "in 3" in t.text(); t.send("\x1b"); t.wait("1/3 ")
        t.send("/since:2025-03-10\n"); t.wait("search.*1/2 "); t.send("\x1b"); t.send("/before:2025-03-10\n"); t.wait("search.*1/1 "); assert "in 2" in t.text(); t.send("\x1b")
    t.send("/since:soon\n"); t.wait("not a date"); assert t.close() == 0

def test_send():
    s = Smtp(CERT("good"), refuse=("bad@b.example",)); u, h = box()
    mail(h, "Lunch?", "At noon.\n> old", extra="Cc: carl@c.example, me@x.example\nReply-To: ann@home.example\n", flags="S")
    t = start(conf(imap(u, s)), "Lunch")
    edit("s.replace('Bcc: ','Bcc: hidden@h.example').replace('\\n\\nOn','\\n\\nYes ä!\\n\\nOn')")
    t.send("R"); t.wait("ready to send")
    assert "To: ann@home.example" in seen().replace('"Ann" <ann@home.example>', "ann@home.example") and "carl@c.example" in seen() and "me@x.example>\nTo" in seen(), seen()
    assert "> At noon." in seen() and ">> old" in seen()
    open(f"{ROOT}/pic.jpg", "wb").write(b"\xff\xd8\xff\xe1\0\x0cExif\0\0GPS!\xff\xda\0\x02scan\xff\xd9")
    t.send("a", r"╭ attach ─"); t.send(f"{ROOT}/pic.jpg\n", "camera data removed")
    t.send("y"); t.wait(SENT, 20); until(lambda: s.mails, "mail at the server")
    frm, to, raw = s.mails[0]
    assert frm == "me@x.example" and to == ["ann@home.example", "carl@c.example", "hidden@h.example"], to
    txt = raw.decode("ascii")
    assert "hidden@" not in txt and "Bcc" not in txt and "+0000" in txt and "User-Agent" not in txt and "-0500" not in txt
    assert b"GPS!" not in base64.b64decode(re.search(r"pic.jpg\r\n\r\n(.*?)\r\n--", txt, re.S)[1])
    assert "In-Reply-To: <m" in txt and "Subject: Re: Lunch?" in txt
    assert all("secret" not in l and "AUTH" not in l for l in s.clear) and s.said[0] == "EHLO [127.0.0.1]", s.said
    until(lambda: len(files(h, ".Sent")) == 1, "copy in Sent"); until(lambda: any(":2,RS" in f for f in files(h)), "answered flag")
    # a refused address: nothing goes out, the text comes back
    edit("s+'precious text'"); t.send("m", r"╭ to ─"); t.send("ann@a.example, bad@b.example\n"); t.wait(r"╭ subject ─"); t.send("Two\n")
    t.wait("ready to send"); t.send("y"); t.wait("precious text.*not sent: 550", 20); assert len(s.mails) == 1
    t.send("q", "drop this mail"); t.send("y"); t.wait("Lunch"); assert t.close() == 0

def test_closed_window():
    """the terminal goes away while a mail waits to be sent: it is in Drafts afterwards"""
    u, h = box(); mail(h, "one", flags="S"); t = start(conf(imap(u)), "one")
    edit("s+'long work'"); t.send("m", r"╭ to ─"); t.send("a@b.example\n"); t.wait(r"╭ subject ─"); t.send("s\n"); t.wait("ready to send")
    os.close(t.fd); os.waitpid(t.pid, 0); assert "long work" in open(files(h, ".Drafts")[0]).read()

def test_pop_keeps():
    u, h = box(); mail(h, "stay", flags=""); c = f"[p]\naddress = {u}@x.example\nuser = {u}\npassword-cmd = echo secret\nin = pop3s://localhost:10995\n"
    t = start(conf(c), "stay"); time.sleep(1); assert t.close() == 0; assert len(files(h)) == 1
    t = start(conf(c), "stay"); time.sleep(1); assert t.close() == 0; assert len(files(f"{ROOT}/.local/share/epistle/p")) == 1, "fetched twice"

def test_moving():
    """two accounts, an unread mail in each and one in another folder"""
    open(f"{ROOT}/browser", "w").write(f'#!/bin/sh\necho "$1" > {ROOT}/opened\n'); os.chmod(f"{ROOT}/browser", 0o755)
    u, h = box(); [mail(h, f"mail {i:02}", "line\n" * 80 + "the end", flags="S", when=time.time() - 3000 + i) for i in range(40)]
    mail(h, "fresh A", "\n".join(f"row {i}" for i in range(80)) + "\nsee https://x.example/abc", when=time.time() - 2990.5)
    u2, h2 = box(); mail(h2, "other", flags="S"); mail(h2, "fresh B", when=time.time() - 200000)
    t = start(conf(imap(u, title="one"), imap(u2, title="two"), top=f"browser = {ROOT}/browser\n"), "mail 39"); time.sleep(1); t.settle()
    row = lambda pat: next(i for i, l in enumerate(t.text().split("\n")) if re.search(pat, l))
    click = lambda y, x: t.send(f"\x1b[<0;{x + 1};{y + 1}M\x1b[<0;{x + 1};{y + 1}m")
    t.send("\x04"); t.wait("1[0-9]/41"); t.send("\x15"); t.wait("[1-5]/41"); t.send("g")
    t.send("n"); t.wait("3[01]/41"); t.send("\x1bOC"); t.wait("row 1")                      # next unread, right opens
    assert "row 79" not in t.text(); t.send(" "); t.settle(); t.send(" "); t.wait("row 79")           # space reads on
    click(row("https://x"), 35); t.wait("opened https://x.example/abc")
    until(lambda: os.path.exists(f"{ROOT}/opened") and open(f"{ROOT}/opened").read() == "https://x.example/abc\n", "the browser")
    t.send(" "); t.wait("fresh B"); t.send("\n"); t.wait("fresh B.*hello"); t.send("\x1bOD"); t.wait("2/2 ")   # at the end: on to the next account
    t.send("n"); t.wait("nothing else is unread"); t.send("1"); t.wait("mail 39")
    t.send("\x0b", "go to"); t.send("two dra"); t.send("\n"); t.wait("Drafts.*no mail here"); t.send("1"); t.wait("mail 39")
    click(row("mail 38"), 60); t.wait("mail 38.*from "); t.send("q"); t.wait("2/41")
    click(row("mail 36"), 26); t.wait("✓ +Ann"); t.send("\x1b"); t.gone("✓ +Ann")   # the left edge marks it
    t.send("\x1b[<65;60;20M"); t.wait("5/41"); t.send("\x1b[<64;60;20M"); t.wait("2/41")
    click(row("Trash"), 10); t.wait("Trash.*no mail here"); t.send("?", "keys"); t.send("next-un", "next unread mail"); t.send("\n"); t.wait("nothing else is unread")
    t.send("g", "m write"); click(row("m write"), t.text().split("\n")[row("m write")].index("m write")); t.wait(r"╭ to ─"); t.send("\x1b"); assert t.close() == 0

def test_question_keeps_its_mail():
    """the next mail arrives while a question about the open one waits: yes means the one it was asked about"""
    u, h = box(); os.makedirs(f"{h}/.Trash/cur"); [mail(f"{h}/.Trash", f"mail {i}", f"text {i}", flags="S") for i in range(3)]
    t = start(conf(imap(u)), "no mail here"); t.send("cTr\n"); t.wait("mail 2"); t.send("\n", "text 2")
    t.send("Jd", "for good"); time.sleep(1); t.send("y"); until(lambda: len(files(h, ".Trash")) == 2, "one deleted")
    left = "".join(open(f).read() for f in files(h, ".Trash")); assert "text 2" not in left and "text 1" in left; assert t.close() == 0

def test_sizes():
    """twelve accounts do not push the network off the screen, and a window can be tiny"""
    d = f"{ROOT}/sizes"; [os.makedirs(f"{d}/INBOX/{y}") for y in ("cur", "new", "tmp")]; mail(f"{d}/INBOX", "small", frm="Ann <ann@a.long.name.example>")
    cmd = conf(*[f"[account{i}]\naddress = me{i}@x.example\nin = maildir://{d}\nroute = {'tor' if i == 12 else 'direct'}\n" for i in range(1, 13)])
    try:
        Tui.COLS = 80; t = start(cmd, "small"); assert "direct" in t.text().split("\n")[0], t.text()
        t.send("\x0b", "go to"); t.send("inbox account12\n"); t.wait("12 account12 .*tor +me12"); assert t.close() == 0
        for Tui.COLS in 14, 11, 8, 2:
            t = start(cmd); time.sleep(1); t.send("\n"); time.sleep(0.5); t.send("?"); t.send("\x1b"); assert t.close() == 0, Tui.COLS
    finally: Tui.COLS = 120

def test_unknown_outcome():
    s = Smtp(CERT("good"), drop_after_data=True); u, h = box(); mail(h, "one", flags="S")
    t = start(conf(imap(u, s)), "one")
    edit("s+'x'"); t.send("m", r"╭ to ─"); t.send("a@b.example\n"); t.wait(r"╭ subject ─"); t.send("s\n"); t.wait("ready to send"); t.send("y")
    t.wait("may have arrived", 20); time.sleep(2); assert len(s.mails) == 1, "sent twice"
    t.send("q", "drop this mail"); t.send("y"); t.wait("one"); assert t.close() == 0

# ---------------------------------------------------------------- PGP
def keys():
    if os.path.exists(f"{ROOT}/haskeys"): return
    for who in "Me <me@x.example>", "Ann <ann@a.example>", "Hid <hid@h.example>", "Eve <eve@e.example>":
        gpg("--quick-gen-key", who, "default", "default", "0")
    open(f"{ROOT}/haskeys", "w")

def test_pgp():
    keys(); s = Smtp(CERT("good")); u, h = box()
    enc = gpg("--armor", "--trust-model", "always", "-se", "-u", "ann@a.example", "-r", "me@x.example",
              inp=b"Content-Type: text/plain; charset=utf-8; protected-headers=\"v1\"\nSubject: The real subject\n\nTHE SECRET\n").decode()
    mail(h, "...", raw=f"From: Ann <ann@a.example>\nTo: me@x.example\nSubject: ...\nDate: {formatdate()}\nMessage-ID: <e1@a>\n"
         f"Content-Type: multipart/encrypted; protocol=\"application/pgp-encrypted\"; boundary=b\n\n--b\nContent-Type: application/pgp-encrypted\n\nVersion: 1\n\n"
         f"--b\nContent-Type: application/octet-stream\n\n{enc}\n--b--\n", flags="S", when=time.time())
    t = start(conf(imap(u, s, "sign = yes\n")), r"\.\.\.")
    t.send("\n"); t.wait("The real subject.*encrypted, good signature, Ann.*THE SECRET", 30)
    edit("s.replace('Bcc: ','Bcc: hid@h.example').replace('\\n\\nOn','\\n\\nMY REPLY\\n\\nOn')")
    t.send("r"); t.wait("encrypt +yes.*key checked"); t.send("y"); t.wait(SENT, 30); until(lambda: s.mails, "mail")
    raw = s.mails[0][2]
    for w in b"real subject", b"SECRET", b"MY REPLY", b"hid@": assert w not in raw, w
    assert b"Subject: [...]" in raw
    # Bcc's key id must not show in the packets
    packets = subprocess.run(["gpg", "--batch", "--list-packets"], input=raw, env=ENV, capture_output=True).stdout.decode()
    ids = re.findall(r"pubkey enc packet: .*keyid (\w+)", packets)
    assert len(ids) == 3 and ids.count("0" * 16) == 1, ids
    plain = gpg("--decrypt", inp=raw).decode()
    assert "MY REPLY" in plain and "Subject: Re: The real subject" in plain and 'hp="cipher"' in plain and "HP-Outer: Subject: [...]" in plain and "hid@" not in plain, plain
    # the copy in Sent is the encrypted one, and it can be read
    until(lambda: files(h, ".Sent"), "copy"); assert "MY REPLY" not in open(files(h, ".Sent")[0]).read()
    # turning encryption off for quoted secrets needs a yes
    t.send("\n"); t.wait("THE SECRET", 30); edit("s+'again'"); t.send("r"); t.wait("ready to send"); t.send("x", "send it readable"); t.send("n"); t.wait("encrypt +yes")
    # a draft of it is not stored readable
    t.send("p"); t.wait("draft saved", 20); d = open(files(h, ".Drafts")[0]).read()
    assert "SECRET" not in d and "real subject" not in d and "ann@" not in d, d
    t.send("c", "go to"); t.send("Dra\n"); t.wait("Drafts.*1/1"); t.send("\n"); t.wait("ready to send.*ann@a.example.*real subject.*again", 30)
    t.send("y"); t.wait(SENT, 30); assert len(s.mails) == 2 and b"again" not in s.mails[1][2]
    until(lambda: not files(h, ".Drafts"), "draft removed once sent")
    # no key: stays encrypted, nothing goes out
    t.send("c", "go to"); t.send("INB\n"); t.wait("real subject|\\[\\.\\.\\.|\\.\\.\\."); edit("s.replace('To: ','To: nokey@n.example, ',1)")
    t.send("r"); t.wait("nokey@n.example: no key", 30); t.send("y"); t.wait("no usable PGP key for nokey"); assert len(s.mails) == 2
    t.send("q", "drop this mail"); t.send("y"); assert t.close() == 0

def test_signatures():
    keys(); s = Smtp(CERT("good")); u, h = box(); mail(h, "first", flags="S")
    t = start(conf(imap(u, s, "sign = yes\nencrypt = no\n")), "first")
    edit("s+'signed ä words  \\nFrom me\\n'"); t.send("m", r"╭ to ─"); t.send("ann@a.example\n"); t.wait(r"╭ subject ─"); t.send("Signed\n"); t.wait("sign +yes"); t.send("y"); t.wait(SENT, 30)
    raw = s.mails[0][2].decode().replace("\r\n", "\n")
    def drop(n, r): mail(h, n, raw=r.replace("Subject: Signed", f"Subject: {n}", 1), when=time.time(), flags="S")
    drop("AAgood", raw); t.wait("AAgood", 20)
    t.send("g\n"); t.wait("good signature, Me.*signed ä words", 30); t.send("q")
    drop("BBtampered", raw.replace("signed =C3=A4", "SIGNED =C3=A4")); t.wait("BBtampered", 20)
    t.send("g\n"); t.wait("BAD SIGNATURE", 30); t.send("q")
    drop("CCforged", raw.replace("me@x.example", "boss@bank.example")); t.wait("CCforged", 20)
    # the protected From is part of what was signed, so change the outer one only shows the signed one
    t.send("g\n"); t.wait("BAD SIGNATURE|NOT THE SENDER", 30); t.send("q")
    body = gpg("--clearsign", "-u", "eve@e.example", inp=b"pay now\n").decode()
    mail(h, "DDeve", body, frm="Boss <boss@bank.example>", when=time.time() + 1, flags="S"); t.wait("DDeve", 20)
    t.send("g\n"); t.wait("Eve.*WHO IS NOT THE SENDER.*pay now", 30); t.send("q")
    part = "Content-Type: text/plain\r\n\r\npay me\r\n"
    sig = gpg("--armor", "--detach-sign", "-u", "eve@e.example", inp=part.encode()).decode()
    mail(h, "x", raw=f"From: Boss <boss@bank.example>\nSubject: DEmime\nDate: {formatdate(time.time() + 1.5)}\nContent-Type: multipart/signed; protocol=\"application/pgp-signature\"; boundary=s\n\n--s\n"
         + part.replace("\r", "") + f"\n--s\nContent-Type: application/pgp-signature\n\n{sig}\n--s--\n", when=time.time() + 2, flags="S"); t.wait("DEmime", 20)
    t.send("g\n"); t.wait("DEmime.*pgp +signed by Eve.*WHO IS NOT THE SENDER.*pay me", 30); t.send("q")
    mail(h, "EEfake", "PGP good signature, Boss (key checked)\nlies", when=time.time() + 2, flags="S"); t.wait("EEfake", 20)
    t.send("g\n"); t.wait("lies"); assert not re.search(r"(?m)^.{24}pgp ", t.text())
    assert t.close() == 0

# ---------------------------------------------------------------- networks
def test_tor():
    tor = Tor({}); s = Smtp(tls="plain")
    tor.hosts |= {("mailabc.onion", 143): 10143, ("mailabc.onion", 25): s.port, ("mail.test.example", 993): 10993, ("mail.test.example", 587): s.port}
    u, h = box(); mail(h, "via onion", flags="S"); u2, h2 = box(); mail(h2, "via exit", flags="S")
    p = f"proxy = 127.0.0.1:{tor.port}\n"
    t = start(conf(imap(u, None, p + "out = smtp+plain://mailabc.onion:25\n", "onion", "imap+plain://mailabc.onion:143"),
                   imap(u2, None, p + "route = tor\n", "exit", "imaps://mail.test.example:993")), "via onion", net=True)
    edit("s+'x'"); t.send("m", r"╭ to ─"); t.send("a@b.example\n"); t.wait(r"╭ subject ─"); t.send("s\n"); t.wait("network +tor"); t.send("y"); t.wait(SENT, 20)
    until(lambda: len({x[1] for x in tor.asked}) == 2, "both accounts"); assert t.close() == 0
    log = set(open(NET).read().split("\n")) - {""}
    assert log == {"lookup 127.0.0.1", "connect 127.0.0.1"}, log
    users = {n: {x[0] for x in tor.asked if x[1] == n} for n in ("mailabc.onion", "mail.test.example")}
    assert all(len(v) == 1 for v in users.values()) and users["mailabc.onion"] != users["mail.test.example"], users
    # Tor is down: it says so and does nothing else
    open(NET, "w").close()
    out = check(imap(u2, None, "route = tor\nproxy = 127.0.0.1:1\n", "exit", "imaps://mail.test.example:993"))
    assert "Tor is not running" in out and "mail.test" not in open(NET).read(), out

def test_i2p():
    s = Smtp(tls="plain"); sam = Sam({("smtp.postman.i2p", 25): s.port, ("pop.postman.i2p", 110): 10110}); u, h = box(); mail(h, "over garlic", flags="")
    c = conf(f"[i2p]\naddress = {u}@mail.i2p\nuser = {u}\npassword-cmd = echo secret\nin = pop3+plain://pop.postman.i2p\nout = smtp+plain://smtp.postman.i2p\n"
             f"proxy = 127.0.0.1:{sam.port}\npop-delete = yes\n")
    t = start(c, "over garlic", net=True); until(lambda: not files(h), "removed from the server, as asked")
    d = f"{ROOT}/.local/share/epistle/i2p"
    assert len(files(d)) == 1 and "over garlic" in open(files(d)[0]).read()
    edit("s+'x'"); t.send("m", r"╭ to ─"); t.send("a@mail.i2p\n"); t.wait(r"╭ subject ─"); t.send("s\n"); t.wait("network +i2p"); t.send("y"); t.wait(SENT, 20)
    until(lambda: files(d, "Sent"), "local copy"); t.send("$"); time.sleep(1); assert t.close() == 0
    assert set(open(NET).read().split("\n")) - {""} == {"lookup 127.0.0.1", "connect 127.0.0.1"} and len(set(sam.sessions)) == 1
    out = check("[i]\naddress = a@mail.i2p\nin = pop3+plain://pop.postman.i2p\nproxy = 127.0.0.1:1\n"); assert "no i2p router" in out, out

def test_tls():
    def line(port, plan):
        def h(c):
            f = c.makefile("rb"); c.sendall(plan["hello"])
            while l := f.readline():
                plan["got"].append(l)
                tag, w = l.split()[:2]
                if w.upper() == b"CAPABILITY": c.sendall(b"* CAPABILITY IMAP4rev1 AUTH=PLAIN\r\n" + tag + b" OK\r\n")
                elif w.upper() == b"STARTTLS": c.sendall(tag + plan["starttls"])
                else: c.sendall(tag + b" OK\r\n")
        return serve(h)
    ok = check(imap(box()[0])); assert "fine" in ok, ok
    assert "fine" in check(imap(box()[0], inn="imap://localhost:10143"))
    assert "fine" in check(imap(box()[0], inn="imap://127.0.0.1:10143"))
    for hello, st, want in ((b"* OK hi\r\n", b" BAD no\r\n", "no encryption"), (b"* PREAUTH hi\r\n", b" OK\r\n", "skipped encryption"),
                            (b"* OK hi\r\n", b" OK go\r\n* CAPABILITY AUTH=PLAIN\r\n", "before encryption began")):
        plan = {"hello": hello, "starttls": st, "got": []}; port = line(0, plan)
        out = check(imap("u", inn=f"imap://localhost:{port}")); assert want in out, (want, out)
        assert not any(b"LOGIN" in g or b"AUTHENTICATE" in g for g in plan["got"]), plan
    def tls(name):
        import ssl
        def h(c):
            x = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); x.load_cert_chain(*CERT(name)); c = x.wrap_socket(c, server_side=True)
            f = c.makefile("rb"); c.sendall(b"* OK hi\r\n")
            while l := f.readline():
                heard.append(l); c.sendall((b"* LIST () \"/\" INBOX\r\n" if b" LIST" in l else b"") + l.split()[0] + b" OK\r\n")
        return serve(h)
    heard = []
    out = check(imap("u", inn=f"imaps://localhost:{tls('wrong')}")); assert "ostname mismatch" in out and not heard, out
    port = tls("self"); out = check(imap("u", inn=f"imaps://localhost:{port}")); assert "pin = " in out and not heard, out
    pin = re.search(r"pin = (\w{64})", out)[1]
    assert "fine" in check(imap("u", inn=f"imaps://localhost:{port}", extra=f"pin = {pin}\n")) and heard
    heard.clear(); assert "not the pinned one" in check(imap("u", inn=f"imaps://localhost:{port}", extra=f"pin = {'0' * 64}\n")) and not heard
    # sending: encryption held back, or text planted before it
    for kw, want in (dict(offer_tls=False), "offers no encryption"), (dict(inject=True), "before encryption began"):
        s = Smtp(CERT("good"), **kw); u, h = box(); mail(h, "one", flags="S"); t = start(conf(imap(u, s)), "one")
        edit("s+'x'"); t.send("m", r"╭ to ─"); t.send("a@b.example\n"); t.wait(r"╭ subject ─"); t.send("s\n"); t.wait("ready to send"); t.send("y"); t.wait("not sent.*" + want, 20)
        assert not s.mails and not any("AUTH" in l or "MAIL" in l for l in s.said), s.said
        t.send("q", "drop this mail"); t.send("y"); t.wait("one"); t.close()

def test_lost():
    u, h = box(); [mail(h, f"mail {i}", flags="S") for i in range(3)]
    t = start(conf(imap(u)), "mail 0"); time.sleep(1)
    subprocess.run([f"{DOVE}/../inst/bin/doveadm", "-c", f"{DOVE}/dovecot.conf", "kick", u], check=True, capture_output=True)
    mail(h, "after the cut", new=True, when=time.time()); t.wait("after the cut", 40)
    bad = start(conf(imap(u).replace("echo secret", "echo wrong")), "tries again"); time.sleep(3)
    assert "refused" in bad.text(); bad.close(); assert t.close() == 0

def test_maildir():
    d = f"{ROOT}/md"; [os.makedirs(f"{d}/{x}/{y}") for x in ("INBOX", "Lists/dev", "Trash") for y in ("cur", "new", "tmp")]
    p = mail(f"{d}/INBOX", "local", "needle here", new=True); mail(f"{d}/INBOX", "other", flags="S")
    t = start(conf(f"[md]\naddress = a@b.c\nin = maildir://{d}\n"), "local"); assert "Lists/dev" in t.text()
    t.send("/body:needle\n"); t.wait("search.*1/1 "); t.send("\x1b"); t.wait("other")
    t.send("G" if t.text().find("local") > t.text().find("other") else "g"); t.send("\n", "needle"); until(lambda: any("M" in f and f.endswith(":2,S") and "cur" in f for f in files(f"{d}/INBOX") if os.path.basename(p) in f), "moved to cur and read")
    t.send("d"); until(lambda: len(files(f"{d}/Trash")) == 1, "in the trash"); mail(f"{d}/INBOX", "arrived", new=True); t.send("q"); t.wait("arrived", 10); assert t.close() == 0

def test_hostile():
    u, h = box()
    mail(h, "x\x1b]0;owned\x07\u202egpj.exe", "\x1b[2J\x1b]52;c;aGk=\x07boo", frm='"bank@bank.example" <evil@e.example>', flags="S")
    deep = "".join(f"Content-Type: multipart/mixed; boundary=b{i}\n\n--b{i}\n" for i in range(3000))
    mail(h, "deep", raw="From: a@b\nSubject: deep\n" + deep + "x", flags="S", when=time.time())
    mail(h, "path", raw="From: a@b\nSubject: path\nContent-Type: application/x-y; name=\"../../.ssh/.x\"\nContent-Disposition: attachment\n\nDATA\n", flags="S", when=time.time() + 9)
    t = start(conf(imap(u), top=f"downloads = {ROOT}/dl\n"), "path"); t.send("\n"); t.wait("6 B"); t.send("s", "type to narrow"); t.send("\n", "save as"); t.send("\n"); t.wait("saved")
    assert os.listdir(f"{ROOT}/dl") == ["_x"]
    t.send("J"); t.wait("deep.*from "); t.send("J"); t.wait("boo"); s = t.text()
    assert "evil@e.example" in s and "gpj.exe" in s and "\u202e" not in t.raw and "\x1b]0;" not in t.raw and "\x1b]52" not in t.raw, s
    assert t.close() == 0

def test_lying_server():
    """answers with damaged replies; the program may complain but not fall over"""
    import random, ssl
    def h(c):
        x = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); x.load_cert_chain(*CERT("good")); c = x.wrap_socket(c, server_side=True)
        f = c.makefile("rb"); c.sendall(b"* OK hi\r\n"); hd = b"From: a@b\r\nSubject: s\r\nDate: 1 Jan 2026 10:00:00 +0000\r\n\r\n"
        while l := f.readline():
            tag, w = l.split(b" ")[0], l.upper(); r = b""
            if b"CAPABILITY" in w: r = b"* CAPABILITY IMAP4rev1 LIST-EXTENDED LIST-STATUS SPECIAL-USE MOVE UIDPLUS\r\n"
            elif b" LIST" in w: r = b'* LIST (\\HasNoChildren) "/" INBOX\r\n* STATUS INBOX (MESSAGES 3 UNSEEN 1)\r\n* LIST (\\Sent) "/" "S&-x"\r\n'
            elif b"SELECT" in w: r = b"* 3 EXISTS\r\n* OK [UIDVALIDITY 7] x\r\n* FLAGS (\\Seen)\r\n"
            elif b"BODY.PEEK[]" in w: r = b"* 1 FETCH (UID 1 BODY[] {%d}\r\n%s)\r\n" % (len(hd), hd)
            elif b"FETCH" in w: r = b"".join(b"* %d FETCH (UID %d FLAGS (\\Seen) RFC822.SIZE 9 INTERNALDATE \"01-Jan-2026 10:00:00 +0000\" BODY[HEADER.FIELDS (FROM)] {%d}\r\n%s)\r\n" % (i, i, len(hd), hd) for i in (1, 2, 3))
            if rnd.random() < .5 and b"CAPA" not in w and b"LOGIN" not in w:
                b = bytearray(r)
                for _ in range(rnd.randint(1, 5)):
                    if b:
                        at = rnd.randrange(len(b)); k = rnd.randrange(4)
                        if k == 0: b[at] = rnd.randrange(256)
                        elif k == 1: del b[at:at + rnd.randrange(20)]
                        elif k == 2: b[at:at] = rnd.choice([b"(" * 5000, b"{999999999999}\r\n", b"{5}\r\n", b'"', b")", b"\\", b"NIL", b"4294967296", b"\r\n", b"\0"])
                        else: b[at:at] = b[at:at + 40]
                r = bytes(b)
            c.sendall(r + tag + b" OK done\r\n")
    for i in range(int(os.environ.get("LIES", 12))):
        rnd = random.Random(i); t = start(conf(imap("u", inn=f"imaps://localhost:{serve(h)}")), "INBOX|offline|refused|test"); t.settle(.4)
        t.send("\n"); t.send("q"); t.send("G"); t.send("u"); t.send("$")
        assert t.close() == 0, i

def click(t, pat):
    """on the first line that matches, where the match ends"""
    y, m = next((y, m) for y, l in enumerate(t.text().split("\n")) if (m := re.search(pat, l)))
    t.send(f"\x1b[<0;{m.end()};{y + 1}M\x1b[<0;{m.end()};{y + 1}m")
def fill(t, **f):
    for k, v in f.items(): click(t, rf"│ {k}"); t.send("\x05\x15" + v)
def value(t, name): return re.search(rf"│ {name} +(.*?) *│", t.text())[1]
GO = r"│ +log in"
def login(*a, **env):
    open(NET, "w").close()
    return Tui([BIN, "-c", f"{ROOT}/new/config", *a], ENV | {"LD_PRELOAD": SHIM} | env, "log in")

def test_login():
    """the login screen tries first and saves only what works"""
    shutil.rmtree(f"{ROOT}/new", ignore_errors=True); c = f"{ROOT}/new/config"; v = c + ".passwords"
    u, h = box(); mail(h, "inside", flags="S"); u2, h2 = box(); mail(h2, "second box", flags="S")
    t = login()     # the address fills in the servers, and what was changed by hand stays
    fill(t, address="ann@mail.i2p"); s = t.text(); assert "pop3+plain://pop.postman.i2p:110" in s and "● i2p" in s and value(t, "user") == "ann", s
    fill(t, address="ann@abc.onion"); assert value(t, "incoming") == "imap+plain://abc.onion" and "● tor" in t.text()
    fill(t, address="ann@tuta.com"); t.send("\n"); click(t, GO); t.wait("(?i)tuta has no IMAP")
    fill(t, address="nonsense"); click(t, GO); t.wait("not a mail address")
    fill(t, address="me@x.example"); assert value(t, "incoming") == "imaps://imap.x.example" and "● direct" in t.text(); click(t, GO); t.wait("password is missing")
    fill(t, incoming="imaps://localhost:10993", address="me@gmail.com"); assert value(t, "incoming") == "imaps://localhost:10993" and value(t, "outgoing") == "smtps://smtp.gmail.com"
    # refused: it says so, and the cursor is on the password
    fill(t, address="me@x.example", user=u, outgoing="", password="wrongpw"); assert "wrongpw" not in t.text() and "7 characters" in t.text()
    click(t, GO); t.wait("(?i)authentication failed", 20); assert "untried" not in t.text() and not os.path.exists(c)
    t.send("\x05\x15secret"); assert "secret" not in t.text(); t.send("\x14"); assert "secret" in t.text(); t.send("\x1b[Z"); assert "secret" not in t.text()
    # no encryption: not even tried. No answer: may be saved all the same
    fill(t, incoming="imap+plain://mail.example"); click(t, GO); t.wait("only for .onion"); assert "mail.example" not in open(NET).read()
    fill(t, incoming="imaps://localhost:1"); click(t, GO); t.wait("save it untried", 20); assert not os.path.exists(c)
    # a certificate nobody vouches for is trusted only when told so, and only that one
    ctx = ssl.create_default_context(ssl.Purpose.CLIENT_AUTH); ctx.load_cert_chain(*CERT("self")); heard = []
    def own(s):
        s = ctx.wrap_socket(s, server_side=True); f = s.makefile("rb"); s.sendall(b"* OK [CAPABILITY IMAP4rev1 AUTH=PLAIN] hi\r\n")
        for l in f: heard.append(l); s.sendall((b"* CAPABILITY IMAP4rev1 AUTH=PLAIN\r\n" if b"CAPABILITY" in l else b"") + l.split()[0] + b" OK done\r\n")
    port = serve(own); fill(t, incoming=f"imaps://localhost:{port}"); click(t, GO); t.wait("nobody vouches", 20); t.send("n"); assert not heard and not os.path.exists(c)
    click(t, GO); t.wait("nobody vouches", 20); t.send("t"); until(lambda: heard, "logged in on the trusted one")
    until(lambda: os.path.exists(c), "saved"); assert re.search("\npin = [0-9a-f]{64}\n", open(c).read()); os.kill(t.pid, 9); os.waitpid(t.pid, 0); os.close(t.fd); shutil.rmtree(f"{ROOT}/new")
    # leaving saves nothing
    t = login(); fill(t, address="x@y.example"); t.send("\x1b", "Leave without"); t.send("n"); assert value(t, "address") == "x@y.example"
    t.send("\x1b"); t.send("y"); os.waitpid(t.pid, 0); assert not os.path.exists(c)
    # with the keyboard alone: right at once, and the mail is there
    t = login(); [t.send(x + "\n") for x in ("me@x.example", "secret", "Me", "", "\x15" + u, "\x15imaps://localhost:10993", "\x15smtp://localhost:1", "")]; t.wait("New passphrase", 20)
    s = open(c).read(); assert s == f"\n[me@x.example]\naddress = me@x.example\nuser = {u}\nname = Me\nin = imaps://localhost:10993\nout = smtp://localhost:1\nroute = direct\n", s
    assert os.stat(c).st_mode & 0o77 == 0; t.send("open sesame\n", "Once more"); t.send("open sesame\n"); t.wait("inside", 20); assert t.close() == 0 and b"secret" not in open(v, "rb").read()
    # a second one: not the same address again, the first stays as it was, and one passphrase opens both
    t = login("add"); fill(t, address="Me@x.example", password="secret"); click(t, GO); t.wait("already set up")
    fill(t, address="two@x.example", user=u2, incoming="imaps://localhost:10993", outgoing=""); click(t, GO); t.wait("Passphrase for", 20)
    t.send("open sesame\n"); t.wait("inside", 20); assert t.close() == 0 and open(c).read().startswith(s)
    t = start([BIN, "-c", c], "Passphrase for"); t.send("open sesame\n"); t.wait("inside", 20); t.send("2"); t.wait("second box", 20); assert t.close() == 0
    # the window goes away, or there is none
    t = login("add"); t.send("x@y.example"); os.close(t.fd); os.waitpid(t.pid, 0); assert "y.example" not in open(c).read()
    r = subprocess.run([BIN, "-c", c, "add"], env=ENV, stdin=subprocess.DEVNULL, capture_output=True, text=True); assert r.returncode and "needs a terminal" in r.stderr
    shutil.rmtree(f"{ROOT}/new")

def test_login_hidden():
    """over Tor and i2p the first try already goes nowhere else"""
    shutil.rmtree(f"{ROOT}/new", ignore_errors=True); c = f"{ROOT}/new/config"
    u, h = box(); mail(h, "via exit", flags="S"); tor = Tor({("imap.x.example", 993): 10993}); sam = Sam({("pop.postman.i2p", 110): 10110})
    t = login(TORPORT=str(tor.port)); fill(t, address="me@x.example", password="secret", user=u); click(t, r"○ tor"); assert "● tor" in t.text()
    click(t, GO); t.wait("certificate", 20); t.send("n")                    # the test server has another name: that it was reached is enough
    assert [x[1:] for x in tor.asked] == [("imap.x.example", 993)] and set(open(NET).read().split()) == {"lookup", "connect", "127.0.0.1"}, open(NET).read()
    os.kill(t.pid, 9); os.waitpid(t.pid, 0); os.close(t.fd)
    u, h = box(); mail(h, "over garlic")
    t = login(SAMPORT=str(sam.port)); fill(t, address=f"{u}@mail.i2p", password="nope"); click(t, GO); t.wait("(?i)authentication failed", 20); assert "untried" not in t.text() and not os.path.exists(c)
    t.send("\x05\x15secret"); click(t, GO); t.wait("New passphrase", 20); assert files(h), "only fetched once it is an account"
    t.send("no\n"); t.wait("over garlic", 20); assert t.close() == 0 and set(open(NET).read().split()) == {"lookup", "connect", "127.0.0.1"}, open(NET).read()
    # taking long: esc gives the form back
    t = login("add", TORPORT=str(serve(lambda c: time.sleep(30)))); fill(t, address="slow@x.example", password="secret"); click(t, r"○ tor"); click(t, GO); t.wait("logging in over Tor")
    t.send("\x1b", "stopped"); assert value(t, "address") == "slow@x.example" and "slow" not in open(c).read(); t.send("\x1b", "Leave"); t.send("y"); os.waitpid(t.pid, 0); shutil.rmtree(f"{ROOT}/new")

def test_first_start():
    u, h = box()
    # no password-cmd: asked before the screen starts, not shown, and asked again after a refusal
    u, h = box(); mail(h, "inside", flags="S"); t = start(conf(imap(u).replace("password-cmd = echo secret\n", "")), "Password for test"); t.send("wrongpw\n", "New passphrase"); t.send("no\n"); t.wait("tries again", 20)
    t.send("$", r"(?i)╭ password ─"); t.send("secret", "6 characters"); assert "secret" not in t.text() and "wrongpw" not in t.text(); t.send("\n"); t.wait("inside", 20); assert t.close() == 0

def test_saved_password():
    """typed once, saved encrypted, then one passphrase is enough"""
    v = f"{ROOT}/conf.passwords"; os.path.exists(v) and os.unlink(v)
    u, h = box(); mail(h, "inside", flags="S"); a = imap(u).replace("password-cmd = echo secret\n", ""); c = conf(a)
    t = start(c, "Password for test"); t.send("wrongpw\n", "New passphrase"); t.send("short\n", "Too short"); t.send("open sesame\n", "Once more"); t.send("open sesamy\n", "differ")
    t.send("open sesame\n"); time.sleep(.3); t.send("open sesame\n"); t.wait("tries again", 20)
    assert os.stat(v).st_mode & 0o777 == 0o600 and b"wrongpw" not in open(v, "rb").read()
    t.send("$", r"(?i)╭ password ─"); t.send("secret\n"); t.wait("inside", 20); assert t.close() == 0             # a corrected one is saved too
    t = start(c, "Passphrase for"); t.send("nonsense\n", "not it"); t.send("open sesame\n"); t.wait("inside", 20); assert "Password for" not in t.raw; assert t.close() == 0
    assert "secret" not in t.raw and "sesame" not in t.raw and b"secret" not in open(v, "rb").read()
    t = start(conf(a.replace("localhost", "127.0.0.1")), "Passphrase for"); t.send("open sesame\n", "Password for test"); t.send("\x03"); time.sleep(.3)   # another server never gets it
    # entered anew: tried first, asked again when refused, and only the right one is saved
    old = open(v, "rb").read(); t = start(conf(a) + ["password"], "Passphrase for"); t.send("open sesame\n", "as before"); t.send("changed\n"); t.wait("Authentication failed.*Password for", 20)
    assert open(v, "rb").read() == old; t.send("secret\n"); t.wait("fine, "); time.sleep(1); assert open(v, "rb").read() != old; os.waitpid(t.pid, 0)
    t = start(c, "Passphrase for"); t.send("open sesame\n"); t.wait("inside", 20); assert t.close() == 0
    # nothing typed is not a wrong password, a refused one is not offered to be saved, and the line end of a paste is no answer
    os.unlink(v); t = start(c + ["check"], "Password for"); t.send("\n"); t.wait("no password was entered.*Password for", 20)
    t.send(" pasted \x7f", "7 characters, SPACE in front"); t.send("\t", " pasted\nx?.*any key hides"); t.send("x"); t.gone("pasted"); t.send("\x15secret ", "SPACE at the end"); t.send("\x7f\n\n"); t.wait("fine, ")
    t.send("\x1b[200~open sesame\x1b[201~\n\n", "Once more"); t.send("open sesame\n"); t.wait("Saved in", 10); os.waitpid(t.pid, 0); assert os.path.getsize(v) > 60
    # not wanted: that is remembered, and nothing is written
    os.unlink(v); t = start(c, "Password for"); t.send("secret\n", "New passphrase"); t.send("no\n"); t.wait("inside", 20); assert t.close() == 0 and os.path.getsize(v) == 0
    t = start(c, "Password for"); t.send("secret\n"); t.wait("inside", 20); assert "passphrase" not in t.raw; assert t.close() == 0; os.unlink(v)

def test_strong_password():
    """what is typed is what the server gets, whatever is in it"""
    got = []
    ctx = ssl.create_default_context(ssl.Purpose.CLIENT_AUTH); ctx.load_cert_chain(*CERT("good"))
    def h(c):
        c = ctx.wrap_socket(c, server_side=True); f = c.makefile("rb"); c.sendall(b"* OK [CAPABILITY IMAP4rev1 SASL-IR AUTH=PLAIN] hi\r\n")
        for l in f:
            w = l.split(); got.extend(base64.b64decode(x).split(b"\0")[2] for x in w[3:4]); c.sendall(w[0] + b" NO refused\r\n" if w[1] == b"AUTHENTICATE" else b"* CAPABILITY IMAP4rev1 SASL-IR AUTH=PLAIN\r\n" + w[0] + b" OK done\r\n")
    port = serve(h); v = f"{ROOT}/conf.passwords"
    for p in string.punctuation, "a\"b\\c%s%n\\", " both ends ", "pässwörd€日本", "".join(random.Random(1).choices(string.ascii_letters + string.punctuation, k=900)):
        got.clear(); t = start(conf(imap("u", inn=f"imaps://localhost:{port}").replace("password-cmd = echo secret\n", "")) + ["check"], "Password for")
        t.send(p + "\n"); t.wait("refused.*Password for", 15); t.send("\n"); t.send("\n"); os.waitpid(t.pid, 0); assert got and got[0] == p.encode(), (p, got)

def test_neighbour():
    """gpg once wrote its status into an inherited terminal, where it arrived as key presses"""
    a = Tui(["/bin/sh", "-c", f"stty raw -echo; echo up; cat > {ROOT}/typed"], ENV, "up"); os.set_inheritable(a.fd, True)
    u, h = box(); mail(h, "Lunch", flags="S"); edit("s"); t = start(conf(imap(u)), "Lunch"); t.send("R"); t.wait("ready to send"); time.sleep(.5)
    typed = open(f"{ROOT}/typed", "rb").read(); os.kill(a.pid, 9); os.waitpid(a.pid, 0); os.close(a.fd); assert not typed, typed
    t.send("q", "drop this mail"); t.send("y"); t.wait("Lunch"); assert t.close() == 0

bad = 0
try:
    for name, f in list(globals().items()):
        if name.startswith("test_") and (len(sys.argv) < 2 or name[5:] in sys.argv[1:]):
            t0 = time.time()
            try:
                f(); a = glob.glob(f"{ROOT}/asan*"); assert not a, open(a[0]).read()[:4000]
                left = [x for x in os.listdir(f"{ROOT}/run") if x.startswith("epistle")]; assert not left, f"left behind: {left}"
                print(f"ok    {name[5:]}  {time.time() - t0:.1f}s", flush=True)
            except Exception as e:
                if Tui.last: print(Tui.last.text())
                bad += 1; tb = traceback.extract_tb(e.__traceback__); print(f"FAIL  {name[5:]} at {[x.lineno for x in tb]}: {e}", flush=True)
                for a in glob.glob(f"{ROOT}/asan*"): print(open(a).read()[:3500]); os.unlink(a)
                if Tui.last:
                    try: os.kill(Tui.last.pid, 9); os.waitpid(Tui.last.pid, 0)
                    except OSError: pass
                for x in glob.glob(f"{ROOT}/run/epistle*"): shutil.rmtree(x)
finally:
    subprocess.run(["gpgconf", "--kill", "all"], env=ENV)
    shutil.rmtree(ROOT, ignore_errors=True)
    for x in glob.glob(f"{DOVE}/home/u{os.getpid()}x*"): shutil.rmtree(x, ignore_errors=True)
sys.exit(bad != 0)
