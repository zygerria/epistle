#!/usr/bin/env python3
"""epistle with made-up accounts and mail. Uses its own PGP keyring and mailboxes, deleted at exit; mail you send
goes to a stand-in server on this machine, which delivers it to the demo accounts."""
import base64, os, shutil, signal, subprocess, sys, tempfile, time
from email.utils import formatdate

HERE = os.path.dirname(os.path.abspath(__file__))
sys.dont_write_bytecode = True
sys.path.insert(0, f"{HERE}/test")
from servers import Smtp

ROOT = tempfile.mkdtemp(prefix="epdemo")
ENV = os.environ | {"GNUPGHOME": f"{ROOT}/gnupg"}
WHO = {"home": ("sam@home.example", "direct"), "quiet": ("sam@quiet.example", "tor"), "garlic": ("sam@garlic.example", "i2p")}
n = 0

def gpg(*a, inp=None):
    return subprocess.run(["gpg", "--batch", "--pinentry-mode", "loopback", "--passphrase", "", "--trust-model", "always", *a],
                          input=inp, env=ENV, capture_output=True, check=True).stdout

def put(box, raw, folder="INBOX", ago=0, flags=None):
    global n
    n += 1
    d = f"{ROOT}/{box}/{folder}"
    t = int(time.time() - ago)
    with open(f"{d}/tmp/{n}", "wb") as f:
        f.write(raw)
    os.utime(f.name, (t, t))
    os.rename(f.name, f"{d}/new/{t}.{n}.demo" if flags is None else f"{d}/cur/{t}.{n}.demo:2,{flags}")

def mail(box, frm, subj, body, hours, flags=None, extra="", ctype="text/plain; charset=utf-8", id=None, **k):
    put(box, (f"From: {frm}\nTo: Sam <{WHO[box][0]}>\nSubject: {subj}\nDate: {formatdate(time.time() - hours * 3600)}\n"
              f"Message-ID: <{id or f'd{n}'}@demo.example>\n{extra}MIME-Version: 1.0\nContent-Type: {ctype}\n\n{body}\n").encode(), ago=hours * 3600, flags=flags, **k)

class Post(Smtp):
    """hands accepted mail to the demo accounts it is addressed to"""
    def __init__(self):
        super().__init__(tls="plain")
        box = self
        class Mails(list):
            def append(self, m):
                for name, (addr, _) in WHO.items():
                    if addr in m[1]:
                        put(name, m[2])
        box.mails = Mails()

def fill():
    ann, bo, me = "Ann Weaver <ann@friends.example>", "Bo Lindqvist <bo@friends.example>", "Sam <sam@quiet.example>"
    os.mkdir(f"{ROOT}/gnupg", 0o700)
    for k in ann, me, "Mallory <mallory@else.example>":
        gpg("--quick-gen-key", k, "default", "default", "0")
    for b in WHO:
        for f in "INBOX", "Sent", "Drafts", "Trash", "Archive":
            for s in "cur", "new", "tmp":
                os.makedirs(f"{ROOT}/{b}/{f}/{s}")

    mail("home", ann, "Cabin in March?", "Hi Sam,\n\nthe cabin is free from the 12th to the 15th. Shall I book it?\n\nAnn", 30, "S", id="cabin")
    mail("home", bo, "Re: Cabin in March?", "> the cabin is free from the 12th to the 15th.\n\nI am in. I can drive.\n\nBo", 28, "S", "In-Reply-To: <cabin@demo.example>\n", id="cabin2")
    mail("home", ann, "Re: Cabin in March?", ">> the cabin is free from the 12th to the 15th.\n> I am in. I can drive.\n\nGreat, then only Sam is missing. Press r to answer me.", 2,
         extra="In-Reply-To: <cabin2@demo.example>\nReferences: <cabin@demo.example> <cabin2@demo.example>\n")
    mail("home", '"Your Bank" <service@secure-login.example>', "Your account is locked",
         '<p>Dear customer,</p><p>please log in at <a href="http://secure-login.example/x?utm_source=mail">www.yourbank.example</a> within 24 hours.</p>'
         '<img src="http://secure-login.example/seen.gif">', 5, extra="Disposition-Notification-To: spy@secure-login.example\n", ctype="text/html; charset=utf-8")
    pdf = base64.encodebytes(b"Not really a PDF, but it saves like one.\n").decode()
    mail("home", "Print Shop <orders@prints.example>", "Your invoice 2041",
         f"--b\nContent-Type: text/plain\n\nThank you for your order. Press s to save the invoice.\n\n--b\nContent-Type: application/pdf; name=\"invoice-2041.pdf\"\n"
         f"Content-Disposition: attachment\nContent-Transfer-Encoding: base64\n\n{pdf}\n--b--", 50, "SF", ctype="multipart/mixed; boundary=b")
    mail("home", "Ferry Newsletter <news@ferry.example>", "Winter timetable", "The last boat leaves at 21:40.\n\nPress U to unsubscribe.", 90, "S",
         "List-Unsubscribe: <mailto:leave@ferry.example>\n")

    def pgp(box, frm, inner, hours, signer, encrypt):
        if encrypt:
            e = gpg("--armor", "-se", "-u", signer, "-r", me, inp=inner.encode()).decode()
            mail(box, frm, "[...]", f"--p\nContent-Type: application/pgp-encrypted\n\nVersion: 1\n\n--p\nContent-Type: application/octet-stream\n\n{e}\n--p--", hours,
                 ctype='multipart/encrypted; protocol="application/pgp-encrypted"; boundary=p')
        else:
            s = gpg("--armor", "--detach-sign", "-u", signer, inp=inner.replace("\n", "\r\n").encode()).decode()
            mail(box, frm, "Please send the file", f"--p\n{inner}\n--p\nContent-Type: application/pgp-signature\n\n{s}\n--p--", hours,
                 ctype='multipart/signed; protocol="application/pgp-signature"; micalg=pgp-sha512; boundary=p')
    pgp("quiet", ann, 'Content-Type: text/plain; charset=utf-8; protected-headers="v1"\nSubject: The surprise party\n\n'
        "This mail was encrypted, its subject too: the server only ever saw [...].\n\nAnswer with r and it stays encrypted.\n", 1, "ann@friends.example", True)
    pgp("quiet", ann, "Content-Type: text/plain; charset=utf-8\n\nIt says it is from Ann, but Mallory signed it. Look at the PGP line above.\n", 3, "mallory@else.example", False)
    mail("garlic", "Postmaster <postmaster@garlic.example>", "Welcome", "A real i2p account uses pop.postman.i2p and smtp.postman.i2p.\nThis one is only pretend.", 20)

def main():
    if not os.access(f"{HERE}/epistle", os.X_OK):
        sys.exit("run make first")
    print("Preparing the demo ...", flush=True)
    signal.signal(signal.SIGHUP, signal.SIG_IGN)    # clean up even when the window is closed
    try:
        fill()
        port = Post().port
        with open(f"{ROOT}/config", "w") as f:
            f.write(f"downloads = {ROOT}/downloads\ncontacts = {ROOT}/contacts\n")
            for b, (addr, route) in WHO.items():
                f.write(f"\n[{b}]\nname = Sam\naddress = {addr}\nin = maildir://{ROOT}/{b}\nout = smtp+plain://127.0.0.1:{port}\nroute = {route}\npassword-cmd = echo secret\n")
        with open(f"{ROOT}/contacts", "w") as f:
            f.write("".join(f"Sam ({b}) <{a}>\n" for b, (a, _) in WHO.items()) + "Ann Weaver <ann@friends.example>\n")
        return subprocess.run([f"{HERE}/epistle", "-c", f"{ROOT}/config"], env=ENV).returncode
    finally:
        subprocess.run(["gpgconf", "--kill", "all"], env=ENV, capture_output=True)
        shutil.rmtree(ROOT, ignore_errors=True)

sys.exit(main())
