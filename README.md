# Inlook Mail – an email server and client in C

A plain C, terminal-based email system that works like real email:

- **`mailserver`** is a mail server that speaks real **SMTP**, **POP3** and **IMAP** over TCP.
- **`mailclient`** is a menu-driven terminal client. It talks to the server only through those protocols, usually from another machine.
- **Attachments** (files, images, anything) are sent as standard **MIME** (`multipart/mixed`, base64), just as real mail clients send them.
- **Server copy vs local copy:**
  - **Inbox and Sent stay on the server.** The client reads them with IMAP.
  - **"Download Inbox" copies messages to the client machine with POP3.** You can leave a copy on the server or remove it.

It uses only C11 and POSIX, with no external libraries. You need `gcc` and `make`.

> **Demo only.** The mail domain is `inlook.test`. `.test` is a reserved domain, so this can never send mail to real addresses, and the server refuses to relay to any other domain. Passwords are stored and sent in plain text (there is no TLS), so don't reuse real passwords.

## How it fits together

```
  mailclient (CLIENT machine)                                   mailserver (SERVER machine)
  ./localmail/<user>/   local copies    ── SMTP :2525 send ──►   ./maildata/mail/<user>/INBOX
  ./downloads/<user>/   saved files     ── IMAP :1143 read ──►   ./maildata/mail/<user>/Sent
                                        ── POP3 :1110 copy ──►
```

| Menu action | What happens on the wire |
|---|---|
| Register | IMAP `XREGISTER` (a demo-only extension) |
| Login | IMAP `LOGIN` |
| Inbox / Sent | IMAP `SELECT` + `UID FETCH 1:* (UID FLAGS RFC822.SIZE BODY.PEEK[HEADER])` |
| Open a message | IMAP `UID FETCH n BODY[]`, which marks it `\Seen` on the server |
| Mark unread | IMAP `UID STORE n -FLAGS (\Seen)` |
| Delete | IMAP `UID STORE n +FLAGS (\Deleted)` + `EXPUNGE` |
| Compose and send | SMTP `EHLO`, `AUTH PLAIN`, `MAIL FROM`, `RCPT TO` (To, Cc and Bcc), `DATA`; then IMAP `APPEND Sent` |
| Download Inbox | POP3 `USER`/`PASS`, `UIDL`, `RETR` new messages; `DELE` too if you choose not to leave a copy |
| Show original | Prints the raw RFC 5322 / MIME message |

Both programs print every protocol line (`C:` = client, `S:` = server) with passwords masked. You can watch a message travel between the machines. In the client, menu option 6 (or `--quiet`) turns this trace off.

## Build (on each Red Hat machine)

```sh
sudo dnf install -y gcc make git
git clone <your-repo-url> email-client-server
cd email-client-server
make            # builds bin/mailserver and bin/mailclient
```

## Run

**Server machine** (for example 10.0.0.10):

```sh
./bin/mailserver
sudo firewall-cmd --permanent --add-port=2525/tcp --add-port=1110/tcp --add-port=1143/tcp
sudo firewall-cmd --reload
```

Accounts can be created from the client menu, or on the server with `./bin/mailserver adduser alice alice123`.

**Client machine** (for example 10.0.0.20). Open one terminal per user:

```sh
./bin/mailclient --server 10.0.0.10
```

Both programs can also run on one machine. The client defaults to `--server 127.0.0.1`.

To keep the server running after you log out of SSH:

```sh
nohup ./bin/mailserver > server.log 2>&1 &
pkill -f bin/mailserver        # stop it
```

## Using the client

```
1. Register a new account
2. Login
3. Protocol trace: ON
0. Exit

================ INLOOK MAIL : alice@inlook.test ================
1. Compose and send email            (SMTP)
2. Inbox                             (server copy, IMAP)
3. Sent                              (server copy, IMAP)
4. Local copies                      (on this machine)
5. Download Inbox to this machine    (POP3)
6. Protocol trace: ON
0. Logout
```

- **Compose:** enter To, Cc and Bcc (comma-separated), a Subject, and a Body that ends with a line containing only `.`. Then enter file paths to attach, one per line, with an empty line when you're done (up to 20 files, 10 MB in total).
- **Inbox, Sent or Local copies:** shows a numbered list (`N` = unread, `@` = has attachments). Type a number to open a message, then choose
  `[r] Reply  [s] Save attachment  [o] Show original  [u] Mark unread  [d] Delete  [b] Back`.
- Saved attachments go to `./downloads/<user>/`. An existing file is never overwritten; the new file gets a name like `photo(1).png`.

### Demo walkthrough

1. Register `alice`, `bob` and `carol`.
2. Log in as `bob`. Send a message to `alice@inlook.test`, Cc `carol@inlook.test`, and attach a file. Check **Sent**.
3. In a second terminal, log in as `alice`. **Inbox** shows the message as `N` (unread). Open it, save the attachment and reply.
4. As `alice`, choose **Download Inbox (POP3)**, then open **Local copies**. The message is now stored on the client machine.
5. Send to `nobody@inlook.test`. The server rejects it with `550 5.1.1 User unknown`. Sending to an outside domain gives `550 Relaying denied`.

## Options

```
mailserver [--domain inlook.test] [--data ./maildata]
           [--smtp-port 2525] [--pop3-port 1110] [--imap-port 1143]
mailserver adduser <username> <password> [--data ./maildata]

mailclient [--server 127.0.0.1] [--domain inlook.test]
           [--smtp-port 2525] [--pop3-port 1110] [--imap-port 1143]
           [--local ./localmail] [--downloads ./downloads] [--quiet]
```

If you change `--domain`, use the same value on both programs. The ports are above 1024, so neither program needs root.

## Where the data lives

```
SERVER  maildata/users.txt                         username:password
        maildata/mail/<user>/INBOX/<uid>.eml       received mail (one RFC 5322 file per message)
        maildata/mail/<user>/Sent/<uid>.eml        sent mail (saved by IMAP APPEND)
        maildata/mail/<user>/<Folder>/<uid>.flags  \Seen / \Deleted

CLIENT  localmail/<user>/<uidl>.eml                local copies downloaded with POP3
        downloads/<user>/<file>                    saved attachments
```

The `.eml` files are ordinary email files. You can read them with `cat` or open them in any mail program.

## Limits and scope

- One mail domain. Mail to other domains is rejected.
- If any recipient is rejected, the whole message is not sent, and the client shows the server's reason.
- The IMAP server supports the subset of IMAP4rev1 that this client uses (LOGIN, LIST, SELECT/EXAMINE, FETCH, STORE, SEARCH, APPEND, EXPUNGE, CLOSE, LOGOUT and the UID variants). The folders are INBOX and Sent.
- There is no TLS and no spam filtering. Both are deliberately out of scope.

## Code layout

```
common/   util.c net.c          buffers, base64, logging, TCP line I/O
server/   main.c                listener, one forked process per connection
          smtp.c pop3.c imap.c  protocol servers
          store.c               accounts and mailboxes on disk
client/   main.c                terminal menus
          mailbox.c             mailbox actions built on the protocols
          proto.c               SMTP / IMAP / POP3 client side
          mime.c                build and parse MIME messages (attachments)
```
