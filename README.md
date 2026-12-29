# epistle

A small mail client for the terminal, in C, with a screen drawn by [ratatui](https://ratatui.rs). It speaks IMAP, POP3, SMTP and Maildir, does PGP, and gives every
account its own network: direct, Tor, i2p or any SOCKS5 proxy.

![an inbox with an open mail next to it](docs/mail.png)

    make && ./epistle          first start shows a login screen
    make install               to /usr/local/bin
    ./demo.py                  try it with made-up accounts and mail; nothing leaves this machine

It needs OpenSSL 3 and, for PGP, the `gpg` program. Building it takes a C compiler and Rust 1.88 or newer; the first `make`
downloads ratatui and what it needs, in the versions fixed in `screen/Cargo.lock`.

    epistle                    read and write mail
    epistle add                log in to another account
    epistle password           enter your passwords again, after a change or a typing mistake
    epistle check              connect and log in to every account, and say what is wrong
    epistle -a FILE ADDRESS    write a mail; mailto: links work too

`?` lists every key and runs the one you pick. The usual ones:

| Key | |
|---|---|
| `j` `k`, arrows, `^D` `^U` | move; Right or `Enter` opens, Left or `q` goes back |
| `n` | next unread mail, in any folder of any account |
| `Space` | in a mail: reads on, and at its end goes to the next unread one. In the list: marks |
| `^K` or `c` | go to any folder: type a few letters, such as `work dra` |
| `1` to `9` | the inbox of that account |
| `m` `r` `R` `f` | write, reply, reply to all, forward |
| `d` `a` `M` | delete, archive, move |
| `z` | take that back |
| `o` `s` | open or save links and files |
| `/` | search; `from:ann since:2026-03 is:unread` narrows it |

`z` works for ten seconds, or until you leave the folder: only then is the server told. Deleting from the trash is for good and asks first.

In a window of about 154 columns or more, the open mail stands next to the list instead of in its place. Only mail you open is fetched.

The mouse works too: click folders, mails, buttons, links and files, click the left edge of a mail to mark it, and scroll.
Hold Shift to select text as usual. All colours are the terminal's own, so its theme applies.

## Accounts

![the login screen, with Tor picked for the new account](docs/login.png)

The first start shows a login screen: type your address and password, pick direct, Tor or i2p, and epistle fills in the servers
and tries them. Only a login that works is saved; when the server cannot be reached, you may save it untried. The password
itself is offered to be saved encrypted under a passphrase of your choice, never in the file below. From then on the passphrase is all you type, once for all accounts. While you type or paste, its length is shown, and
Tab shows the password itself until the next key. `epistle password` enters passwords anew and saves them only once the server
has accepted them. Forgotten passphrase: delete `~/.config/epistle/config.passwords` and start over.

`~/.config/epistle/config`:

    editor = nvim

    [work]
    name = Ann Example
    address = ann@example.org
    in = imaps://imap.example.org
    out = smtps://smtp.example.org
    password-cmd = pass show mail/work

    [quiet]
    address = ann@riseup.net
    in = imaps://mail.riseup.net
    out = smtps://mail.riseup.net
    route = tor

    [garlic]
    address = ann@mail.i2p
    user = ann
    in = pop3+plain://pop.postman.i2p
    out = smtp+plain://smtp.postman.i2p

| Setting | Meaning |
|---|---|
| `in` | `imaps://` `imap://` (STARTTLS) `pop3s://` `pop3://` `maildir:///folder` |
| `out` | `smtps://` `smtp://` (STARTTLS) |
| `+plain` | no TLS; accepted only for .onion, .i2p and this machine |
| `route` | `direct` `tor` `i2p` `socks`; .onion and .i2p servers choose it by themselves |
| `proxy` | `host:port`; default 127.0.0.1:9050 for Tor, 127.0.0.1:7656 (SAM) for i2p |
| `password-cmd` | only when a password manager should supply it: a command that prints it. `password =` is refused |
| `auth` | `password`, or `xoauth2`: then `password-cmd` prints an access token |
| `user` `aliases` `name` `signature` | login name, further addresses (`a@x, b@x`), your name, a text file |
| `pin` | SHA-256 of a server certificate, replaces the check against authorities; `epistle check` prints it |
| `key` `sign` `encrypt` | PGP key to use; sign always (no); encrypt when every recipient has a key (yes) |
| `save-sent` `mark-read` `pop-delete` | yes, yes, no |
| `check` | minutes between looks when the server cannot push (5) |
| `inbox` `sent` `drafts` `trash` `archive` `junk` | folder names, when the server does not tell |

Before the first `[account]`: `editor`, `browser`, `copy-cmd`, `downloads`, `contacts` (one address per line, Tab
completes them), and `bind = x archive` (names are in the help).

### Providers

The login screen knows Gmail, Outlook, Yahoo, iCloud, Fastmail, Proton (through their Bridge), GMX, AOL, Zoho, Disroot,
Riseup, Posteo, mailbox.org, cock.li and Postman (i2p). Others work with their server names. Most big ones want an *app password*.

- **Outlook** takes no passwords from mail programs, only OAuth. epistle can use a token but not fetch one: put a helper
  such as `mutt_oauth2.py` or `oama` in `password-cmd` and set `auth = xoauth2`.
- **Riseup over its onion**: `in = imaps://` and `out = smtps://` with the name from riseup.net/tor. The certificate names
  another host, so the login screen shows its fingerprint and asks. Compare it before you trust it. It is saved as `pin =`.
- **Tuta** has no IMAP or SMTP, so no other mail program can use it.

## What it does for your privacy

![an encrypted mail, read over Tor](docs/pgp.png)

- **One account, one network, no fallback.** If Tor or i2p is down, the account is offline. Names are resolved inside Tor,
  and each account has its own Tor circuit and its own i2p identity.
- **No readable passwords.** STARTTLS must succeed. A server that hides it, or slips in text before it, is hung up on.
  Saved passwords are encrypted (scrypt, AES-256-GCM), and one is never given to another server than it was saved for.
- **Sent mail says little.** No program name, host name, local address or time zone. The Message-ID is random. Place and
  camera data is removed from JPEG and PNG attachments (`i` keeps it).
- **Encrypted mail hides the subject**, and Bcc recipients even from each other. Drafts of it are stored encrypted. An answer to
  encrypted mail stays encrypted unless you confirm otherwise.
- **Reading tells nobody.** Remote pictures are never loaded, read receipts never sent, tracking parts are cut from links, and
  a link whose text names another site is marked `[1!]`. For Tor and i2p accounts links are copied, not opened, unless you set `browser`.
- **PGP verdicts sit in the header**, where the text of a mail cannot imitate them, and say when the signer is not the sender.
  Keys are never fetched unasked.
- **Little stays behind.** Mail is kept in memory only (except POP3 and Maildir). Temporary files are private and removed at
  exit; no core dumps.

What it cannot do: your provider still sees who writes to whom and when, and unencrypted mail in full. Your editor
may keep its own swap and undo files: with vim, `editor = vim -n -i NONE --cmd 'set noundofile'`.

## Next to mutt and aerc

Read from their source: aerc `e1e2c42`, mutt `e370704`.

| | epistle | aerc | mutt |
|---|---|---|---|
| Tor, i2p, SOCKS per account | yes | no | no |
| Encrypted subject | yes | no | yes, off by default |
| Host name in what you send | never | optional | in EHLO and Message-ID, unless changed |
| Photo metadata removed | yes | no | no |
| Screen stays usable while the network is slow | yes | yes | no |
| Threads, server search, drafts, several accounts | yes | yes | yes |
| Undo a move or delete | yes | no | delete, until the folder is synced |
| S/MIME | no | no | yes |
| notmuch, JMAP | no | yes | no |
| Scoring, macros, hooks, templates, tabs | no | some | most |
| Offline copy of IMAP mail | no | headers, optional | optional |

## Limits

Each folder shows its newest 200 mails and loads more at the end of the list. A search returns at most 500. Addresses must be ASCII. Mail
over 100 MB is refused.

## Tests

`make check` runs known answers and 20,000 broken mails under AddressSanitizer. `test/live.py` runs the program
in a terminal against a real Dovecot, with stand-ins for SMTP, Tor and i2p; `DOVE` names a folder with that Dovecot's
certificates, mailboxes and configuration.

## License

GPL-3.0-or-later. The full text is in [LICENSE](LICENSE).
