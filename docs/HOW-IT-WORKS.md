# How Inlook Mail works

This document explains each feature of the client: what real mail systems such as Microsoft Outlook do, which protocols are involved, and how this project implements it. Run the client with `--trace` to watch every protocol line (`C:` = client, `S:` = server) while you try a feature.

- [1. The three protocols](#1-the-three-protocols)
- [2. Storage: where mail lives](#2-storage-where-mail-lives)
- [3. Deleting, Trash and Restore](#3-deleting-trash-and-restore)
- [4. A simple screen over the protocols](#4-a-simple-screen-over-the-protocols)
- [5. Reply, Reply all and Forward](#5-reply-reply-all-and-forward)
- [6. Synchronisation across devices](#6-synchronisation-across-devices)
- [7. Attachments](#7-attachments)
- [8. Conversations (threading)](#8-conversations-threading)
- [9. Drafts and auto-save](#9-drafts-and-auto-save)
- [10. What changed in the code](#10-what-changed-in-the-code)

---

## 1. The three protocols

Email uses separate protocols for sending and for reading.

| Protocol | Port here | Job | Used for |
|---|---|---|---|
| **SMTP** (RFC 5321) | 2525 | Hands a message to a server for delivery. It only sends; it cannot read a mailbox. | New email, Reply, Reply all, Forward |
| **IMAP** (RFC 3501) | 1143 | Works on the mailbox while it stays on the server: folders, flags (read, replied, deleted), moving and deleting. | Inbox, Sent, Drafts, Trash, unread counts |
| **POP3** (RFC 1939) | 1110 | Downloads the Inbox to one computer, optionally removing it from the server. | Download Inbox to this computer |

**Why sending and reading are separate.** In real email, sending usually involves two servers. Your SMTP server passes the message to the recipient's SMTP server, which stores it in their mailbox. The recipient then reads it with IMAP or POP3. In this demo one server plays both roles, because everyone is on `@inlook.test`.

**IMAP or POP3?** IMAP keeps one copy on the server, which every device works on, so devices stay in sync. POP3 is the older "download and take home" model, so each computer gets its own copy and nothing syncs back. Outlook supports both; most accounts today use IMAP, or Exchange/Microsoft 365 protocols that work the same way.

**Message format.** Every message, whichever protocol carries it, is plain text in **RFC 5322** format (headers, a blank line, then the body). Attachments use **MIME**. Example:

```
From: bob@inlook.test
To: alice@inlook.test
Subject: Q2 report
Date: Mon, 30 Nov 2026 15:40:27 +0000
Message-ID: <6549a2615da7745f.1796053227@inlook.test>
MIME-Version: 1.0
Content-Type: multipart/mixed; boundary="----=_Part_6549a2615da7745f"

...text part... attachment part (base64)...
```

Choose **View source** on any message to see exactly what was stored.

---

## 2. Storage: where mail lives

This project has no database. The server stores mail the way real servers such as Dovecot do: one file per message, one folder per mailbox folder.

```
maildata/users.txt                          accounts
maildata/mail/<user>/<Folder>/<uid>.eml     the message, exactly as received (RFC 5322 + MIME)
maildata/mail/<user>/<Folder>/<uid>.flags   \Seen \Answered \Draft \Deleted $FromSent $FromDrafts
maildata/mail/<user>/<Folder>/.uidnext      next UID to hand out (allocated under a file lock)
maildata/mail/<user>/<Folder>/.uidvalidity  identifies this folder's UID numbering
```

The folders are `INBOX`, `Sent`, `Drafts` and `Trash`. A folder is created the first time it is used, so accounts made by older versions gain `Drafts` and `Trash` automatically, with no migration step.

Every message in a folder has a **UID**: a number that never changes and is never reused in that folder. Clients refer to messages by UID, which is why two devices can act on the same message safely.

Writes are atomic: the server writes a temporary file and renames it into place. A crash therefore never leaves a half-written message.

---

## 3. Deleting, Trash and Restore

**How Outlook does it.** Delete moves a message to *Deleted Items*. You can move it back from there. Deleting it from *Deleted Items*, or emptying the folder, removes it for good.

**The protocol.** IMAP has no "trash" command. Clients combine standard operations:

| Action | IMAP commands |
|---|---|
| Delete (to Trash) | `UID STORE n +FLAGS ($FromSent)` (only when it came from Sent or Drafts), then `UID MOVE n Trash` |
| Restore | `UID FETCH n (FLAGS)` to see where it came from, then `UID MOVE n Inbox / Sent / Drafts` |
| Delete permanently | `UID STORE n +FLAGS (\Deleted)` then `UID EXPUNGE n` |
| Empty Trash | `UID STORE 1:* +FLAGS (\Deleted)` then `UID EXPUNGE 1:*` |

- **`MOVE`** (RFC 6851) moves a message in one step. The server copies it into the target folder and removes it from the source.
- **`$FromSent` / `$FromDrafts`** are IMAP *keywords*: custom flags that travel with the message. They record which folder the message was deleted from, so Restore puts it back there. Inbox is the default, so it needs no keyword. Because the keyword is stored on the server, Restore works from any device.
- **`\Deleted` + `EXPUNGE`** is IMAP's real delete. `UID EXPUNGE` (RFC 4315) removes only the listed messages, so another device's pending deletes are never removed by accident.

**Permanent means permanent.** The server deletes the `.eml` and `.flags` files. Nothing in the application can bring the message back.

**Deleting a conversation.** As in Outlook, this removes the conversation's messages from the folder you are viewing. Your own replies in Sent stay unless you delete them there.

**On screen:**
- Open a message and press `d`.
- Trash shows where each message came from (`I`/`S`/`D`). Open one, then press `r` to restore or `p` to delete it permanently.
- Press `e` at the Trash list to empty it. Both permanent actions ask for confirmation.

---

## 4. A simple screen over the protocols

The menus use the words an email user expects:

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
```

Nothing technical is removed, only hidden. Each menu item still runs the same protocol exchange:

| On screen | Underneath |
|---|---|
| New email, Reply, Forward | SMTP `EHLO`, `AUTH PLAIN`, `MAIL FROM`, `RCPT TO` (To, Cc and Bcc), `DATA`; then IMAP `APPEND Sent` |
| Inbox, Sent | IMAP `SELECT`, `UID FETCH 1:* (UID FLAGS RFC822.SIZE BODY.PEEK[HEADER])` |
| Opening a message | IMAP `UID FETCH n BODY[]`, which also sets `\Seen` |
| Mark unread | IMAP `UID STORE n -FLAGS (\Seen)` |
| The counts next to the folders | IMAP `STATUS INBOX (MESSAGES UNSEEN UIDNEXT)`, `STATUS Drafts`, `STATUS Trash` |
| Download Inbox to this computer | POP3 `USER`, `PASS`, `UIDL`, `RETR`, and `DELE` if you don't keep a copy |
| Saved on this computer | Files in `localmail/<user>/`. Reading them needs no server. |

Server error replies are turned into sentences. For example, `550 5.1.1 <nobody@inlook.test>: Recipient address rejected: User unknown` becomes *"There is no mailbox called nobody@inlook.test."* The original reply is still visible with `--trace`.

To show how it works, start the client with `--trace` and repeat any action.

---

## 5. Reply, Reply all and Forward

| | Goes to | Subject | Threading headers | Attachments |
|---|---|---|---|---|
| **Reply** | The sender (or the `Reply-To` address if the message has one) | `Re: …` | Yes | No |
| **Reply all** | The sender and every To address, with the original Cc kept in Cc. Your own address and duplicates are removed. | `Re: …` | Yes | No |
| **Forward** | Whoever you type | `Fw: …` | No (it starts a new conversation) | Yes, copied |

Details that match Outlook:
- **Replying to a message you sent** (opened from Sent or inside a conversation) goes back to that message's recipients, not to you.
- **`Re:` is never doubled.** Existing `Re:`/`Fw:` prefixes are removed first.
- **The original is quoted below your text**, under a `-----Original Message-----` header block.
- **The original is marked `\Answered`** on the server after the reply is sent. The Inbox list shows `R` on every device.
- **Bcc is never visible to recipients.** Bcc addresses receive an SMTP `RCPT TO` but are not in the transmitted headers. Your copy in Sent keeps the Bcc line so you can see who you included, as Outlook does.

**The headers that make a reply part of its conversation.** If the original has `Message-ID: <A>` and `References: <X>`, the reply carries:
```
In-Reply-To: <A>
References: <X> <A>
```
`References` therefore lists the whole chain. If it grows very long, the first ID (the start of the conversation) and the most recent ones are kept.

**On screen:** open a message and press `r`, `a` or `f`. Inside a conversation, add a number to reply to an earlier message, for example `a 2`.

---

## 6. Synchronisation across devices

### How Outlook keeps devices in sync

When you use the same account in Outlook on the web and in Outlook desktop, **neither app owns the mail. The server does.** Each app is a window onto the server's copy:

1. **There is one copy of the truth.** Messages, folders and the state of each message (read, replied, flagged, deleted, draft) are stored on the server.
2. **Every change is a server command.** Reading a message on your phone sends "set \Seen on message 42" to the server. Moving it to Deleted Items sends "move 42 to Trash".
3. **The other devices learn about changes in one of two ways:**
   - **Polling:** they ask the server again, for example on refresh or every few minutes.
   - **Push:** they keep a connection open and the server notifies them. IMAP **IDLE** (RFC 2177) does this. Exchange/Microsoft 365 uses its own push protocols (Exchange ActiveSync, MAPI over HTTP, Microsoft Graph), but the principle is the same.
4. **They fetch only what changed.**
   - **UIDs** identify messages permanently, so a client asks "anything after UID 57?" instead of downloading everything again.
   - **UIDVALIDITY** tells the client that its stored UIDs are still valid.
   - **CONDSTORE/QRESYNC** (RFC 7162) add a change counter, so a client can ask "what changed since counter 1234?". Exchange uses an equivalent "sync state".
5. **Offline caching.** Outlook desktop keeps a local cache (an `.ost` file). You can read mail without a connection, and changes made offline are replayed to the server when you reconnect.

How each kind of state stays in sync:

| What you see | Where it lives on the server | How another device sees it |
|---|---|---|
| Read / unread | `\Seen` flag | Flag fetched with the message list |
| Replied | `\Answered` flag | Same |
| Sent mail | Message in `Sent` (added by the client with `APPEND` after sending) | It is a normal folder |
| Drafts | Message in `Drafts` with `\Draft` | It is a normal folder, so a half-written email continues on another device |
| Deleted | Message in `Trash`, or removed with `EXPUNGE` | Folder listing / `EXPUNGE` notices |
| Folders and counts | Server folders | `LIST`, `STATUS` |

### What this project does

The client is **stateless**. It keeps no copy of the server folders, so every screen reads the current state from the server:

- **Every folder view** reads the list and flags from the server (`SELECT` + `UID FETCH`).
- **Every action** (read, unread, delete, restore, save draft, send) is an IMAP or SMTP command that changes the server copy immediately.
- **The main menu** asks the server for counters each time it is shown (`STATUS`). If the Inbox's `UIDNEXT` has grown since the last time, the menu says *">>> New mail has arrived in your Inbox."* Press Enter at the menu to check again; this is the "Send/Receive" button.
- **Several clients can work on one account.** The server runs each connection in its own process and uses file locks and atomic renames, and every client refers to messages by stable UIDs.

**Try it:** sign in as alice in two terminals, which act as two devices.
1. On device 2, open an unread message, then press Enter on device 1. The unread count drops.
2. Delete the message on device 2. It is gone from device 1's Inbox and appears in device 1's Trash.
3. Start a draft on device 2 and close it. It is in device 1's Drafts and can be finished there.

**Not implemented (yet):** push (IDLE) and incremental sync (CONDSTORE). They make syncing faster and use less data for large mailboxes, but do not change the result, which is that every device shows what the server holds. Both would be server additions, and the UID-based design supports them.

**POP3 is different on purpose.** "Download Inbox to this computer" makes a private copy in `localmail/<user>/`. Changes to that copy, such as deleting it, stay on that computer. This is the "local copy" model, shown for contrast with IMAP.

---

## 7. Attachments

### How attachments travel

Email can only carry text, so files are encoded inside the message with **MIME** (RFC 2045–2049):

```
Content-Type: multipart/mixed; boundary="----=_Part_abc"

------=_Part_abc
Content-Type: text/plain; charset=UTF-8
Content-Transfer-Encoding: quoted-printable

Hi Alice, please see the notes.
------=_Part_abc
Content-Type: image/png; name="chart.png"
Content-Disposition: attachment; filename="chart.png"
Content-Transfer-Encoding: base64

iVBORw0KGgoAAAANSUhEUgAAACgAAAAUCAIAAACm...
------=_Part_abc--
```

- **base64** turns any bytes into plain text, which makes the file about 33% larger.
- **Content-Type** says what the file is (`image/png`, `application/pdf` …) so the receiver knows how to open it.
- **Content-Disposition: attachment; filename=** carries the file name. Non-English names are encoded with RFC 2047.
- The text body uses quoted-printable, so any language survives the trip.

**"Uploading" an attachment** means including it in the message sent over SMTP. There is no separate upload step. The SMTP server advertises its size limit (`250-SIZE 26214400`), and the client declares the message size in `MAIL FROM … SIZE=` so an oversized message is refused before any data is sent.

### Database, file storage, or inside the message?

| Option | Used by | Pros | Cons |
|---|---|---|---|
| **Inside the message file** (MIME, as received) | Dovecot, Postfix, Cyrus, **this project** | The message stays exactly as sent (signatures and forwarding keep working); IMAP can serve it byte-for-byte; no extra system | A large file is stored inside the message |
| **Database BLOB** | Some web apps | Everything in one place | Databases handle large binary data poorly; backups grow; poor fit for IMAP |
| **Separate object/file storage plus a database row** | Large webmail services (Gmail, Exchange Online internally) | Scales to huge volumes; files stored once even if sent to many people | Needs a database, a file store and reference tracking; more systems to keep consistent |

**Recommendation:** for an IMAP/SMTP mail system, store the **message as received**, attachments included, and keep metadata in a small index. A database plus object store only pays off at very large scale, for example to store one copy of a file sent to thousands of people. This project uses the first option.

**Metadata and associations.** The attachment's name, type and size are its MIME headers, so they are always stored with the message and cannot fall out of sync. The list view detects attachments (`@`) from `Content-Type: multipart/mixed` in the headers, without downloading the files. The association between message and attachment is simply that the attachment is inside the message.

### On screen

- **Attaching.** After writing the text, type file paths one per line, with an empty line when done. You can attach several files. When editing a draft you can also remove attachments.
- **Saving.** Open the message and press `s`, then choose a number or `a` for all. Files go to `downloads/<user>/`.
- **Opening.** Press `o`. Text files are shown on screen; other files are saved and the type is reported so you know which program opens them.

### Validation and security

| Rule | Where |
|---|---|
| The path must be a readable regular file (no folders or devices) | Client, when attaching |
| At most 20 files and 10 MB in total per message | Client; the server also enforces 25 MB per message (SMTP `SIZE`) and 30 MB per IMAP `APPEND` |
| Program files (`.exe .bat .cmd .scr .msi .vbs .js .ps1 .jar …`) cannot be attached or saved. Outlook blocks the same kinds of file. | Client |
| The sender's file name is never trusted: `/`, `\` and control characters are replaced, and hidden (`.name`) files are renamed. A file cannot be written outside `downloads/<user>/`. | Client, when saving |
| An existing file is never overwritten (`photo.png`, then `photo(1).png`) | Client, when saving |
| Content types are checked against a safe character set before being written into headers | Client (`mime.c`) |
| Only signed-in users can send (SMTP `AUTH`), and only as themselves (`553 Sender not owned by user`) | Server |

---

## 8. Conversations (threading)

**How Outlook groups messages.** Outlook's conversation view puts a message and all replies to it together, including your own replies from Sent, ordered by time. It does **not** group two separate emails just because they have the same subject or go to the same person.

**The headers that link messages:**

| Header | Set by | Meaning |
|---|---|---|
| `Message-ID: <unique@host>` | Every message | This message's permanent ID |
| `In-Reply-To: <id>` | Replies | The message being answered |
| `References: <id1> <id2> …` | Replies | The whole chain from the first message |

**How this client builds conversations** (`client/thread.c`):
1. Fetch the headers of Inbox and Sent.
2. Collect every ID each message mentions (its own `Message-ID`, `In-Reply-To` and `References`).
3. Messages that mention the same ID belong together. A *union-find* structure joins them, so A ← B ← C becomes one conversation even if B was deleted, because C's `References` still names A.
4. Show one row per conversation, with the number of messages, `N` if any are unread and `R` if replied. The newest conversation is first.
5. Opening a row shows every message, oldest first, labelled with its folder (Inbox or Sent). A message you sent to yourself is in both folders but is shown only once.

**Unrelated mail stays separate.** Grouping uses only these IDs, never the subject, sender or recipient. Two new emails called "Q2 report" to the same person are two conversations, and the tests check this. Forward starts a new conversation, because it goes to new people.

**On screen:** the list shows `(3) Re: Q2 report`. Open it to read the whole exchange. Actions apply to the latest message, or add a number (`r 1`) to pick another.

---

## 9. Drafts and auto-save

**How Outlook does it.** Unsent mail is saved to the **Drafts** folder on the server, by default every few minutes and whenever you close the compose window. Because Drafts is a normal server folder, a draft started on one device can be finished on another.

**How this client does it:**

1. **While you write, the draft is stored in `Drafts` on the server.** Saving is an IMAP `APPEND Drafts (\Seen \Draft)`. The server replies `OK [APPENDUID 17 4]`, which tells the client the draft's UID.
2. **Saving replaces the previous copy safely.** The new copy is appended first, and only then is the old copy removed (`UID STORE old \Deleted` + `UID EXPUNGE old`). If anything fails, at least one copy exists.
3. **Auto-save every 30 seconds** (change it with `--autosave N`). While the client waits for you to type, it checks whether the message changed; if so, it saves and prints *"(Draft saved automatically at 10:42:31)"*.
4. **Closing never loses work.** Pressing **Ctrl-C** while composing closes the compose screen, saves the draft and returns to the menu. Choosing `[d] Save as draft and close`, or input ending, does the same.
5. **Drafts keep everything:** To, Cc, **Bcc**, Subject, the text, the attachments and the threading headers. A reply saved as a draft still joins the right conversation when it is finally sent.
6. **Reopening a draft:** open it in Drafts and press `e`. Press Enter to keep each field or type a new value (`-` clears it). For the text, choose keep, add at the top, add at the end, or rewrite. Then remove or add attachments.
7. **After sending, the draft is removed from Drafts** (`UID EXPUNGE`) in the same IMAP session that stores the copy in Sent. The `Message-ID` chosen when the draft was started is kept, so the sent message is the same message.
8. **If sending fails** (for example, an unknown recipient), the message is kept in Drafts to fix and resend.
9. **Discard** (`x`) removes the draft from the server.

---

## 10. What changed in the code

| File | Change |
|---|---|
| `server/store.c`, `server/server.h` | `Drafts` and `Trash` folders; flags `\Answered`, `\Draft` and keywords `$FromSent`/`$FromDrafts`; `store_copy()` |
| `server/imap.c` | New commands: `COPY`/`MOVE` (with `COPYUID`), `UID EXPUNGE`, `STATUS`. Capabilities `UIDPLUS MOVE SPECIAL-USE`. `LIST` marks `\Drafts` `\Trash`. |
| `client/thread.c` (new) | Conversation grouping by `Message-ID` / `In-Reply-To` / `References` |
| `client/mailbox.c` | Trash, restore, permanent delete, unread counts, draft save/discard, send with draft removal and `\Answered` |
| `client/mime.c` | Writes `In-Reply-To`, `References` and `Bcc` (drafts and Sent copy only); stable Message-ID; parses dates |
| `client/proto.c` | Keeps the server's last `OK [...]` reply, so the client can read the draft's new UID (`APPENDUID`) |
| `client/main.c` | Plain-language menus; conversation view; Reply / Reply all / Forward; Drafts with auto-save and Ctrl-C; Trash; attachment open/save rules; `--trace`, `--autosave` |

The server's SMTP and POP3 code is unchanged. Existing mailboxes keep working: old messages simply have no threading headers, so each one is its own conversation.
