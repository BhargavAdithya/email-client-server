# How Inlook Mail works

This document explains how the system works, in the order you would meet the ideas. Run the client with `--trace` (and the server with `--trace`) to watch every protocol line (`C:` = client, `S:` = server) while you try a feature.

1. [TCP connections and ports](#1-tcp-connections-and-ports)
2. [The three protocols](#2-the-three-protocols)
3. [Accounts, sign-up and sign-in](#3-accounts-sign-up-and-sign-in)
4. [Storage: where mail lives](#4-storage-where-mail-lives)
5. [Conversations (threading)](#5-conversations-threading)
6. [Deleting, Trash and Restore](#6-deleting-trash-and-restore)
7. [Attachments](#7-attachments)
8. [Writing, drafts and editing](#8-writing-drafts-and-editing)
9. [Synchronisation across devices](#9-synchronisation-across-devices)
10. [When things go wrong](#10-when-things-go-wrong)
11. [Shutting down](#11-shutting-down)
12. [The server log](#12-the-server-log)
13. [Input validation](#13-input-validation)

---

## 1. TCP connections and ports

### Sockets, step by step

All communication uses **TCP**, which gives a reliable, ordered stream of bytes between two programs. The code is in `common/net.c`.

| Server (`server/main.c`) | Client (`client/proto.c`) |
|---|---|
| `socket()` creates an endpoint | `getaddrinfo()` turns `--server` into an address |
| `setsockopt(SO_REUSEADDR)`: a restarted server can take the port again at once | `socket()` |
| `bind()` to `0.0.0.0:<port>`: all network interfaces | `connect()` performs the TCP handshake (SYN, SYN-ACK, ACK) |
| `listen()`: the kernel may queue up to 64 waiting connections | |
| `select()` waits until one of the three ports has a new connection | |
| `accept()` returns a new socket for that one client | |
| `fork()`: a child process serves the client, and the parent waits for the next one | |
| `send()`/`recv()` lines until one side says goodbye | `send()`/`recv()` lines |
| `close()`: TCP sends FIN, and the other side sees "connection closed" | `close()` |

**Why `0.0.0.0`.** Binding to `127.0.0.1` would accept only connections from the same machine. `0.0.0.0` accepts connections arriving on every interface, which is what lets a client on another machine connect. At startup the server lists its real addresses (for example `--server 10.0.0.10`) so you know what to type on the client machines.

**One process per client.** Every accepted connection gets its own process (`fork`). Many clients are served at once, and a problem in one conversation cannot disturb another. Processes that share files use file locks (`flock`) and atomic renames, so two clients delivering mail at the same moment never collide. The tests run 20 SMTP sessions at the same moment and check that every message is delivered with its own number. The server accepts at most 100 connections at a time and politely refuses more (`421 Too many connections`).

### Ports

A port number tells the receiving machine which program a connection is for. One server program listens on three ports, one per protocol:

| Port | Protocol | Purpose | Standard port |
|---|---|---|---|
| **2525** | SMTP | Sending mail (New email, Reply, Forward) | 25 / 587 |
| **1143** | IMAP | Working on the mailbox stored on the server: folders, reading, flags, Trash, Drafts | 143 |
| **1110** | POP3 | Downloading the Inbox to one computer | 110 |

Real servers use the standard ports, but ports below 1024 need root privileges on Linux, so this project adds 1000 or so to each. Change them with `--smtp-port` and the related options, using the same values on both programs.

### Lines over a byte stream

SMTP, IMAP and POP3 are **text protocols**: each command and each reply is a line ending in CRLF (`\r\n`). TCP does not know about lines. One `recv()` may return half a line or three lines at once. `conn_t` in `net.c` keeps a buffer and hands out complete lines (`conn_getline`). In the other direction, `send()` may accept only part of the data, so `conn_send` loops until everything has been sent (**partial writes**).

A message itself is sent in one of two ways:
- **Line by line, ending with a line containing only `.`** (SMTP `DATA`, POP3 `RETR`). A line of the message that starts with `.` gets a second dot ("dot-stuffing"), and the receiver removes it.
- **As a counted block** (an IMAP *literal*: `{5120}` followed by exactly 5120 bytes). The receiver reads exactly that many bytes.

### The client opens a new connection for each action

The client connects, does one action (for example "list the Inbox"), says goodbye and closes the connection. It never keeps a long-lived connection. Because of this:
- a server restart never leaves the client holding a dead connection; the next action simply connects again;
- every screen shows what is on the server right now.

The cost is one TCP and IMAP sign-in per action, which is negligible on a local network.

---

## 2. The three protocols

Email uses separate protocols for sending and for reading. In real email your SMTP server passes a message to the recipient's SMTP server, and the recipient reads it with IMAP or POP3. Here one server does both, because everyone is on `@inlook.test`.

### SMTP: sending (RFC 5321, AUTH PLAIN from RFC 4954)

```
S: 220 inlook.test ESMTP Inlook mail server ready
C: EHLO laptop
S: 250-inlook.test Hello laptop [10.0.0.20:51234]
S: 250-SIZE 26214400
S: 250-AUTH PLAIN
S: 250 ENHANCEDSTATUSCODES
C: AUTH PLAIN ********                 (base64 of "\0alice@inlook.test\0password")
S: 235 2.7.0 Authentication successful
C: MAIL FROM:<alice@inlook.test> SIZE=1234
S: 250 2.1.0 Sender <alice@inlook.test> OK
C: RCPT TO:<bob@inlook.test>           (once per To, Cc and Bcc address)
S: 250 2.1.5 Recipient <bob@inlook.test> OK
C: DATA
S: 354 End data with <CR><LF>.<CR><LF>
C: <the message>  .
S: 250 2.0.0 OK: message 3f9a... delivered to 1 recipient(s)
C: QUIT
S: 221 2.0.0 Bye
```

Rules the server enforces: you must sign in; you can send only as yourself (`553`); recipients must exist (`550 User unknown`) and be in `@inlook.test` (`550 Relaying denied`); a message may be at most 25 MB (`552`), and the `SIZE=` in `MAIL FROM` lets the server refuse a big message before it is sent. Each recipient gets **their own copy** in their INBOX.

### IMAP: the mailbox stays on the server (RFC 3501)

```
C: A001 LOGIN "alice@inlook.test" "********"
C: A002 SELECT INBOX                          -> * 5 EXISTS, UIDVALIDITY, UIDNEXT
C: A003 UID FETCH 1:* (UID FLAGS RFC822.SIZE BODY.PEEK[HEADER])   the list (headers only)
C: A004 UID FETCH 42 (BODY[])                 open message 42 (also sets \Seen)
C: A005 UID STORE 42 -FLAGS.SILENT (\Seen)    mark unread
C: A006 UID MOVE 42 Trash                     delete -> Trash
C: A007 APPEND Drafts (\Seen \Draft) {812}    store a draft
C: A008 STATUS INBOX (MESSAGES UNSEEN UIDNEXT)   counters for the menu
C: A009 LOGOUT
```

Every command starts with a **tag** (`A001`), and the server's final reply repeats it (`A001 OK ...`), so the client knows which command an answer belongs to. Lines starting with `*` are extra information sent before that final reply. Messages are addressed by **UID**, a number that never changes and is never reused in a folder, so two devices can safely act on the same message.

### POP3: download and take home (RFC 1939)

```
C: USER alice@inlook.test     C: PASS ********
C: UIDL                       list of stable ids, to skip what was downloaded before
C: RETR 3                     download message 3
C: DELE 3                     mark it for deletion
C: QUIT                       only now are marked messages really removed
```

POP3 knows only the Inbox, and it has three states: authorization, transaction, and update. **The update state happens only on `QUIT`.** If the connection breaks before `QUIT`, nothing is deleted, so an interrupted download never loses mail. The tests check this by dropping a session after `DELE`. While a POP3 session is open, the Inbox is locked against a second POP3 session (`-ERR [IN-USE]`).

### IMAP or POP3?

| | IMAP | POP3 |
|---|---|---|
| Where mail lives | On the server; every device works on the same copy | Copied to one computer |
| Folders | INBOX, Sent, Drafts, Trash | Inbox only |
| Read/replied flags | Stored on the server, so every device sees them | None |
| Deleting | Moves to Trash, or `\Deleted` + `EXPUNGE` | `DELE` + `QUIT` removes it from the server for every device |
| In this client | Everything except option 7 | Option 7, *Download Inbox to this computer* |

### How standard is it?

These are **real implementations of the standard protocols**, not look-alikes: the commands, replies, states and data formats follow the RFCs, and the tests talk to the server over raw sockets exactly as any client would. They are **subsets**, implementing what a mail client needs:

- **SMTP:** EHLO/HELO, AUTH PLAIN, MAIL (with SIZE), RCPT, DATA, RSET, NOOP, VRFY, HELP, QUIT. Not implemented: STARTTLS (encryption) and delivery to other servers (MX lookup and relaying).
- **POP3:** USER, PASS, STAT, LIST, UIDL, RETR, DELE, RSET, NOOP, CAPA, QUIT. Not implemented: TOP, APOP, STLS.
- **IMAP:** LOGIN, LIST/LSUB, STATUS, SELECT/EXAMINE, FETCH (UID, FLAGS, RFC822.SIZE, headers, whole message), STORE, SEARCH (SEEN/UNSEEN/DELETED), APPEND, COPY, MOVE, EXPUNGE, CLOSE, LOGOUT, and the UID forms of these; extensions UIDPLUS, MOVE and SPECIAL-USE. Not implemented: IDLE (push), creating or renaming folders, BODYSTRUCTURE/ENVELOPE, partial fetches, full SEARCH, STARTTLS.
- **Non-standard additions**, clearly marked with an `X`, which is how IMAP names private extensions: `XREGISTER` (sign-up), `XCHECK` (is an address free?) and `XWHOAMI` (the signed-in user's display name). A real provider does sign-up on a web page instead.

A standard program such as Thunderbird could probably do basic reading and sending against this server, but that has not been tested, so no compatibility is claimed.

---

## 3. Accounts, sign-up and sign-in

### Sign-up

1. **Name**: what people see in your `From:` line, e.g. `"Alice Smith" <alice@inlook.test>`. Allowed: letters in any language, digits, spaces and `. ' -`.
2. **Email address**: you choose the whole address. It must end in `@inlook.test`, and the part before `@` may use `a-z 0-9 . _ -`. As soon as you type it, the client asks the server whether it is free (`XCHECK`), so you learn before choosing a password.
3. **Password**: 6–64 characters with at least one letter and one digit, typed twice. It is not shown on screen.

The client sends `XREGISTER "alice@inlook.test" "password" "Alice Smith"`. The server checks every rule again; it never trusts the client. It then stores the account under a lock, so two people registering the same address at the same moment cannot both succeed.

### How passwords are stored (`server/accounts.c`)

The server never stores the password. `users.txt` contains:

```
alice:$sha256$20000$9c41...e2$02a6c6...583:Alice Smith
      ^method ^rounds ^salt    ^hash       ^display name
```

- **Hash:** a one-way function. You can compute the hash from the password but not the password from the hash.
- **Salt:** 16 random bytes, different for every account. Two users with the same password get different hashes, and precomputed "rainbow tables" are useless.
- **20,000 rounds:** the hash is applied 20,000 times. Checking one password takes a few milliseconds, but an attacker with a stolen `users.txt` must spend that time on **every** guess.

At sign-in the server hashes what you typed with your stored salt and compares the result, in constant time so the comparison cannot leak information. A wrong password costs a one-second pause, so guessing over the network is slow. Production servers use bcrypt, scrypt or Argon2, which follow the same idea with stronger tuning. SHA-256 is written out in `common/sha256.c` to keep the project free of libraries.

### Sign-in

You type your full address and password. The client signs in over IMAP (`LOGIN "alice@inlook.test" "..."`) and then asks `XWHOAMI` for your display name. SMTP (`AUTH PLAIN`) and POP3 (`USER`) accept the same full address. If either the address or the password is wrong, the message is the same, *"Incorrect email address or password"*: saying which one was wrong would tell an attacker which addresses exist. After three failures you return to the start menu.

**What still travels in clear text:** without TLS, the password crosses the network readable to anyone who can capture traffic. Real servers wrap all three protocols in TLS (ports 465/993/995 or STARTTLS). This is the main thing this demo deliberately leaves out.

---

## 4. Storage: where mail lives

There is no database. The server stores mail the way real servers such as Dovecot do: one file per message and one folder per mailbox folder.

```
maildata/users.txt                          accounts (hashed passwords)
maildata/mail/<user>/<Folder>/<uid>.eml     the message, exactly as received (RFC 5322 + MIME)
maildata/mail/<user>/<Folder>/<uid>.flags   \Seen \Answered \Draft \Deleted $FromSent $FromDrafts
maildata/mail/<user>/<Folder>/.uidnext      next UID to hand out (allocated under a file lock)
maildata/mail/<user>/<Folder>/.uidvalidity  identifies this folder's UID numbering
```

**Every user has their own copy of every message.** When Bob sends a message to Alice and Carol, the server writes three files: one in Alice's INBOX, one in Carol's INBOX, and (through the client's IMAP `APPEND`) one in Bob's Sent. This is how real mail servers work, and it is why one person's deletions can never affect anyone else (section 6).

Writes are **atomic**: the server writes a temporary file and renames it into place. A crash therefore never leaves a half-written message, and a message whose sender disconnects in the middle of `DATA` is never stored at all.

---

## 5. Conversations (threading)

### The headers that link messages

| Header | Set by | Meaning |
|---|---|---|
| `Message-ID: <unique@inlook.test>` | Every message | This message's permanent, worldwide-unique ID |
| `In-Reply-To: <id>` | Replies | The message being answered |
| `References: <id1> <id2> ...` | Replies | The whole chain, from the first message |

When Alice replies to Bob's message `<A>`, her reply carries `In-Reply-To: <A>` and `References: <A>`. When Bob replies to that reply `<B>`, his message carries `References: <A> <B>`. Each message therefore names its ancestors.

### How the client groups them (`client/thread.c`)

1. Read the headers of Inbox, Sent and Trash.
2. Collect every ID that each message mentions (its own `Message-ID`, `In-Reply-To` and `References`).
3. Messages that mention the same ID belong together. A *union-find* structure joins them, so A ← B ← C becomes one conversation even if B has been deleted, because C's `References` still names A.
4. Show one row per conversation that has mail in the current folder (Inbox or Sent), with the count `(3)`, `N` if anything is unread, and `R` if replied.
5. Opening it shows the Inbox and Sent messages oldest first, each labelled with its folder. Messages of the conversation that are in Trash are **not** shown; a note says how many there are.

Grouping uses only these IDs, never the subject or the people. Two separate emails called "Lunch?" are two conversations. Forward starts a new conversation, because it goes to new people. The example from the requirements (A writes to B, B replies, A replies again) produces one conversation of three on both sides, and the tests check this.

---

## 6. Deleting, Trash and Restore

### The operations

| On screen | What the client sends | What happens on the server |
|---|---|---|
| `d` Delete a message (`d 2` for message 2) | `UID STORE n +FLAGS ($FromSent)` if it came from Sent or Drafts, then `UID MOVE n Trash` | The file moves from your INBOX/Sent folder to your Trash folder (it gets a new UID there). Nothing else changes. |
| `c` Delete the whole conversation | The same, for every message of the conversation shown (received and sent), one `MOVE` per folder | All of them move to your Trash. You are asked to confirm, with the count. |
| `r` Restore (in Trash) | `UID FETCH n (FLAGS)` to read where it came from, then `UID MOVE n INBOX/Sent/Drafts` | It moves back to the folder it was deleted from. |
| `p` Delete permanently (in Trash) | `UID STORE n +FLAGS (\Deleted)` + `UID EXPUNGE n` | **The `.eml` and `.flags` files are deleted from the disk.** There is no way back. |
| `e` Empty Trash | `UID STORE 1:* +FLAGS (\Deleted)` + `UID EXPUNGE 1:*` | Every file in your Trash is deleted. |

IMAP has no "trash" command. Clients build it from standard pieces: `MOVE` (RFC 6851), keywords (custom flags that travel with the message: `$FromSent` remembers where to restore to), and `\Deleted` + `EXPUNGE`, which is IMAP's real deletion. `UID EXPUNGE` (RFC 4315) removes only the listed messages, so a deletion pending on another device is never carried out by accident.

### The five cases

**Case 1: deleting one message.** Bob has a conversation of two: Alice's message (his Inbox) and his reply (his Sent). He opens it and types `d 1`. Only Alice's message moves to his Trash. His reply stays, and the conversation is still listed, now `(1)`, with the note *"1 more message of this conversation is in Trash"*.

**Case 2: a new reply after a deletion.** Alice replies again. Her new message has `References: <first> <Bob's reply>`. It arrives in Bob's Inbox and joins the same conversation, because it shares IDs with his reply in Sent. The message Bob deleted **does not come back**: it is still in his Trash, and conversations never show Trash messages. If he restores it, it reappears in the conversation in its place by date.

**Case 3: deleting the whole conversation.** This is a separate action (`c`) from `d`, and it asks: *"Delete the whole conversation? All 2 messages (1 received, 1 sent) move to Trash."* As in Gmail, both the received and the sent messages go to Trash, and each can be restored on its own.

**Case 4: different users.** Every user has their own copy of every message (section 4). When Bob deletes, moves or permanently deletes his copy, only files under `maildata/mail/bob/` change. Alice's Sent copy and Carol's Inbox copy are separate files in other folders and are never touched. The tests compare the files on disk before and after.

**Case 5: Trash and permanent deletion.** Deleted messages go to Trash first; Trash shows where each came from (`I`/`S`/`D`), and Restore puts it back there. Permanent deletion and Empty Trash ask for confirmation, then delete the files from the server's disk. This affects only your mailbox.

### What the server keeps

- **Moved to Trash:** the message is still fully on the server, in `mail/<you>/Trash/`.
- **Deleted permanently / Trash emptied:** the server deletes the file at once. The server keeps no hidden copy and no log of the content. (Real providers often keep deleted mail for a recovery period or in backups. This demo does not.)
- **POP3 "don't keep on server":** the message files are deleted from your INBOX when the download session ends with `QUIT`. Your local copy in `localmail/` is then the only one.

---

## 7. Attachments

### From one computer to another

```
alice's client                     server                                bob's client
-------------                      ------                                ------------
read report.pdf from disk
encode it as base64 inside a       SMTP DATA: receives the message       IMAP UID FETCH n (BODY[]):
MIME multipart message       ───►  line by line, writes it        ───►   gets the whole message as one
send it with SMTP DATA             unchanged to bob/INBOX/7.eml          literal {bytes}; mime.c finds the
then IMAP APPEND to Sent           (and logs "1 attachment(s): ...")     parts, decodes base64 back to the
                                                                         original bytes; [s] writes them to
                                                                         downloads/bob/report.pdf
```

Email can only carry lines of text, so files travel inside the message using **MIME** (RFC 2045–2049):

```
Content-Type: multipart/mixed; boundary="----=_Part_abc"

------=_Part_abc
Content-Type: text/plain; charset=UTF-8
Content-Transfer-Encoding: quoted-printable

Hi Bob, the report is attached.
------=_Part_abc
Content-Type: application/pdf; name="report.pdf"
Content-Disposition: attachment; filename="report.pdf"
Content-Transfer-Encoding: base64

JVBERi0xLjQKJcOkw7zDtsOfCjIgMCBvYmoKPDwvTGVuZ3RoIDMgMCBSL0Zp...
------=_Part_abc--
```

- **base64** turns any bytes into 64 safe characters, in lines of 76. The file grows by about a third (a 9.5 MB file becomes about 13 MB on the wire).
- **The boundary** separates the parts. **Content-Type** says what the file is; **Content-Disposition** carries its name.
- There is **no separate upload**: the attachment is part of the message sent over SMTP.

**Why nothing gets corrupted.** Base64 output contains no characters that the protocols treat specially, and every line is short, so the line-based transfer cannot alter it. Dot-stuffing protects lines that start with `.`, and IMAP literals are counted in bytes. The tests send random binary files (empty, 300 KB, 2 MB and 9.5 MB) and compare SHA-256 checksums after saving: they are identical byte for byte.

### Storage

The attachment is stored **inside the message file**, exactly as received. Dovecot, Postfix and Cyrus work the same way. The message stays exactly as sent, IMAP can serve it byte for byte, and the attachment's name, type and size can never fall out of step with the message (they are its MIME headers). Large webmail services instead store files separately with a database index, mainly so that one file sent to thousands of people is stored once. That only pays off at very large scale.

### Using attachments in the client

While writing (step 4, or option 6 on the review screen):

```
  ----- Attachments -----
  Attached files (2 of at most 20, 1.3 MB of 10.0 MB):
    1. report.pdf                        1.2 MB   application/pdf
    2. photo.png                       100.0 KB   image/png
  1. Add a file
  2. Remove a file
  3. Done with attachments
```

- **Add:** type a path such as `/home/you/report.pdf`, `~/notes.txt` or `notes.txt` (relative to the folder where you started the client). Quotes from drag-and-drop are removed.
- **Problems are explained:** no such file, a folder instead of a file, no permission to read, a device rather than an ordinary file, a program file (`.exe .bat .js .ps1 ...`, blocked as in Outlook), more than 20 files, or more than 10 MB in total.
- **Reading:** the message shows `Attachment: 1. report.pdf (1.2 MB, application/pdf)`. Press `s` to save one or `a` for all (into `downloads/<you>/`; existing files are never overwritten, giving `report(1).pdf`). Press `o` to open one: text files are shown on screen, other types are saved and their type is reported.
- **Safety on saving:** the sender's file name is never trusted. `/`, `\` and control characters are replaced, a leading `.` is changed, so a file can never be written outside your downloads folder.
- **Forward** keeps the attachments. **Reply** does not, as in Outlook.

---

## 8. Writing, drafts and editing

### New email

The compose screen walks through four steps, then shows a review screen:

```
Step 1 of 4 - Recipients
  To  (required)               : bob@inlook.test
  Cc  (optional, Enter = none) :
  Bcc (optional, Enter = none) :
Step 2 of 4 - Subject
Step 3 of 4 - Message text          (finish with a line containing only ".")
Step 4 of 4 - Attachments           (Attach files? y/n)

 From    : Alice Smith <alice@inlook.test>
 To      : bob@inlook.test
 ...
 1. Send            2. Save as draft and close     3. Change recipients   4. Change subject
 5. Change message text   6. Add or remove attachments   7. Show the whole text   8. Discard
```

- Each address is checked as you type it: `bob` gets *"not a valid email address"*, and `bob@gmail.com` gets *"outside @inlook.test"*.
- **To / Cc / Bcc:** Cc is visible to everyone. Bcc recipients receive the message (SMTP `RCPT TO`), but their addresses are removed from the copy that is transmitted. Your copy in Sent keeps the Bcc line so you can see whom you included.
- **If sending fails** (for example *"There is no mailbox called nobody@inlook.test"*), you stay on the review screen and nothing is lost. Fix the recipients with option 3 and send again.

### Reply, Reply all, Forward

| | Goes to | Subject | Threading headers | Attachments |
|---|---|---|---|---|
| **Reply** | The sender (or its `Reply-To`) | `Re: …` | Yes | No |
| **Reply all** | The sender and every To address; the original Cc stays in Cc; you and duplicates are removed | `Re: …` | Yes | No |
| **Forward** | Whoever you type | `Fw: …` | No (a new conversation) | Yes, copied |

Your text goes above the quoted original (`-----Original Message-----`). `Re:` is never doubled. After sending a reply, the original is marked `\Answered` on the server, so every device shows `R`.

### Drafts and auto-save

1. While you write, the message is stored in `Drafts` on the server (`APPEND Drafts (\Seen \Draft)`). The server replies `OK [APPENDUID 17 4]`, which gives the client the draft's UID.
2. **Every 30 seconds**, if something changed, the client saves again: it appends the new version first and only then removes the old one, so at least one copy always exists.
3. **Ctrl-C**, or the input ending, closes the compose screen **and keeps the draft**, as closing a compose window does in Outlook.
4. **If the server cannot be reached**, the draft is written to `localmail/<you>/unsent-*.eml` instead. It appears under *Saved on this computer* marked `U`; open it and press `e` to send it when the server is back.
5. After sending, the draft is removed from Drafts. The `Message-ID` chosen when the draft was started is kept, so the sent message is the same message.

### Editing a draft

Open it in Drafts and press `e`. The review screen opens at once and lists everything that can be changed:

- **3** recipients: Enter keeps the value shown in `[brackets]`, `-` clears it;
- **4** subject: same rule;
- **5** text: shows the current text, then 1 add at the beginning, 2 add at the end, 3 replace all (asks first), 4 keep;
- **6** attachments: the attachment screen above;
- **1** send, or **2** save the changes and close;
- **8 Cancel editing**: after a confirmation, the draft is put back **exactly as it was**. If auto-save had already replaced it on the server, the client stores the original again and removes the edited copy. The tests check this case.

---

## 9. Synchronisation across devices

In Outlook or Gmail, **neither app owns the mail; the server does.** Every app is a window onto the server's copy:

1. **There is one copy of the truth.** Messages, folders and each message's state (read, replied, deleted, draft) are stored on the server.
2. **Every change is a server command.** Reading a message on your phone sends "set \Seen on message 42".
3. **Other devices learn about changes** either by asking again (polling) or by being told (push: IMAP IDLE; Exchange uses its own push protocols).
4. **They fetch only what changed**, using UIDs, UIDVALIDITY and, on big servers, CONDSTORE/QRESYNC change counters.

**This project:** the client keeps no copy of the server folders. Every screen reads the current state with IMAP, and every action is an IMAP or SMTP command that changes the server copy at once. The main menu asks for counters each time it appears (`STATUS`), and if the Inbox's `UIDNEXT` has grown it says *">>> New mail has arrived"*. Pressing Enter at the menu is the "Send/Receive" button. Push (IDLE) and incremental sync (CONDSTORE) are not implemented. They would make updates instant and cheaper but would not change the result.

**Try it:** sign in as alice in two terminals. Read or delete a message in one, then press Enter in the other: the counts and lists match.

POP3 is different on purpose: *Download Inbox to this computer* makes a private copy, and changes to it stay on that computer.

---

## 10. When things go wrong

### Timeouts: nothing waits forever

| Where | Limit | What happens |
|---|---|---|
| Client connecting | 10 s | *"The mail server is not available (no answer within 10 seconds - wrong address, machine off, or a firewall)"* |
| Client waiting for a reply | 30 s (IMAP), 60 s (SMTP/POP3, since large messages take time) | *"The connection to the mail server was lost (no response - timed out)"*. The socket is closed at once. |
| Server waiting for a client's next command | 300 s (`--idle-timeout`) | IMAP `* BYE Autologout`, SMTP `421 Idle timeout`, POP3 `-ERR Idle timeout`, then the connection is closed |
| Server sending or receiving within a command | 60 s | The connection is dropped and the child process ends |

These use `SO_RCVTIMEO` / `SO_SNDTIMEO` (a time limit on each `recv`/`send`) and `select()` with a timeout.

### The server is stopped, crashes or becomes unreachable

The client tells these apart by what the operating system reports:

- **Connection refused:** the machine answered, but nothing listens on the port, so the server is not running. *"...connection refused - the mail server is not running on that machine."*
- **No answer:** wrong address, machine off, or a firewall dropping packets. Reported after 10 s.
- **Connection closed in the middle of an action:** the server crashed or was killed. *"...the server closed it - it may have stopped or crashed."* If the server said why (IMAP `* BYE ...`), that text is shown.

In every case the client **stays signed in and keeps running.** The menu shows `(!) The mail server is not available ... Press Enter to try again`. Because the client opens a new connection for each action, pressing Enter once the server is back simply works: there is no explicit reconnect step and no stale socket. A message you were sending is never lost: it stays on the review screen, and if you save it while the server is unreachable it is kept on this computer.

### Bad or broken requests reaching the server

- Commands in the wrong order, unknown commands and missing arguments get the protocol's error reply (`503`, `500`, `BAD`, `-ERR`). The connection stays open.
- A line longer than 1 MB (no real command comes close) is treated as malformed: the server says so and closes that connection.
- A client that disconnects in the middle of sending a message: the partial message is discarded and never delivered (logged as *"was not completed; nothing delivered"*).
- A client that disconnects during a POP3 session: `DELE` marks are dropped (logged).
- None of these affect other clients, because each connection is its own process. The tests check that the server keeps serving afterwards.

---

## 11. Shutting down

### The server

From another terminal:

```sh
./bin/mailserver stop
```

**How it works.** When the server starts it writes its process ID to `maildata/mailserver.pid`. `mailserver stop` reads that number and sends the process the signal **SIGTERM**, the standard Unix "please stop" request (`kill`, `systemctl stop` and Docker use the same). Signals are how one program notifies another on the same machine. Pressing **Ctrl-C** in the server's terminal sends **SIGINT**, which is handled the same way.

The signal handler only sets a flag. The main loop notices it within a second and then:

```
Shutdown initiated (stop request received).
Listening sockets closed: no new connections are accepted.
Asking 3 connected client session(s) to finish their current command and disconnect...
All client sessions closed.
Shutdown completed. Goodbye.
```

1. It **closes the listening sockets**, so new connections are refused immediately.
2. It **forwards the request to each child process.** A child never stops in the middle of a command: it notices the flag only while waiting for the next one. It then says goodbye in its protocol (IMAP `* BYE Server is shutting down`, SMTP `421 Service shutting down`, POP3 `-ERR Server is shutting down; no messages were deleted`) and closes its socket.
3. It **waits up to 10 seconds** for the children, then ends any that are stuck.
4. It **removes the PID file** and exits. `mailserver stop` waits for this and reports *"The mail server has shut down."*

Messages are never half-written: storage writes are atomic, and a message that was still being received is discarded rather than stored. Starting a second server on the same data folder is refused while one is running.

### The client

- **Menu:** `0. Sign out`, then `0. Exit`.
- **Ctrl-C at a menu:** *"Ctrl-C pressed. Signing out and closing the program."* The program winds down normally, letting any network action in progress finish, and exits with status 0.
- **Ctrl-C while writing:** only the compose screen closes. The draft is saved and you return to the menu.
- **End of input (Ctrl-D)** behaves like Ctrl-C.

The client never holds a connection between actions, so after any exit there is nothing left half-open on the server.

---

## 12. The server log

The server prints one line per meaningful event, with date and time:

```
2026-12-02 22:04:20  Server started successfully.
2026-12-02 22:04:20  Listening on 0.0.0.0 (all network interfaces): SMTP port 2525, POP3 port 1110, IMAP port 1143
2026-12-02 22:05:02  [SMTP 10.0.0.20:51234] Client connected
2026-12-02 22:05:02  [SMTP 10.0.0.20:51234] User bob@inlook.test authenticated
2026-12-02 22:05:02  [SMTP 10.0.0.20:51234] Message received from bob@inlook.test for 2 recipient(s): 312.4 KB, 1 attachment(s): photo.png
2026-12-02 22:05:02  [SMTP 10.0.0.20:51234]   Delivered to alice@inlook.test (stored in their INBOX as message UID 7)
2026-12-02 22:05:02  [SMTP 10.0.0.20:51234] Client disconnected
2026-12-02 22:05:03  [IMAP 10.0.0.20:51240] Stored a message in bob's Sent folder (UID 3, 312.6 KB, 1 attachment(s): photo.png)
2026-12-02 22:06:11  [IMAP 10.0.0.21:40022] Authentication failed for 'alice@inlook.test'
2026-12-02 22:07:40  [IMAP 10.0.0.21:40030] alice moved 1 message(s) from INBOX to Trash
2026-12-02 22:07:40  [IMAP 10.0.0.21:40030] Client disconnected (commands used: LOGIN SELECT UID STORE UID MOVE LOGOUT)
2026-12-02 22:09:13  [POP3 10.0.0.21:40100] Connection interrupted: the client closed it without saying goodbye - 2 message(s) marked with DELE were kept (no QUIT, RFC 1939)
2026-12-02 22:10:00  ERROR [SMTP 10.0.0.22:33002] Message from carol@inlook.test was not completed (the other side closed the connection); nothing delivered
```

`[SMTP 10.0.0.20:51234]` is the protocol and the client's address and port; each connection has its own port number, so you can follow one session through the log. Problems start with `ERROR`. Start the server with `--trace` to also see every protocol line, with passwords masked. The client shows its side of the conversation with `--trace`.

---

## 13. Input validation

Every question goes through one function in `client/ui.c`, and the rules for addresses, names, passwords and numbers live in `common/validate.c`, which **the server applies again**, so a modified client cannot bypass them.

| Input | Accepted | Refused, with an explanation |
|---|---|---|
| Menu choice | A whole number in range (`3`, ` 3 `) | `abc`, `2.5`, `1.0`, `-1`, `9`, `3a`, empty (unless Enter has a meaning, which is then shown, e.g. *Enter = back*) |
| Yes/no | `y`, `yes`, `n`, `no` (any case), Enter for the default shown | Anything else |
| Action letters | The letters in `[brackets]`, optionally with a number (`r 2`) | Other letters, numbers out of range |
| Email address | `name@inlook.test` (any case) | Missing `@domain`, `a..b@`, a leading `-`, other domains |
| Name | Letters (any language), digits, spaces, `. ' -`, up to 60 characters | `< > " \ : , ;`, no letter at all |
| Password | 6–64 printable characters, at least one letter and one digit | Too short or long, a space at either end, control characters |
| Subject | Up to 200 characters | Longer |
| Any line | — | Longer than the field allows (refused, never silently cut), control characters such as arrow-key codes |

A wrong answer never ends the program or picks a choice for you. It is explained and the question is asked again. (The previous version treated `abc` at the start menu as `0 = Exit`, and `2.5` as `2`.)
