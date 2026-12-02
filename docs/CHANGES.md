# Review, fixes and improvements

This file records what was wrong with the previous version, what changed, and how it was tested. For how everything works, see [HOW-IT-WORKS.md](HOW-IT-WORKS.md).

## 1. Problems found in the previous version

The whole project was read and built, and the original binaries were probed before anything was changed. Items marked *(reproduced)* were confirmed by running the original program.

**Input**
- Menus used `atoi()`. Typing `abc` at the start menu became `0` and **closed the program** *(reproduced)*. `2.5` was accepted as `2` and `1abc` as `1` *(reproduced)*. A `y/n` question treated any answer other than `y` as "no".
- Over-long input was silently cut off and accepted. Control characters (for example arrow keys) went into fields unchecked.
- The POP3 server also used `atoi()` (`RETR 1abc` meant `RETR 1`).

**Accounts**
- Sign-up asked only for a username; the address was generated silently. There was no name and no early check that the address was free.
- **Passwords were stored in plain text** in `users.txt`. The only password rule was "not empty" (the client also forbade quotes).
- Sign-in used the username, not the address.

**Server output**
- Every protocol line was printed raw, so meaningful events were buried.
- Times had no date, and only the client's IP was shown (not its port), so concurrent sessions could not be told apart.
- Successful and failed sign-ins, attachments received, and how a connection ended were not logged, and errors were not marked.

**Shutdown and failures**
- The server could only be stopped with Ctrl-C, which killed every process at once, possibly in the middle of a command. There was no stop command and no PID file. Ended child processes were not tracked (`SIGCHLD` ignored).
- Ctrl-C in the client outside the compose screen killed it abruptly.
- **Sending while the server was down lost the message:** the client printed "kept in Drafts", but saving to Drafts needs the same unreachable server.
- Connection errors gave no reason (refused / no answer / reset).
- Found during testing: after an IMAP timeout, the client tried to log out politely on the dead connection and waited **another 30 s**.
- The idle timeout was a fixed 300 s socket option, and a single line of up to 4 MB was accepted.

**Writing and drafts**
- Editing a draft asked for every field again in sequence. Auto-save replaced the original, so there was **no way to cancel an edit**.
- After a send failed, the compose screen closed instead of letting you fix the problem.
- Attaching files meant typing paths until an empty line. Paths with quotes (drag-and-drop) or `~` failed, and every problem got the same message ("no readable file"). Attachments worked and arrived byte-exact *(verified)*; the workflow was what was hard to use.

**Threading and deletion**
- Pressing `d` in a conversation deleted all of its Inbox messages by default but left your replies in Sent, so the conversation was half deleted. Deleting one message needed `d <number>`, which was easy to miss.
- Messages of a conversation that were in Trash were invisible, with no hint that they existed.

**Code**
- Validation, logging and output helpers were mixed into large files (`client/main.c` was 1,250 lines).
- Email-address validation existed only in the client. Verb parsing was duplicated in the SMTP and POP3 servers.
- `docs/HOW-IT-WORKS.md` said "the tests check this", but the project had no tests.

## 2. What changed

| Area | Change |
|---|---|
| Input | One input layer (`client/ui.c`): strict whole numbers in range, y/n, action letters with optional numbers, length and control-character checks. Every wrong answer is explained and asked again. Ctrl-C and end of input are handled everywhere. |
| Shared rules | `common/validate.c`: address, account name, display name, password and integer rules, **used by both the client and the server**. |
| Sign-up | Name, then a chosen address checked for availability at once (new `XCHECK`), then a password typed twice. The server re-checks every rule. |
| Sign-in | With the full address. The display name comes from the server (new `XWHOAMI`) and appears in `From:` (`"Alice Smith" <alice@…>`, RFC 2047-encoded for non-English names). |
| Passwords | Salted, 20,000-round SHA-256 (`server/accounts.c`, `common/sha256.c`), constant-time comparison, a 1 s pause after a failure. Old plain-text accounts still work and are upgraded on first sign-in. |
| Server log | `common/log.c`: date and time, `[PROTO ip:port]`, and events for start, addresses to use, connect, sign-in OK/failed, message received (size and attachments), delivered, stored, moved, deleted permanently, POP3 downloads and deletions, how each connection ended, shutdown steps, and `ERROR` lines. Protocol lines only with `--trace`. |
| Server shutdown | `mailserver stop` (PID file + SIGTERM), and Ctrl-C does the same: stop accepting, let each session finish its command and say goodbye (`421` / `* BYE` / `-ERR`), wait up to 10 s, clean up. A second server on the same data is refused. |
| Server robustness | Child processes tracked; at most 100 connections; an idle timeout with a polite goodbye (`--idle-timeout`); lines over 1 MB refused; a clear message if a port is in use. |
| Client failures | Connection errors say why. A broken connection is closed at once. The menu stays usable while the server is down, and the next action reconnects. A message that cannot be sent stays on the review screen; if it cannot be saved on the server it is kept on this computer (`U`) and can be sent later. |
| Client exit | Ctrl-C at a menu signs out and exits cleanly (status 0). Ctrl-C while writing keeps the draft. |
| Compose | Four numbered steps, then a review screen with 8 numbered options. Addresses are checked as they are typed. A failed send stays on screen. **Cancel editing** restores the original draft, even after auto-save. |
| Attachments | An attachment screen (add / remove / done) with a list showing count, size and type, a separate explanation for each problem, support for quoted paths and `~`, and the type shown when reading. |
| Conversations | `d` deletes **one** message (asks which). `c` deletes the **whole** conversation (received and sent, after confirmation). Trash is read so the conversation says how many of its messages are in Trash, and a deleted middle message still links the rest. |
| Structure | `client/main.c` split into `main.c`, `compose.c` and `ui.c`. New `common/log.c`, `common/validate.c`, `common/sha256.c`, `server/accounts.c`. Shared `split_verb()`. The Makefile is updated and adds `make test`. |
| Tests | `tests/test_inlook.py` (184 checks). |
| Docs | README and HOW-IT-WORKS rewritten for the new behaviour and every concept requested. |

### Behaviour that changed (workflow)

- `make`, `./bin/mailserver` and `./bin/mailclient --server <ip>` work exactly as before.
- **New:** `./bin/mailserver stop`.
- Sign-up and sign-in use the **full address** (`alice@inlook.test`) instead of a bare username.
- `mailserver adduser` now takes an address (a bare name still works), applies the password rules, and accepts an optional name: `adduser alice@inlook.test secret1 "Alice Smith"`.
- Passwords must now have 6–64 characters with a letter and a digit. Existing accounts with weaker passwords can still sign in.
- The server prints events instead of raw protocol lines. Use `--trace` for the old, detailed output.
- In a conversation, `d` now deletes one message and `c` the whole conversation (Inbox and Sent).
- The client option `--quiet` was removed: it only restated the default (no trace).
- No features were removed.

## 3. Files

**New:**
`common/log.c`, `common/log.h`, `common/validate.c`, `common/validate.h`, `common/sha256.c`, `common/sha256.h`, `server/accounts.c`, `client/compose.c`, `client/ui.c`, `tests/test_inlook.py`, `docs/CHANGES.md`, `docs/TEST-RESULTS.txt`

**Modified:**
`Makefile`, `README.md`, `docs/HOW-IT-WORKS.md`, `common/util.c`, `common/util.h`, `common/net.c`, `common/net.h`, `server/main.c`, `server/server.h`, `server/store.c`, `server/smtp.c`, `server/pop3.c`, `server/imap.c`, `client/main.c`, `client/client.h`, `client/mailbox.c`, `client/proto.c`, `client/mime.c`

**Unchanged:** `client/thread.c`, `.gitignore`

**Removed:** none

## 4. Tests performed

`make test` starts its own server on spare ports in a temporary folder. It drives the real `mailclient` by typing into it, as a user would, and talks to the server over raw sockets for protocol-level checks. The full log is in [TEST-RESULTS.txt](TEST-RESULTS.txt).

| Area | Checks | Result |
|---|---|---|
| Menu input: letters, `2.5`, `1.0`, `-1`, `9`, empty, over-long, arrow-key codes | 10 | all pass |
| Sign-up (invalid names, addresses, passwords, mismatch), duplicate address, sign-in (wrong password, unknown address, 3 tries, case), hashing, salts, legacy upgrade | 28 | all pass |
| Sending and receiving (To/Cc/Bcc, Bcc hidden, From name, unread count, read flag), invalid recipients, unknown mailbox | 20 | all pass |
| Conversations: reply all, reply, 3-message thread on both sides, Cc copy, `R` marker, unrelated mail separate, headers | 9 | all pass |
| Drafts: save, edit, cancel, cancel after auto-save, send from Drafts, discard | 9 | all pass |
| Attachments: missing file, folder, `.exe`, >10 MB, quoted/space paths, empty file, add/remove, 5 attachments byte-exact, open text, no overwrite, forward, 9.5 MB byte-exact, SMTP SIZE limit | 23 | all pass |
| Deletion cases 1–5, restore to Sent, permanent delete on disk, Empty Trash, other users unaffected | 15 | all pass |
| POP3: auth, STAT/UIDL/RETR, invalid numbers, lock, interrupted session keeps mail, DELE/RSET/QUIT, client download keep / don't keep | 15 | all pass |
| IMAP: before LOGIN, LIST, SELECT, FETCH, STORE, sync between two sessions, SEARCH, APPEND/APPENDUID, MOVE/COPYUID, EXPUNGE, BAD, LOGOUT | 15 | all pass |
| 20 simultaneous SMTP sessions, unique UIDs, 5 client programs at once (two as the same user), connection via a non-loopback address | 4 | all pass |
| Malformed requests: wrong order, sender spoofing, relaying, disconnect mid-`DATA`, 2 MB line, binary junk, empty IMAP line, server still serving | 10 | all pass |
| Timeouts: idle client disconnected, hung server (client gives up after ~31 s), unreachable address, nothing listening | 5 | all pass |
| Client exit: menu, Ctrl-C at menu, Ctrl-C while writing (draft kept), end of input | 5 | all pass |
| Server killed (`SIGKILL`): client explains, stays signed in, send while down keeps the message, automatic reconnection, then send the kept message | 6 | all pass |
| Graceful shutdown: `stop` with IMAP + SMTP + POP3 sessions open (BYE / 421 / -ERR, DELE not applied), log steps, PID file, `stop` when not running, second server refused, immediate restart, Ctrl-C | 10 | all pass |
| **Total** | **184** | **184 pass** |

Also run by hand: two full client sessions under **Valgrind** (no memory errors or leaks reported), and the server under Valgrind with `--trace-children` during sign-in, sending, reading, deleting, restoring and a POP3 download (no errors). `make` builds with **zero warnings** under `-Wall -Wextra`.

Bugs found by the tests and fixed:
- `mailserver stop` waited 15 s: a finished server can linger briefly as a "zombie" process, so the stop command now also watches for the PID file to disappear.
- The client waited an extra 30 s after an IMAP timeout: broken connections are now closed at once.

### Not tested here, and why

- **Two physical machines.** Only one machine was available. The server binds to all interfaces, and the tests connect through the machine's network address (192.0.2.2), not just 127.0.0.1. A real second machine, and the Red Hat firewall commands, were not exercised.
- **The 10-second connect timeout.** In this test environment, connecting to an unroutable address failed instantly ("network unreachable") instead of waiting. The read timeout was tested with a fake server that never answers (the client gave up after about 31 s). The connect timeout uses the same socket option and was not observed directly.
- **Real network faults** (cable pulled, packet loss). These were simulated with a killed server, a hung server and refused connections.
- **Password echo on a real terminal.** The tests type through a pipe, not a terminal, so hiding the typed password was not checked automatically.
- **Red Hat.** Built and tested on Ubuntu 24.04 with gcc 13. The code uses only C11 and POSIX, so it should build unchanged with Red Hat's gcc.
- **Standard mail programs** (Thunderbird, Outlook) against this server were not tested, so no compatibility is claimed.

## 5. Remaining limitations

- No TLS: passwords and mail cross the network unencrypted (they are hashed only when stored).
- One mail domain; no delivery to other servers.
- No push (IMAP IDLE) or incremental sync (CONDSTORE): other devices update when a screen is refreshed (Enter at the menu).
- Fixed folders (INBOX, Sent, Drafts, Trash); no user-created folders, search, or flags such as "important".
- Messages are plain text. HTML mail is displayed as text, and the client composes plain text only.
- Attachments: at most 20 files and 10 MB per message. Opening a non-text attachment saves it and reports its type; the client does not launch other programs.
- Editing a reply that was saved as a draft keeps its place in the conversation, but the original is not marked "replied" when it is finally sent from Drafts.
- Password hashing uses iterated SHA-256 rather than bcrypt or Argon2, to stay free of libraries.
- Sign-up through the mail protocol (`XREGISTER`) is a demo convenience. Real providers sign people up on a website.
