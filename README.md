# Inlook Mail – an email server and client in C

A plain C, terminal-based email system that works like Outlook or Gmail, built to show how email really works:

- **`mailserver`** is a mail server that speaks real **SMTP**, **POP3** and **IMAP** over TCP.
- **`mailclient`** is a menu-driven terminal client: New email, Inbox, Sent, Drafts, Trash. Every action is a real protocol exchange with the server, usually on another machine.
- **Features:**
  - Accounts with a name, a chosen address and a hashed password.
  - Reply, Reply all and Forward.
  - Conversations (threads), with deletion of one message or of a whole conversation.
  - Drafts with auto-save, editing, and Cancel that restores the original.
  - Trash with Restore, Delete permanently and Empty Trash.
  - Attachments sent as standard MIME (several per message, up to 10 MB).
  - Read/unread and replied markers, kept in sync across devices.
  - "Download Inbox to this computer" (POP3) for a separate local copy.
  - A graceful shutdown command for the server.
  - Clear messages when the server or network fails; the client reconnects by itself.

It uses only C11 and POSIX, with no external libraries. You need `gcc` and `make` (and `python3` only to run the tests).

> **Demo only.** The mail domain is `inlook.test`. `.test` is a reserved domain, so this can never send mail to real addresses, and the server refuses to relay to any other domain. Passwords are stored as salted hashes, but they travel over the network unencrypted (there is no TLS), so don't reuse real passwords.

- **[docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md)** explains every concept: TCP and ports, the three protocols, accounts and passwords, storage, threading, deletion and Trash, attachments, drafts, failures and shutdown.
- **[docs/CHANGES.md](docs/CHANGES.md)** lists the problems found in the previous version, what changed, and the test results.

## Build and run

```sh
make                      # builds bin/mailserver and bin/mailclient (no warnings)
```

**Server machine** (for example 10.0.0.10):

```sh
./bin/mailserver
```

At startup the server prints the exact command clients should use, for example:

```
2026-12-02 22:04:20  Server started successfully.
2026-12-02 22:04:20  Listening on 0.0.0.0 (all network interfaces): SMTP port 2525, POP3 port 1110, IMAP port 1143
2026-12-02 22:04:20    Clients on other machines connect with:  ./bin/mailclient --server 10.0.0.10   (eth0)
2026-12-02 22:04:20    Clients on this machine connect with:    ./bin/mailclient --server 127.0.0.1
2026-12-02 22:04:20  To stop the server, run in another terminal:  ./bin/mailserver stop
```

On Red Hat, open the ports in the firewall once:

```sh
sudo firewall-cmd --permanent --add-port=2525/tcp --add-port=1110/tcp --add-port=1143/tcp
sudo firewall-cmd --reload
```

**Client machine(s)**: open one terminal per user. Two terminals signed in as the same user act like two devices.

```sh
./bin/mailclient --server 10.0.0.10            # normal
./bin/mailclient --server 10.0.0.10 --trace    # also show every SMTP/IMAP/POP3 line
```

### Stopping the server gracefully

From **another terminal** on the server machine, in the same folder:

```sh
./bin/mailserver stop
```

The server stops accepting connections, lets each connected client finish its current command, tells it goodbye in its own protocol, closes every socket and exits. Pressing **Ctrl-C** in the server's terminal does the same. If the server was started with `--data DIR`, use `./bin/mailserver stop --data DIR`.

To keep the server running after you log out of SSH:

```sh
nohup ./bin/mailserver > server.log 2>&1 &
./bin/mailserver stop        # later, to stop it
```

### Tests

```sh
make test        # about 2 minutes; starts its own server on spare ports in a temporary folder
```

## Using the client

```
1. Create an account
2. Sign in
0. Exit
```

- **Create an account:** enter your name (`Alice Smith`), then the address you want (`alice@inlook.test`; the client checks at once that it is free), then a password typed twice. A password has 6–64 characters with at least one letter and one digit.
- **Sign in:** with your full address and password.

```
================ Inlook Mail : Alice Smith <alice@inlook.test> ================
1. New email
2. Inbox      (2 unread)
3. Sent
4. Drafts     (1)
5. Trash      (3)
6. Saved on this computer
7. Download Inbox to this computer
0. Sign out
Choose 0-7 (Enter = check for new mail):
```

- **New email** has four numbered steps (recipients, subject, text, attachments), then a review screen:
  ```
   1. Send                         5. Change message text
   2. Save as draft and close      6. Add or remove attachments
   3. Change recipients            7. Show the whole message text
   4. Change subject               8. Discard this message
  ```
  The message text ends with a line containing only `.`. The draft is saved automatically every 30 seconds. **Ctrl-C** closes the compose screen and keeps the draft.
- **Inbox / Sent** list conversations. `(3)` = messages in the conversation, `N` = unread, `R` = replied, `@` = attachment. Opening one shows the whole conversation, oldest first:
  ```
  [r] Reply  [a] Reply all  [f] Forward  [s] Save attachment  [o] Open attachment  [v] View source  [u] Mark unread
  [d] Delete a message  [c] Delete the whole conversation  [b] Back
  ```
  Add a number to act on an earlier message, for example `r 1` or `d 2`.
- **Drafts:** open a draft and press `e`. The review screen lists everything you can change. Choose **8. Cancel editing** to leave the draft exactly as it was, even if auto-save already ran.
- **Trash:** `[r] Restore` returns a message to the folder it came from (`I`/`S`/`D`). `[p] Delete permanently` and `[e] Empty Trash` erase it from the server and cannot be undone.
- **Saved on this computer:** copies made by *Download Inbox to this computer*, plus any message you wrote while the server was unreachable (marked `U`, open it and press `e` to send it).
- **Attachments** are saved to `./downloads/<user>/` and never overwrite an existing file (`photo(1).png`). Program files such as `.exe` and `.bat` are blocked. The limit is 20 files and 10 MB per message.

Every question accepts only valid answers. Anything else (letters for a number, `2.5`, `9` when the choices are 0–7, an invalid address, an over-long line) gets an explanation and is asked again.

## Options

```
mailserver [--domain inlook.test] [--data ./maildata]
           [--smtp-port 2525] [--pop3-port 1110] [--imap-port 1143]
           [--idle-timeout 300] [--trace]
mailserver stop [--data ./maildata]
mailserver adduser <address> <password> ["Full Name"] [--data ./maildata]

mailclient [--server 127.0.0.1] [--domain inlook.test]
           [--smtp-port 2525] [--pop3-port 1110] [--imap-port 1143]
           [--local ./localmail] [--downloads ./downloads]
           [--autosave 30] [--trace]
```

If you change `--domain` or a port, use the same value on both programs. All ports are above 1024, so neither program needs root.

## Where the data lives

```
SERVER  maildata/users.txt                         alice:$sha256$20000$<salt>$<hash>:Alice Smith
        maildata/mailserver.pid                    process id of the running server (for "stop")
        maildata/mail/<user>/INBOX/<uid>.eml       received mail (one RFC 5322 file per message)
        maildata/mail/<user>/Sent/<uid>.eml        sent mail (saved by IMAP APPEND)
        maildata/mail/<user>/Drafts/<uid>.eml      unsent drafts (\Draft)
        maildata/mail/<user>/Trash/<uid>.eml       deleted mail, until deleted permanently
        maildata/mail/<user>/<Folder>/<uid>.flags  \Seen \Answered \Draft \Deleted $FromSent $FromDrafts

CLIENT  localmail/<user>/<uidl>.eml                copies downloaded with POP3
        localmail/<user>/unsent-*.eml              messages written while the server was unreachable
        downloads/<user>/<file>                    saved attachments
```

Mailboxes from the previous version work unchanged. Old plain-text accounts can still sign in, and their password is replaced by a hash the first time they do.

## Code layout

```
common/   util.c      buffers, base64, files, dates
          net.c       TCP sockets, line-based connections, timeouts, shutdown-aware reads
          log.c       timestamped log lines
          validate.c  rules for addresses, names, passwords and numbers (shared by both sides)
          sha256.c    SHA-256 for password hashing
server/   main.c      listener, one process per connection, PID file, stop, graceful shutdown
          accounts.c  accounts and password hashing
          store.c     folders, messages and flags on disk
          smtp.c pop3.c imap.c   the three protocol servers
client/   main.c      start screen, accounts, menus, folders, conversations, reading
          compose.c   new email, reply, forward, drafts, attachments
          ui.c        every keyboard question (with validation) and output helpers
          mailbox.c   mailbox actions built on the protocols
          proto.c     SMTP / IMAP / POP3 client side
          mime.c      build and parse messages (attachments)
          thread.c    conversation grouping (Message-ID / References)
tests/    test_inlook.py   automated tests (make test)
docs/     HOW-IT-WORKS.md  CHANGES.md  TEST-RESULTS.txt
```
