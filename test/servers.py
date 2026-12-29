"""Stand-ins: an SMTP server, a SOCKS5 proxy that plays Tor, a SAM bridge that plays an i2p router."""
import base64, socket, ssl, threading, time

def serve(handler, port=0):
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("127.0.0.1", port))
    s.listen(20)
    def loop():
        while True:
            try:
                c, _ = s.accept()
            except OSError:
                return
            threading.Thread(target=guard, args=(handler, c), daemon=True).start()
    threading.Thread(target=loop, daemon=True).start()
    return s.getsockname()[1]

def guard(handler, c):
    try:
        handler(c)
    except OSError:
        pass
    finally:
        c.close()

class Smtp:
    """Everything it hears is in .said, every mail in .mails as (from, [to], bytes)."""
    def __init__(self, cert=None, tls="starttls", auth=True, refuse=(), inject=False, drop_after_data=False, offer_tls=True):
        self.__dict__.update(cert=cert, tls=tls, auth=auth, refuse=refuse, inject=inject, drop=drop_after_data, offer=offer_tls)
        self.said, self.mails, self.clear = [], [], []
        self.port = serve(self.handle)

    def handle(self, c):
        secure = False
        def wrap(c):
            x = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            x.load_cert_chain(*self.cert)
            return x.wrap_socket(c, server_side=True)
        if self.tls == "tls":
            c, secure = wrap(c), True
        f = c.makefile("rb")
        put = lambda s: c.sendall(s.encode() + b"\r\n")
        put("220 sink")
        frm, to = None, []
        while line := f.readline():
            l = line.decode("latin1").rstrip("\r\n")
            self.said.append(l)
            if not secure: self.clear.append(l)
            u = l.upper()
            if u.startswith("EHLO"):
                caps = ["sink", "8BITMIME"]
                if self.tls == "starttls" and not secure and self.offer: caps.append("STARTTLS")
                if self.auth and (secure or self.tls == "plain" or not self.offer): caps.append("AUTH LOGIN PLAIN")
                for i, x in enumerate(caps): put(f"250{' ' if i == len(caps) - 1 else '-'}{x}")
            elif u == "STARTTLS":
                c.sendall(b"220 go\r\n" + (b"250 planted\r\n" if self.inject else b""))
                if self.inject:
                    time.sleep(0.5)
                f.detach() if False else None
                c, secure = wrap(c), True
                f = c.makefile("rb")
            elif u.startswith("AUTH PLAIN"):
                put("235 ok" if base64.b64decode(l.split()[2]).endswith(b"\0secret") else "535 no")
            elif u.startswith("MAIL"): frm, to = l[11:-1], []; put("250 ok")
            elif u.startswith("RCPT"):
                a = l[9:-1]
                if a in self.refuse: put("550 5.1.1 no such person")
                else: to.append(a); put("250 ok")
            elif u == "DATA":
                put("354 go")
                body = b""
                while (l := f.readline()) != b".\r\n":
                    if not l: return
                    body += l[1:] if l[:1] == b"." else l
                self.mails.append((frm, to, body))
                if self.drop: return
                put("250 taken")
            elif u == "QUIT": put("221 bye"); return
            else: put("500 what")

def pipe(a, b):
    def one(x, y):
        try:
            while d := x.recv(65536): y.sendall(d)
        except OSError: pass
        for s in x, y:
            try: s.shutdown(socket.SHUT_RDWR)
            except OSError: pass
    t = threading.Thread(target=one, args=(a, b), daemon=True); t.start()
    one(b, a); t.join()

class Tor:
    """hosts maps (name, port) to a local port. .asked holds (user, name, port)."""
    def __init__(self, hosts):
        self.hosts, self.asked = hosts, []
        self.port = serve(self.handle)

    def handle(self, c):
        f = c.makefile("rb", 0)
        rd = lambda n: b"".join(iter(lambda: f.read(1), None).__next__() for _ in range(n))
        n = rd(2)[1]; methods = rd(n)
        user = None
        if 2 in methods:
            c.sendall(b"\5\2"); rd(1); user = rd(rd(1)[0]); rd(rd(1)[0]); c.sendall(b"\1\0")
        else: c.sendall(b"\5\0")
        head = rd(4)
        assert head[3] == 3, "asked for a number, so the name was looked up outside Tor"
        name = rd(rd(1)[0]).decode(); port = int.from_bytes(rd(2))
        self.asked.append((user, name, port))
        to = self.hosts.get((name, port))
        if not to: c.sendall(b"\5\4\0\1" + bytes(6)); return
        s = socket.create_connection(("127.0.0.1", to))
        c.sendall(b"\5\0\0\1" + bytes(6))
        pipe(c, s)

class Sam:
    def __init__(self, hosts):
        self.hosts, self.asked, self.sessions = hosts, [], []
        self.port = serve(self.handle)

    def handle(self, c):
        f = c.makefile("rb", 0)
        while l := f.readline().decode().strip():
            kv = dict(p.split("=", 1) for p in l.split() if "=" in p)
            if l.startswith("HELLO"): c.sendall(b"HELLO REPLY RESULT=OK VERSION=3.1\n")
            elif l.startswith("SESSION"): self.sessions.append(kv["ID"]); c.sendall(b"SESSION STATUS RESULT=OK DESTINATION=xx\n")
            elif l.startswith("NAMING"): c.sendall(f"NAMING REPLY RESULT=OK NAME={kv['NAME']} VALUE=DEST~{kv['NAME']}\n".encode())
            elif l.startswith("STREAM"):
                name = kv["DESTINATION"][5:]; self.asked.append((kv["ID"], name, int(kv["TO_PORT"])))
                s = socket.create_connection(("127.0.0.1", self.hosts[(name, int(kv["TO_PORT"]))]))
                c.sendall(b"STREAM STATUS RESULT=OK\n"); pipe(c, s); return
