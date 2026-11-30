# Inlook Mail – an email server and client in C

A plain C, terminal-based email system that works like Outlook-style email:

- **`mailserver`** is a mail server that speaks real **SMTP**, **POP3** and **IMAP** over TCP.
- **`mailclient`** is a menu-driven terminal client with everyday menus: New email, Inbox, Sent, Drafts, Trash. Every action is a real protocol exchange with the server, usually on another machine.
- **Features:**
  - Reply, Reply all and Forward.
  - Conversations (threads).
  - Drafts with auto-save.
  - Trash with Restore and Empty Trash.
  - Attachments sent as standard MIME.
  - Read/unread and replied markers.
- **Sync across devices.** Inbox, Sent, Drafts and Trash live on the server (IMAP), so every client signed in to the same account shows the same mailbox. "Download Inbox to this computer" makes a separate local copy (POP3).

It uses only C11 and POSIX, with no external libraries. You need `gcc` and `make`.

> **Demo only.** The mail domain is `inlook.test`. `.test` is a reserved domain, so this can never send mail to real addresses, and the server refuses to relay to any other domain. Passwords are stored and sent in plain text (there is no TLS), so don't reuse real passwords.

**[docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md)** explains every feature: the protocols, Trash, Reply all, sync, attachments, threading and drafts, and how each is built.

## How it fits together

```
  mailclient (CLIENT machine)                                   mailserver (SERVER machine)
                                        ── SMTP :2525 send ──►   ./maildata/mail/<user>/INBOX
  ./localmail/<user>/   local copies    ── IMAP :1143 mailbox ─►                       /Sent
  ./downloads/<user>/   saved files     ── POP3 :1110 download ►                       /Drafts
                                                                                      /Trash
```

| On screen | What happens on the wire |
|---|---|
| Create an account | IMAP `XREGISTER` (a demo-only extension) |
| Sign in | IMAP `LOGIN` |
| Menu counts, "New mail has arrived" | IMAP `STATUS INBOX (MESSAGES UNSEEN UIDNEXT)`, `STATUS Drafts`, `STATUS Trash` |
| Inbox / Sent (as conversations) | IMAP `SELECT` + `UID FETCH 1:* (UID FLAGS RFC822.SIZE BODY.PEEK[HEADER])` |
| Open a message | IMAP `UID FETCH n BODY[]`, which marks it `\Seen` on the server |
| Mark unread | IMAP `UID STORE n -FLAGS (\Seen)` |
| New email / Reply / Reply all / Forward | SMTP `EHLO`, `AUTH PLAIN`, `MAIL FROM`, `RCPT TO` (To, Cc and Bcc), `DATA`; then IMAP `APPEND Sent`, remove the draft, `STORE +FLAGS (\Answered)` on the original |
| Save draft / auto-save | IMAP `APPEND Drafts (\Draft)`, then `UID EXPUNGE` of the previous copy |
| Delete | IMAP `UID MOVE n Trash` (plus a keyword that remembers the folder) |
| Restore | IMAP `UID MOVE n Inbox` (or `Sent` / `Drafts`) |
| Delete permanently / Empty Trash | IMAP `UID STORE … +FLAGS (\Deleted)` + `UID EXPUNGE` |
| Download Inbox to this computer | POP3 `USER`/`PASS`, `UIDL`, `RETR` new messages; `DELE` too if you don't keep a copy |
| View source | Prints the raw RFC 5322 / MIME message |

The screens show no protocol details. Start the client with **`--trace`** to print every protocol line (`C:` = client, `S:` = server, passwords masked) and watch a message travel between the machines. The server always prints its side.

## Build (on each Red Hat machine)

```sh
sudo dnf install -y gcc make git
git clone <your-repo-url> email-client-server
cd email-client-server
make            # builds bin/mailserver and bin/mailclient
```

## Run

**Server machine** (for example 10.0.0.10; `hostname -I` shows its address):

```sh
./bin/mailserver
sudo firewall-cmd --permanent --add-port=2525/tcp --add-port=1110/tcp --add-port=1143/tcp
sudo firewall-cmd --reload
```

Accounts can be created from the client, or on the server with `./bin/mailserver adduser alice alice123`.

**Client machine** (for example 10.0.0.20). Open one terminal per user, or two terminals for the same user to see sync:

```sh
./bin/mailclient --server 10.0.0.10            # normal
./bin/mailclient --server 10.0.0.10 --trace    # also show SMTP/IMAP/POP3 lines
```

Both programs can also run on one machine. The client defaults to `--server 127.0.0.1`.

To keep the server running after you log out of SSH:

```sh
nohup ./bin/mailserver > server.log 2>&1 &
pkill -x mailserver        # stop it
```

## Using the client

```
================ Inlook Mail : alice@inlook.test ================
1. New email
2. Inbox      (2 unread)
3. Sent
4. Drafts     (1)
5. Trash      (3)
6. Saved on this computer
7. Download Inbox to this computer
0. Sign out
(Press Enter to check for new mail)
```

- **New email:**
  1. Enter To, Cc and Bcc (comma-separated) and a Subject.
  2. Type the text, ending with a line containing only `.`.
  3. Enter file paths to attach, one per line, with an empty line when done.
  4. Choose `[s] Send`, `[d] Save as draft and close`, or `[x] Discard`.

  The draft is saved to Drafts automatically every 30 seconds. **Ctrl-C** closes the compose screen and keeps the draft.
- **Inbox / Sent** list conversations. `(3)` = messages in the conversation, `N` = unread, `R` = replied, `@` = attachment. Opening one shows the whole conversation, oldest first, with
  `[r] Reply  [a] Reply all  [f] Forward  [s] Save attachment  [o] Open attachment  [v] View source  [u] Mark unread  [d] Delete  [b] Back`.
  Add a number to act on an earlier message, for example `r 1`.
- **Drafts:** open a draft and press `[e] Edit and send`. Press Enter to keep each value.
- **Trash:** `[r] Restore` returns a message to the folder it came from (shown as `I`/`S`/`D`). `[p] Delete permanently` and `[e] Empty Trash` cannot be undone.
- **Saved on this computer:** copies made by *Download Inbox to this computer*. They can be read without the server.
- **Attachments:**
  - Saved files go to `./downloads/<user>/`. An existing file is never overwritten (`photo(1).png`).
  - Program files such as `.exe` and `.bat` are blocked, as in Outlook.
  - The limit is 20 files and 10 MB per message.

### Demo walkthrough

1. Create `alice`, `bob` and `carol`.
2. As `bob`, send a message to `alice@inlook.test`, Cc `carol@inlook.test`, Bcc yourself, with a file attached.
3. As `alice` (second terminal), the Inbox shows it as `N`. Open it, save the attachment, then press `a` (Reply all). Bob and Carol both receive the reply, and the original now shows `R`.
4. As `bob`, the Inbox shows `(2) Re: …`. Open it to see the conversation: his original from Sent and Alice's reply. Reply again: it becomes `(3)`.
5. Start a new email, type half of it, then press Ctrl-C. It is in Drafts. Sign in as the same user in another terminal: the draft is there too. Finish it with `e`.
6. Delete a conversation. It is in Trash. Restore it, delete it again, then Empty Trash.
7. **Sync:** sign in as `alice` in two terminals. Read or delete a message in one, then press Enter at the menu in the other. The counts and lists match.
8. Send to `nobody@inlook.test`. The client shows *"There is no mailbox called nobody@inlook.test"* and keeps the message in Drafts.

## Options

```
mailserver [--domain inlook.test] [--data ./maildata]
           [--smtp-port 2525] [--pop3-port 1110] [--imap-port 1143]
mailserver adduser <username> <password> [--data ./maildata]

mailclient [--server 127.0.0.1] [--domain inlook.test]
           [--smtp-port 2525] [--pop3-port 1110] [--imap-port 1143]
           [--local ./localmail] [--downloads ./downloads]
           [--autosave 30] [--trace]
```

If you change `--domain`, use the same value on both programs. The ports are above 1024, so neither program needs root.

## Where the data lives

```
SERVER  maildata/users.txt                         username:password
        maildata/mail/<user>/INBOX/<uid>.eml       received mail (one RFC 5322 file per message)
        maildata/mail/<user>/Sent/<uid>.eml        sent mail (saved by IMAP APPEND)
        maildata/mail/<user>/Drafts/<uid>.eml      unsent drafts (\Draft)
        maildata/mail/<user>/Trash/<uid>.eml       deleted mail, until deleted permanently
        maildata/mail/<user>/<Folder>/<uid>.flags  \Seen \Answered \Draft \Deleted $FromSent $FromDrafts

CLIENT  localmail/<user>/<uidl>.eml                copies downloaded with POP3
        downloads/<user>/<file>                    saved attachments
```

The `.eml` files are ordinary email files. Attachments are stored inside them as MIME, as real mail servers store them. Folders are created on first use, so data from earlier versions works unchanged.

## Limits and scope

- One mail domain. Mail to other domains is rejected.
- If any recipient is rejected, the whole message is not sent. The client explains why and keeps the message in Drafts.
- The IMAP server supports what this client uses: LOGIN, LIST, STATUS, SELECT/EXAMINE, FETCH, STORE, SEARCH, APPEND, COPY, MOVE, EXPUNGE, CLOSE and LOGOUT, the UID variants, and UIDPLUS/MOVE/SPECIAL-USE. The folders are INBOX, Sent, Drafts and Trash.
- Clients pick up changes when a screen is refreshed (press Enter at the menu). Push (IMAP IDLE) is not implemented; see the docs.
- There is no TLS and no spam filtering. Both are deliberately out of scope.

## Code layout

```
common/   util.c net.c          buffers, base64, logging, TCP line I/O
server/   main.c                listener, one forked process per connection
          smtp.c pop3.c imap.c  protocol servers
          store.c               accounts, folders and flags on disk
client/   main.c                terminal menus, compose, conversations, drafts, trash
          mailbox.c             mailbox actions built on the protocols
          thread.c              conversation grouping (Message-ID / References)
          proto.c               SMTP / IMAP / POP3 client side
          mime.c                build and parse MIME messages (attachments)
docs/     HOW-IT-WORKS.md       explanation of every feature
```
