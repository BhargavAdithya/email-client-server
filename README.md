# Inlook Mail – a small email server and web client in C

A demo email system that works like real email:

- A **mail server** (`mailserver`) speaks real **SMTP**, **POP3** and **IMAP** over TCP.
- A **mail client** (`mailclient`) serves a web UI in your browser. It talks to the server only through those protocols.
- **Attachments** (files, images) travel as standard **MIME** (`multipart/mixed`, base64), just as Gmail or Outlook send them.
- **Server copy vs local copy:**
  - **Inbox and Sent stay on the server.** The client reads them with IMAP.
  - **"Download with POP3"** copies the Inbox to the client machine. You can keep a copy on the server or remove it.

Everything is plain C11 and POSIX, with no external libraries. You only need `gcc` and `make`.

> **Demo only.** The mail domain is `inlook.test`. `.test` is a reserved domain, so this can never send mail to real addresses. The server refuses to relay to any other domain. Passwords are stored and sent in plain text (there is no TLS), so don't reuse real passwords.

## How it fits together

```
                 HTTP :8080                         SMTP :2525  (send)
 Browser  ───────────────────►  mailclient   ───── IMAP :1143  (server copy: Inbox, Sent) ─────►  mailserver
 (any PC)                       CLIENT host  ───── POP3 :1110  (download → local copy)             SERVER host
                                ./localmail/<user>/*.eml                                            ./maildata/
```

| What you do in the UI | What happens on the wire |
|---|---|
| Create account | IMAP `XREGISTER` (a demo-only extension) |
| Sign in | IMAP `LOGIN` |
| Open Inbox / Sent | IMAP `SELECT` + `UID FETCH 1:* (UID FLAGS RFC822.SIZE BODY.PEEK[HEADER])` |
| Read a message | IMAP `UID FETCH n BODY[]`, which marks it `\Seen` on the server |
| Mark as unread | IMAP `UID STORE n -FLAGS (\Seen)` |
| Delete | IMAP `UID STORE n +FLAGS (\Deleted)` + `EXPUNGE` |
| Send (with attachments) | SMTP `EHLO`, `AUTH PLAIN`, `MAIL FROM`, `RCPT TO` (To/Cc/Bcc), `DATA`; then IMAP `APPEND Sent` |
| Download with POP3 | POP3 `USER`/`PASS`, `UIDL`, `RETR` new messages; `DELE` too if you untick "Leave a copy on the server" |
| Show original | Shows the raw RFC 5322 / MIME message |

Both programs print every protocol line (`C:` = client, `S:` = server) with passwords masked. You can watch a message travel between the two machines.

## Build (on each Red Hat machine)

```sh
sudo dnf install -y gcc make git
git clone <your-repo-url> email-client-server
cd email-client-server
make            # builds bin/mailserver and bin/mailclient
```

## Run

### 1. Server machine (for example 10.0.0.10)

```sh
cd email-client-server
./bin/mailserver
# optional: create accounts from the command line instead of the web page
./bin/mailserver adduser alice alice123
```

Open the mail ports in the firewall:

```sh
sudo firewall-cmd --permanent --add-port=2525/tcp --add-port=1110/tcp --add-port=1143/tcp
sudo firewall-cmd --reload
```

### 2. Client machine (for example 10.0.0.20)

```sh
cd email-client-server
./bin/mailclient --server 10.0.0.10
sudo firewall-cmd --permanent --add-port=8080/tcp && sudo firewall-cmd --reload
```

### 3. Use it

Open **http://10.0.0.20:8080** in a browser. Create two accounts, for example `alice` and `bob`, sign in as one, and send mail to `bob@inlook.test`. Open a second browser, or a private window, to be signed in as the other user at the same time.

To keep them running after you log out of SSH:

```sh
nohup ./bin/mailserver > server.log 2>&1 &
nohup ./bin/mailclient --server 10.0.0.10 > client.log 2>&1 &
# stop:  pkill -f bin/mailserver   /   pkill -f bin/mailclient
```

Both programs can also run on one machine. The client defaults to `--server 127.0.0.1`.

## Options

```
mailserver [--domain inlook.test] [--data ./maildata]
           [--smtp-port 2525] [--pop3-port 1110] [--imap-port 1143]
mailserver adduser <username> <password> [--data ./maildata]

mailclient --server HOST [--domain inlook.test] [--http-port 8080]
           [--smtp-port 2525] [--pop3-port 1110] [--imap-port 1143]
           [--local ./localmail] [--web ./web]
```

If you change `--domain`, use the same value on both programs. The ports are above 1024, so neither program needs root.

## Where the data lives

**Server machine (server copy):**

```
maildata/users.txt                      username:password
maildata/mail/<user>/INBOX/<uid>.eml    received messages (one RFC 5322 file each)
maildata/mail/<user>/Sent/<uid>.eml     sent messages (saved by IMAP APPEND)
maildata/mail/<user>/<Folder>/<uid>.flags   \Seen / \Deleted
```

**Client machine (local copy):**

```
localmail/<user>/<uidl>.eml             messages downloaded with POP3
```

The `.eml` files are ordinary email files. You can open them with `cat` or import them into any mail program.

## Limits and scope

- One mail domain. Mail to other domains is rejected (`550 Relaying denied`).
- Attachments are limited to 10 MB in total per message (the SMTP server accepts up to 25 MB).
- The IMAP server supports the subset of IMAP4rev1 this client uses: LOGIN, LIST, SELECT/EXAMINE, FETCH, STORE, SEARCH, APPEND, EXPUNGE, CLOSE and LOGOUT, with UID variants. The folders are INBOX and Sent.
- There is no TLS and no spam filtering. Both are deliberately out of scope for this demo.

## Code layout

```
common/   util.c  net.c         buffers, base64, logging, TCP line I/O
server/   main.c                listener, fork per connection
          smtp.c pop3.c imap.c  protocol servers
          store.c               accounts and mailboxes on disk
client/   main.c http.c         web server for the UI (thread per request)
          api.c                 UI actions → protocol calls
          proto.c               SMTP / IMAP / POP3 client side
          mime.c                build and parse MIME messages
web/      index.html style.css app.js
```
