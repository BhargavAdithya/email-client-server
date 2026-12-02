#!/usr/bin/env python3
"""
Automated tests for Inlook Mail.   Run:  make test   (or: python3 tests/test_inlook.py)

The tests start their own mail server in a temporary folder on spare ports,
so they never touch ./maildata or a server you have running. They drive the
real bin/mailclient program by typing into it (as a user would), and they
also talk to the server directly over TCP to check the protocols.

Only the Python standard library is used.
"""
import hashlib, os, random, re, shutil, signal, socket, subprocess, sys, tempfile, threading, time, base64

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SERVER = os.path.join(ROOT, "bin", "mailserver")
CLIENT = os.path.join(ROOT, "bin", "mailclient")
DOMAIN = "inlook.test"

RESULTS = []          # (section, name, ok, detail)
SECTION = ""


def section(name):
    global SECTION
    SECTION = name
    print(f"\n=== {name} ===")


def check(name, ok, detail=""):
    RESULTS.append((SECTION, name, bool(ok), detail))
    print(f"  [{'PASS' if ok else 'FAIL'}] {name}" + (f"  -- {detail}" if detail and not ok else ""))
    return ok


def sha(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def free_port():
    s = socket.socket()
    s.bind(("", 0))
    p = s.getsockname()[1]
    s.close()
    return p


class Env:
    def __init__(self):
        self.dir = tempfile.mkdtemp(prefix="inlook-test-")
        self.data = os.path.join(self.dir, "maildata")
        self.ports = [free_port(), free_port(), free_port()]  # smtp, pop3, imap
        self.log = os.path.join(self.dir, "server.log")
        self.server = None
        self.extra = []

    # ---------- server ----------
    def server_args(self):
        return ["--data", self.data, "--smtp-port", str(self.ports[0]), "--pop3-port", str(self.ports[1]),
                "--imap-port", str(self.ports[2])] + self.extra

    def start(self, extra=None):
        if extra is not None:
            self.extra = extra
        self.logf = open(self.log, "a")
        self.server = subprocess.Popen([SERVER] + self.server_args(), stdout=self.logf, stderr=subprocess.STDOUT,
                                       start_new_session=True)  # own process group, like a separate terminal
        for _ in range(50):
            try:
                socket.create_connection(("127.0.0.1", self.ports[2]), timeout=0.2).close()
                return
            except OSError:
                time.sleep(0.1)
        raise RuntimeError("server did not start:\n" + self.read_log())

    def stop(self):
        r = subprocess.run([SERVER, "stop", "--data", self.data], capture_output=True, text=True, timeout=30)
        if self.server:
            self.server.wait(timeout=20)
        return r

    def kill9(self):
        os.killpg(self.server.pid, signal.SIGKILL)  # the server and its children, like a crash or power loss
        self.server.wait()
        pidf = os.path.join(self.data, "mailserver.pid")
        if os.path.exists(pidf):
            os.unlink(pidf)  # a crashed server leaves a stale pid file; a dead pid is ignored anyway

    def read_log(self):
        with open(self.log, errors="replace") as f:
            return f.read()

    # ---------- mailbox files on the server ----------
    def files(self, user, folder):
        d = os.path.join(self.data, "mail", user, folder)
        if not os.path.isdir(d):
            return []
        return sorted(f for f in os.listdir(d) if f.endswith(".eml"))

    def read_msg(self, user, folder, name):
        with open(os.path.join(self.data, "mail", user, folder, name), "rb") as f:
            return f.read().decode("latin1")

    # ---------- the real client program ----------
    def client_dir(self, who):
        d = os.path.join(self.dir, "clients", who)
        os.makedirs(d, exist_ok=True)
        return d

    def client_args(self, extra=()):
        return [CLIENT, "--server", "127.0.0.1", "--smtp-port", str(self.ports[0]), "--pop3-port", str(self.ports[1]),
                "--imap-port", str(self.ports[2])] + list(extra)

    def run(self, who, lines, timeout=90, extra=()):
        """Run mailclient, type the given lines, return everything it printed."""
        data = "".join(l + "\n" for l in lines)
        r = subprocess.run(self.client_args(extra), input=data.encode(), stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, cwd=self.client_dir(who), timeout=timeout)
        return r.stdout.decode(errors="replace"), r.returncode


class Live:
    """A client program that keeps running, for Ctrl-C and server-crash tests."""

    def __init__(self, env, who, extra=()):
        self.p = subprocess.Popen(env.client_args(extra), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.STDOUT, cwd=env.client_dir(who))
        self.buf = b""
        self.t = threading.Thread(target=self._reader, daemon=True)
        self.t.start()

    def _reader(self):
        while True:
            b = self.p.stdout.read1(65536)
            if not b:
                break
            self.buf += b

    def out(self):
        return self.buf.decode(errors="replace")

    def send(self, *lines):
        for l in lines:
            self.p.stdin.write((l + "\n").encode())
        self.p.stdin.flush()

    def wait_for(self, text, timeout=20, start=0):
        end = time.time() + timeout
        while time.time() < end:
            if text in self.out()[start:]:
                return True
            if self.p.poll() is not None and text not in self.out()[start:]:
                time.sleep(0.2)
                return text in self.out()[start:]
            time.sleep(0.05)
        return False

    def sigint(self):
        self.p.send_signal(signal.SIGINT)

    def finish(self, timeout=20):
        try:
            self.p.stdin.close()
        except Exception:
            pass
        try:
            return self.p.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.p.kill()
            return None


# ---------- raw protocol helpers ----------
class Imap:
    def __init__(self, env, host="127.0.0.1"):
        self.s = socket.create_connection((host, env.ports[2]), timeout=15)
        self.f = self.s.makefile("rwb")
        self.greeting = self.f.readline().decode()
        self.n = 0

    def raw(self, line):
        self.f.write(line.encode() + b"\r\n")
        self.f.flush()

    def readline(self):
        l = self.f.readline()
        if not l:
            raise EOFError("connection closed")
        return l.decode("latin1").rstrip("\r\n")

    def cmd(self, c):
        self.n += 1
        tag = f"T{self.n}"
        self.raw(f"{tag} {c}")
        return self._until(tag)

    def _until(self, tag):
        lines = []
        while True:
            l = self.readline()
            m = re.search(r"\{(\d+)\}$", l)
            lines.append(l)
            if m:
                lines.append(self.f.read(int(m.group(1))).decode("latin1"))
                continue
            if l.startswith(tag + " "):
                return lines

    def append(self, folder, flags, data):
        self.n += 1
        tag = f"T{self.n}"
        self.raw(f"{tag} APPEND {folder} ({flags}) {{{len(data)}}}")
        cont = self.readline()
        if not cont.startswith("+"):
            return [cont]
        self.f.write(data + b"\r\n")
        self.f.flush()
        return self._until(tag)

    def close(self):
        # makefile() keeps its own reference to the socket: close both, or the
        # connection would stay open
        for x in (self.f, self.s):
            try:
                x.close()
            except Exception:
                pass


class LineConn:
    """SMTP or POP3 over a raw socket."""

    def __init__(self, port, host="127.0.0.1", timeout=15):
        self.s = socket.create_connection((host, port), timeout=timeout)
        self.f = self.s.makefile("rwb")

    def line(self):
        l = self.f.readline()
        if not l:
            raise EOFError("connection closed")
        return l.decode("latin1").rstrip("\r\n")

    def reply(self):  # SMTP multi-line reply
        while True:
            l = self.line()
            if len(l) < 4 or l[3] != "-":
                return l

    def send(self, line):
        self.f.write(line.encode() + b"\r\n")
        self.f.flush()

    def close(self):
        for x in (self.f, self.s):
            try:
                x.close()
            except Exception:
                pass


def smtp_login(env, user, pw):
    c = LineConn(env.ports[0])
    c.reply()
    c.send("EHLO tester")
    c.reply()
    c.send("AUTH PLAIN " + base64.b64encode(f"\0{user}\0{pw}".encode()).decode())
    r = c.reply()
    return c, r


def smtp_send_raw(env, user, pw, to, subject, body="hi"):
    c, r = smtp_login(env, user, pw)
    c.send(f"MAIL FROM:<{user}>")
    c.reply()
    c.send(f"RCPT TO:<{to}>")
    c.reply()
    c.send("DATA")
    c.reply()
    c.send(f"From: {user}\r\nTo: {to}\r\nSubject: {subject}\r\nMessage-ID: <{random.random()}@t>\r\n\r\n{body}\r\n.")
    r = c.reply()
    c.send("QUIT")
    c.reply()
    c.close()
    return r


# ---------- client keystroke helpers ----------
def login(addr, pw):
    return ["2", addr, pw]


def signout_exit():
    return ["0", "0"]


def register(name, addr, pw):
    return ["1", name, addr, pw, pw]


def compose(to, subject, body, cc="", bcc="", files=(), send=True):
    keys = ["1", to, cc, bcc, subject] + body.split("\n") + ["."]
    if files:
        keys += ["y"]
        for f in files:
            keys += ["1", f]
        keys += ["3"]
    else:
        keys += ["n"]
    keys += ["1" if send else "2"]
    return keys


PW = {"alice": "alice123", "bob": "bob12345", "carol": "carol123", "dave": "dave1234", "erin": "erin1234",
      "frank": "frank123", "gina": "gina1234"}
NAMES = {"alice": "Alice Smith", "bob": "Bob Brown", "carol": "Carol King", "dave": "Dave Jones", "erin": "Erin Lee",
         "frank": "Frank Ocean", "gina": "Gina Torres"}


def A(u):
    return f"{u}@{DOMAIN}"


# =====================================================================
def main():
    if not (os.path.exists(SERVER) and os.path.exists(CLIENT)):
        print("Build first: make")
        return 2
    env = Env()
    print(f"Test folder: {env.dir}\nPorts: SMTP {env.ports[0]}  POP3 {env.ports[1]}  IMAP {env.ports[2]}")
    env.start()
    try:
        run_all(env)
    finally:
        if env.server and env.server.poll() is None:
            env.stop()
    passed = sum(1 for r in RESULTS if r[2])
    print(f"\n==================== {passed} of {len(RESULTS)} checks passed ====================")
    for s, n, ok, d in RESULTS:
        if not ok:
            print(f"FAILED: [{s}] {n}  {d}")
    keep = os.environ.get("KEEP")
    if not keep:
        shutil.rmtree(env.dir, ignore_errors=True)
    else:
        print("Kept test folder:", env.dir)
    return 0 if passed == len(RESULTS) else 1


def run_all(env):
    t_inputs(env)
    t_accounts(env)
    t_send_receive(env)
    t_threading(env)
    t_drafts(env)
    t_attachments(env)
    t_deletion(env)
    t_pop3(env)
    t_imap(env)
    t_concurrency(env)
    t_bad_requests(env)
    t_timeouts(env)
    t_client_shutdown(env)
    t_server_crash(env)
    t_graceful_shutdown(env)


# ---------------------------------------------------------------------
def t_inputs(env):
    section("1. Input validation (menus)")
    out, rc = env.run("x", ["abc", "2.5", "-1", "9", "", "   ", "x" * 100, "\x1b[A", "1.0", "0"])
    check("letters refused at the start menu", "'abc' is not a number" in out)
    check("decimal 2.5 refused", "'2.5' is not a whole number" in out)
    check("decimal 1.0 refused", "'1.0' is not a whole number" in out)
    check("-1 refused (out of range)", "-1 is not one of the choices" in out)
    check("9 refused (out of range)", "9 is not one of the choices" in out)
    check("empty input asks again", out.count("Please type a number from 0 to 2") >= 2)
    check("over-long input refused, not truncated", "That is too long" in out)
    check("control characters (arrow key) refused", "control characters" in out)
    check("program still exits normally with 0", "Goodbye." in out and rc == 0, out[-300:])
    check("program did not treat 'abc' as Exit (old bug)", out.count("Choose 0-2:") >= 9)


def t_accounts(env):
    section("2-3. Registration, login, password storage")
    keys = ["1",
            "", ]  # empty name = cancel
    out, _ = env.run("x", keys + ["0"])
    check("empty input cancels registration", "Account creation cancelled" in out)

    keys = ["1", "<script>", "123", "Alice Smith",
            "alice", "alice@", "al..ice@inlook.test", "alice@gmail.com", "-alice@inlook.test", "alice@inlook.test",
            "abc", "abcdefg", "1234567", " abc123", PW["alice"], "different1", PW["alice"], PW["alice"], "0"]
    out, _ = env.run("alice", keys)
    check("name with < > refused", "may only contain letters" in out)
    check("name without letters refused", "must contain at least one letter" in out)
    check("address without @domain refused", "Please type the whole address including @inlook.test" in out)
    check("'alice@' refused as invalid", "'alice@' is not a valid email address" in out)
    check("'al..ice@' refused", "'al..ice@inlook.test' is not a valid email address" in out)
    check("other domain refused", "only has addresses ending in @inlook.test" in out)
    check("'-alice@' refused (must start with letter/digit)", "must start with a letter" in out)
    check("availability checked before password", "alice@inlook.test is available" in out)
    check("short password refused", "6 to 64 characters" in out)
    check("password needs letter and digit", out.count("at least one letter and one digit") >= 3)
    check("password with leading space refused", "must not start or end with a space" in out)
    check("password confirmation mismatch detected", "do not match" in out)
    check("account created", "Account created: Alice Smith <alice@inlook.test>" in out, out[-500:])

    for u in ["bob", "carol", "dave", "erin", "frank", "gina"]:
        out, _ = env.run(u, register(NAMES[u], A(u), PW[u]) + ["0"])
        if "Account created" not in out:
            check(f"register {u}", False, out[-400:])

    out, _ = env.run("x", ["1", "Another Alice", "alice@inlook.test", "", "0"])
    check("duplicate address refused at step 2", "alice@inlook.test is already registered" in out)
    im = Imap(env)
    r = im.cmd('XREGISTER "alice@inlook.test" "zzzz9999" "Mallory"')
    check("duplicate refused by the server too (XREGISTER)", "ALREADYEXISTS" in r[-1], r[-1])
    r = im.cmd('XREGISTER "x@inlook.test" "short" "X"')
    check("server enforces password rules too", " NO " in r[-1], r[-1])
    im.close()

    users = open(os.path.join(env.data, "users.txt")).read()
    check("users.txt holds salted hashes", users.count("$sha256$20000$") == 7, users[:200])
    check("no plain-text password in users.txt", PW["alice"] not in users and PW["bob"] not in users)
    salts = re.findall(r"\$sha256\$\d+\$([0-9a-f]+)\$", users)
    check("every account has its own salt", len(set(salts)) == len(salts) == 7)

    out, _ = env.run("alice", login("alice@inlook.test", "wrongpass1") + login("nobody@inlook.test", PW["alice"]) +
                     login("alice@inlook.test", "alsowrong2"))
    check("wrong password / unknown address rejected", out.count("Incorrect email address or password") == 3, out[-600:])
    check("after 3 failed tries back to start menu", "Returning to the start menu" in out)
    out, _ = env.run("alice", ["2", "alice", "", "0"])
    check("sign-in requires the full address", "Please type the whole address" in out)
    out, _ = env.run("alice", login("ALICE@Inlook.Test", PW["alice"]) + signout_exit())
    check("sign-in works, address is case-insensitive", "Welcome, Alice Smith <alice@inlook.test>" in out, out[-400:])
    log = env.read_log()
    check("server logs successful authentication", "User alice@inlook.test authenticated" in log)
    check("server logs failed authentication", "Authentication failed for 'alice@inlook.test'" in log)

    # an account from the old version (plain text) still works and gets upgraded
    with open(os.path.join(env.data, "users.txt"), "a") as f:
        f.write("legacy:oldpass1\n")
    im = Imap(env)
    r = im.cmd('LOGIN "legacy@inlook.test" "oldpass1"')
    im.close()
    users = open(os.path.join(env.data, "users.txt")).read()
    check("old plain-text account can sign in", "OK" in r[-1], r[-1])
    check("...and its password is rewritten as a hash", "legacy:$sha256$" in users and "oldpass1" not in users)


def t_send_receive(env):
    section("Sending and receiving")
    keys = login(A("bob"), PW["bob"]) + compose(A("alice"), "Project kickoff", "Hi Alice,\nwelcome aboard.",
                                                 cc=A("carol"), bcc=A("dave")) + signout_exit()
    out, _ = env.run("bob", keys)
    check("bob sends to alice (Cc carol, Bcc dave)", "Message sent to 3 recipients" in out, out[-600:])
    for u in ["alice", "carol", "dave"]:
        check(f"{u} has the message in INBOX on the server", len(env.files(u, "INBOX")) == 1)
    m = env.read_msg("alice", "INBOX", env.files("alice", "INBOX")[0])
    check("delivered copy hides Bcc", "Bcc:" not in m and "dave" not in m.split("\r\n\r\n")[0].split("Return-Path")[1])
    check("From header has the display name", 'From: "Bob Brown" <bob@inlook.test>' in m)
    s = env.read_msg("bob", "Sent", env.files("bob", "Sent")[0])
    check("sender's Sent copy keeps Bcc", "Bcc: dave@inlook.test" in s)

    out, _ = env.run("alice", login(A("alice"), PW["alice"]) + ["2", "1", "b", ""] + signout_exit())
    check("alice sees 1 unread in the menu", "2. Inbox      (1 unread)" in out)
    check("alice opens the message", "welcome aboard." in out and "From    : \"Bob Brown\" <bob@inlook.test>" in out)
    check("opening marks it read on the server", "\\Seen" in open(os.path.join(env.data, "mail", "alice", "INBOX",
                                                                                  env.files("alice", "INBOX")[0].replace(".eml", ".flags"))).read())

    keys = login(A("bob"), PW["bob"]) + ["1", "alice", "alice@gmail.com", "", A("alice"), "x@@y", "", "",
                                         "S" * 250, "Short subject", "text", ".", "n", "9", "abc", "1"] + signout_exit()
    out, _ = env.run("bob", keys)
    check("To 'alice' (no domain) refused", "'alice' is not a valid email address" in out)
    check("To other domain refused", "is outside @inlook.test" in out)
    check("empty To refused (required)", "At least one recipient is needed" in out)
    check("bad Cc refused", "'x@@y' is not a valid email address" in out)
    check("over-long subject refused", "That is too long" in out)
    check("review menu refuses 9 and abc", "9 is not one of the choices" in out and "'abc' is not a number" in out)
    check("message finally sent", "Message sent to 1 recipient" in out)
    out, _ = env.run("bob", login(A("bob"), PW["bob"]) + compose(A("nobody"), "x", "y") + ["2"] + signout_exit())
    check("unknown recipient explained in words", "There is no mailbox called nobody@inlook.test" in out, out[-800:])
    check("...the message is not lost (stays in compose, saved on request)", "Saved in Drafts" in out)
    log = env.read_log()
    check("server logs message received + delivered", "Message received from bob@inlook.test for 3 recipient(s)" in log
          and "Delivered to alice@inlook.test" in log)


def t_threading(env):
    section("9. Conversations (threading)")
    out, _ = env.run("alice", login(A("alice"), PW["alice"]) + ["2", ""] + signout_exit())
    rows = re.findall(r"^\s+(\d+)\s+.\s+.\s+.*?(Project kickoff|Short subject)", out, re.M)
    idx = dict((b, a) for a, b in rows)
    keys = login(A("alice"), PW["alice"]) + ["2", idx.get("Project kickoff", "1"), "a",
                                              "Thanks Bob, see you Monday.", ".", "n", "1", ""] + signout_exit()
    out, _ = env.run("alice", keys)
    check("alice replies all", "Message sent to 2 recipients" in out, out[-500:])
    # bob replies to alice's reply
    out, _ = env.run("bob", login(A("bob"), PW["bob"]) + ["2", ""] + signout_exit())
    check("bob sees '(2) Re: Project kickoff' as one conversation", "(2) Re: Project kickoff" in out, out[-800:])
    out, _ = env.run("bob", login(A("bob"), PW["bob"]) + ["2", "1", "r", "Great, Monday it is.", ".", "n", "1", ""] + signout_exit())
    check("bob replies again", "Message sent to 1 recipient" in out, out[-500:])
    out, _ = env.run("alice", login(A("alice"), PW["alice"]) + ["2", ""] + signout_exit())
    check("alice sees the whole exchange as '(3) Re: Project kickoff'", "(3) Re: Project kickoff" in out, out[-800:])
    check("unrelated mail stays a separate conversation", "Short subject" in out)
    out, _ = env.run("alice", login(A("alice"), PW["alice"]) + ["2", "1", "b", ""] + signout_exit())
    check("conversation shows Inbox and Sent messages, oldest first",
          re.search(r"\[1\] Inbox.*Hi Alice.*\[2\] Sent.*Thanks Bob.*\[3\] Inbox.*Monday it is", out, re.S) is not None)
    im = Imap(env)
    im.cmd(f'LOGIN "{A("alice")}" "{PW["alice"]}"')
    im.cmd("SELECT INBOX")
    r = "\n".join(im.cmd("UID FETCH 1:* (BODY.PEEK[HEADER])"))
    im.close()
    check("reply carries In-Reply-To and References headers", "In-Reply-To:" in r and "References:" in r)
    out, _ = env.run("carol", login(A("carol"), PW["carol"]) + ["2", ""] + signout_exit())
    check("carol (Cc) got the reply-all in the same conversation", "(2) Re: Project kickoff" in out, out[-600:])
    out, _ = env.run("bob", login(A("bob"), PW["bob"]) + ["2", ""] + signout_exit())
    check("replied conversation is marked R", re.search(r"\s+R\s+.*Project kickoff", out) is not None, out[-800:])


def t_drafts(env):
    section("8. Drafts: save, edit, cancel, send")
    out, _ = env.run("gina", login(A("gina"), PW["gina"]) + compose(A("alice"), "Draft one", "first version", send=False)
                     + signout_exit())
    check("save as draft", "Saved in Drafts" in out and len(env.files("gina", "Drafts")) == 1)
    out, _ = env.run("gina", login(A("gina"), PW["gina"]) + ["4", "1", "e", "4", "Draft one v2", "2", ""] + signout_exit())
    check("edit screen lists what can be changed", "recipients (3)" in out and "Cancel (8)" in out)
    d = env.files("gina", "Drafts")
    check("edited draft saved, still exactly one draft", len(d) == 1 and "Subject: Draft one v2" in env.read_msg("gina", "Drafts", d[0]))
    out, _ = env.run("gina", login(A("gina"), PW["gina"]) + ["4", "1", "e", "4", "SHOULD NOT STAY", "8", "y", ""] + signout_exit())
    d = env.files("gina", "Drafts")
    check("cancel editing keeps the original", "Your changes were thrown away" in out and len(d) == 1 and
          "Subject: Draft one v2" in env.read_msg("gina", "Drafts", d[0]))
    # cancel after auto-save has already replaced the draft on the server
    lv = Live(env, "gina", ["--autosave", "5"])
    lv.send(*login(A("gina"), PW["gina"]), "4", "1", "e", "5", "2")
    lv.send("added line while editing")
    ok = lv.wait_for("(Draft saved automatically", 15)
    check("auto-save happens while typing", ok, lv.out()[-500:])
    lv.send(".", "8", "y", "", *signout_exit())
    lv.finish()
    d = env.files("gina", "Drafts")
    body = env.read_msg("gina", "Drafts", d[0]) if d else ""
    check("cancel after auto-save puts the original back", len(d) == 1 and "added line" not in body and "Draft one v2" in body,
          f"{d} {body[-200:]}")
    out, _ = env.run("gina", login(A("gina"), PW["gina"]) + ["4", "1", "e", "1", ""] + signout_exit())
    check("send a draft from Drafts", "Message sent to 1 recipient" in out and env.files("gina", "Drafts") == [])
    check("sent draft is in Sent", len(env.files("gina", "Sent")) == 1)
    out, _ = env.run("gina", login(A("gina"), PW["gina"]) + compose(A("alice"), "throwaway", "x", send=False)[:-1] +
                     ["8", "n", "8", "y"] + signout_exit())
    check("discard asks for confirmation and removes the draft", "Message discarded" in out and env.files("gina", "Drafts") == [])


def t_attachments(env):
    section("7. Attachments")
    work = env.client_dir("erin")
    files = {"photo.bin": os.urandom(300 * 1024), "report.pdf": os.urandom(2 * 1024 * 1024),
             "notes.txt": b"Line one\nLine two with a . at start\n.dot line\n", "empty.dat": b"",
             "virus.exe": b"MZ", "big.iso": os.urandom(11 * 1024 * 1024), "name with space.txt": b"spaces ok\n"}
    for n, b in files.items():
        with open(os.path.join(work, n), "wb") as f:
            f.write(b)
    os.makedirs(os.path.join(work, "afolder"), exist_ok=True)
    keys = login(A("erin"), PW["erin"]) + ["1", A("frank"), "", "", "Files for you", "See attached.", ".", "y",
                                           "1", "nofile.txt", "afolder", "virus.exe", "big.iso", "",  # invalid ones, then cancel
                                           "1", "photo.bin",
                                           "1", os.path.join(work, "report.pdf"),
                                           "1", "'notes.txt'",
                                           "1", "empty.dat",
                                           "1", "\"name with space.txt\"",
                                           "2", "9", "2",          # remove: 9 invalid, then #2 (report.pdf)
                                           "1", "report.pdf",       # add it back
                                           "3", "1"] + signout_exit()
    out, _ = env.run("erin", keys)
    check("missing file explained", "There is no file 'nofile.txt'" in out)
    check("folder refused", "is a folder" in out)
    check("program file blocked", "'virus.exe' is a program file" in out)
    check("over 10 MB refused", "'big.iso' is" in out and "limited to 10.0 MB" in out)
    check("quoted path and path with spaces accepted", "Attached notes.txt" in out and "Attached name with space.txt" in out)
    check("empty file can be attached", "Attached empty.dat (0 B" in out)
    check("list shows attached files with sizes", "Attached files (5 of at most 20" in out)
    check("invalid number when removing refused", "9 is not one of the choices" in out)
    check("attachment removed", "Removed report.pdf" in out)
    check("message with 5 attachments sent", "Message sent to 1 recipient" in out, out[-500:])
    log = env.read_log()
    check("server logs the attachments it received", "5 attachment(s): photo.bin" in log)
    # attachment order after the remove/add above: photo.bin, notes.txt, empty.dat, name with space.txt, report.pdf
    keys = login(A("frank"), PW["frank"]) + ["2", "1", "s", "a", "o 2", "b", ""] + signout_exit()
    out, _ = env.run("frank", keys)
    check("receiver sees attachment info (name, size, type)", "photo.bin  (300.0 KB, application/octet-stream)" in out)
    dl = os.path.join(env.client_dir("frank"), "downloads", "frank")
    for n in ["photo.bin", "report.pdf", "notes.txt", "empty.dat", "name with space.txt"]:
        p = os.path.join(dl, n)
        check(f"{n} saved and identical byte for byte", os.path.exists(p) and sha(p) == hashlib.sha256(files[n]).hexdigest())
    check("open a text attachment shows it", "Line two with a . at start" in out and ".dot line" in out)
    out, _ = env.run("frank", login(A("frank"), PW["frank"]) + ["2", "1", "s", "1", "b", ""] + signout_exit())
    check("saving again never overwrites (photo(1).bin)", os.path.exists(os.path.join(dl, "photo(1).bin")))
    # forward keeps the attachments
    out, _ = env.run("frank", login(A("frank"), PW["frank"]) + ["2", "1", "f", A("gina"), "", "", "", "FYI", ".", "n", "1", ""] +
                     signout_exit())
    check("forward sends the attachments on", "Message sent to 1 recipient" in out and
          "5 attachment(s)" in env.read_log().split("Message received from frank@inlook.test")[-1].split("\n")[0])
    # large file close to the limit
    big = os.urandom(9 * 1024 * 1024 + 500 * 1024)
    with open(os.path.join(work, "large.bin"), "wb") as f:
        f.write(big)
    t0 = time.time()
    out, _ = env.run("erin", login(A("erin"), PW["erin"]) + compose(A("gina"), "Large file", "9.5 MB", files=["large.bin"]) +
                     signout_exit(), timeout=120)
    check("9.5 MB attachment sent", "Message sent to 1 recipient" in out, out[-400:])
    out, _ = env.run("gina", login(A("gina"), PW["gina"]) + ["2", "1", "s", "b", ""] + signout_exit(), timeout=120)
    p = os.path.join(env.client_dir("gina"), "downloads", "gina", "large.bin")
    check(f"9.5 MB attachment received intact ({time.time() - t0:.1f}s round trip)", os.path.exists(p) and sha(p) == hashlib.sha256(big).hexdigest())
    # SMTP size limit on the server
    c, _ = smtp_login(env, A("erin"), PW["erin"])
    c.send(f"MAIL FROM:<{A('erin')}> SIZE=30000000")
    r = c.reply()
    c.close()
    check("server refuses a 30 MB message up front (SMTP SIZE)", r.startswith("552"), r)


def t_deletion(env):
    section("9. Deletion cases, Trash, restore, permanent delete")
    out, _ = env.run("erin", login(A("erin"), PW["erin"]) + compose(A("frank"), "Case study", "m1 from erin") + signout_exit())
    out, _ = env.run("frank", login(A("frank"), PW["frank"]) + ["2", ""] + signout_exit())
    row = re.search(r"^\s+(\d+)\s+N\s+.\s+Erin Lee\s+Case study", out, re.M)
    n = row.group(1) if row else "1"
    out, _ = env.run("frank", login(A("frank"), PW["frank"]) + ["2", n, "r", "m2 reply from frank", ".", "n", "1", ""] + signout_exit())
    check("frank replied (conversation of 2)", "Message sent to 1 recipient" in out)
    inbox_before = env.files("frank", "INBOX")
    sent_before = len(env.files("frank", "Sent"))
    out, _ = env.run("frank", login(A("frank"), PW["frank"]) + ["2", "1", "d 1", ""] + signout_exit())
    check("case 1: delete ONE message of a conversation", "Message [1] moved to Trash. The other messages" in out, out[-600:])
    check("case 1: only that message left frank's Inbox", len(env.files("frank", "INBOX")) == len(inbox_before) - 1)
    check("case 1: his reply in Sent is unaffected", len(env.files("frank", "Sent")) == sent_before)
    check("case 4: erin's copies are untouched", any("Case study" in env.read_msg("erin", "Sent", f) for f in env.files("erin", "Sent")))
    out, _ = env.run("erin", login(A("erin"), PW["erin"]) + ["2", ""] + signout_exit())
    row = re.search(r"^\s+(\d+)\s+N\s+.\s+Frank Ocean\s+.*Case study", out, re.M)
    out, _ = env.run("erin", login(A("erin"), PW["erin"]) + ["2", row.group(1) if row else "1", "r", "m3 from erin again", ".", "n", "1", ""] +
                     signout_exit())
    out, _ = env.run("frank", login(A("frank"), PW["frank"]) + ["2", "1", "b", ""] + signout_exit())
    check("case 2: new reply joins the conversation (m2 + m3)", "(2) Re: Case study" in out and "m3 from erin again" in out, out[-1500:])
    check("case 2: the deleted message is NOT brought back", "m1 from erin" not in out.split("Conversation:")[-1].split("[1]")[0]
          and out.count("m1 from erin") <= 2)
    check("case 2: the view says 1 message is in Trash", "1 more message of this conversation is in Trash" in out)
    trash_before = len(env.files("frank", "Trash"))
    out, _ = env.run("frank", login(A("frank"), PW["frank"]) + ["2", "1", "c", "n", "c", "y", ""] + signout_exit())
    check("case 3: whole-conversation delete is a separate, confirmed action", "Delete the whole conversation? All 2 messages (1 received, 1 sent)" in out)
    check("case 3: both messages moved to Trash", "Moved 2 messages to Trash" in out and len(env.files("frank", "Trash")) == trash_before + 2)
    out, _ = env.run("frank", login(A("frank"), PW["frank"]) + ["5", ""] + signout_exit())
    rows = re.findall(r"^\s+(\d+)\s+([ISD])\s+", out, re.M)
    srow = next((a for a, b in rows if b == "S"), None)
    out, _ = env.run("frank", login(A("frank"), PW["frank"]) + ["5", srow or "1", "r", ""] + signout_exit())
    check("case 5: restore puts a sent message back in Sent", "Restored to Sent" in out and len(env.files("frank", "Sent")) == sent_before)
    t = env.files("frank", "Trash")
    out, _ = env.run("frank", login(A("frank"), PW["frank"]) + ["5", "1", "p", "y", ""] + signout_exit())
    check("case 5: permanent delete removes the file from the server disk", "Deleted permanently" in out and len(env.files("frank", "Trash")) == len(t) - 1)
    out, _ = env.run("frank", login(A("frank"), PW["frank"]) + ["5", "e", "y"] + signout_exit())
    check("case 5: Empty Trash", "Trash is empty" in out and env.files("frank", "Trash") == [])
    check("case 4: erin still has every message she sent/received", len(env.files("erin", "Sent")) >= 2 and len(env.files("erin", "INBOX")) >= 1)
    log = env.read_log()
    check("server logs moves and permanent deletions", "moved 1 message(s) from INBOX to Trash" in log and "Permanently deleted" in log)


def t_pop3(env):
    section("10. POP3")
    for i in range(3):
        smtp_send_raw(env, A("bob"), PW["bob"], A("dave"), f"pop test {i}")
    n0 = len(env.files("dave", "INBOX"))
    c = LineConn(env.ports[1])
    greet = c.line()
    c.send("USER " + A("dave"))
    c.line()
    c.send("PASS wrong123")
    r = c.line()
    check("POP3 wrong password -> -ERR", r.startswith("-ERR"), r)
    c.send("USER " + A("dave"))
    c.line()
    c.send("PASS " + PW["dave"])
    r = c.line()
    check("POP3 USER/PASS with full address", r.startswith("+OK") and f"{n0} message" in r, r)
    c.send("STAT")
    check("STAT", c.line().startswith(f"+OK {n0} "))
    c.send("UIDL")
    lines = [c.line()]
    while lines[-1] != ".":
        lines.append(c.line())
    check("UIDL lists stable unique ids", len(lines) == n0 + 2)
    c.send("RETR 1")
    first = c.line()
    msg = []
    while True:
        l = c.line()
        if l == ".":
            break
        msg.append(l)
    check("RETR returns the whole message", first.startswith("+OK") and any("Subject" in l for l in msg))
    for bad in ["RETR 0", "RETR 99", "RETR abc", "RETR 1.5"]:
        c.send(bad)
        r = c.line()
        if not r.startswith("-ERR"):
            check(f"{bad} rejected", False, r)
    check("RETR 0 / 99 / abc / 1.5 rejected", True)
    c.send("DELE 1")
    c.line()
    c2 = LineConn(env.ports[1])
    c2.line()
    c2.send("USER " + A("dave"))
    c2.line()
    c2.send("PASS " + PW["dave"])
    r = c2.line()
    check("second POP3 session refused while Inbox is locked", "IN-USE" in r, r)
    c2.close()
    c.close()  # connection drops without QUIT
    time.sleep(0.5)
    check("interrupted session (no QUIT): DELE not applied", len(env.files("dave", "INBOX")) == n0)
    check("server logs the cancelled deletion", "marked with DELE were kept (no QUIT" in env.read_log())
    c = LineConn(env.ports[1])
    c.line()
    c.send("USER " + A("dave"))
    c.line()
    c.send("PASS " + PW["dave"])
    c.line()
    c.send("DELE 1")
    c.line()
    c.send("RSET")
    c.line()
    c.send("DELE 2")
    c.line()
    c.send("QUIT")
    r = c.line()
    c.close()
    time.sleep(0.3)
    check("DELE + RSET + DELE + QUIT removes exactly one", "1 message(s) deleted" in r and len(env.files("dave", "INBOX")) == n0 - 1, r)
    n1 = len(env.files("dave", "INBOX"))
    out, _ = env.run("dave", login(A("dave"), PW["dave"]) + ["7", "y", "6", ""] + signout_exit())
    loc = os.path.join(env.client_dir("dave"), "localmail", "dave")
    check("client download (keep): local copies made", f"Downloaded {n1} new messages" in out and len(os.listdir(loc)) == n1, out[-400:])
    check("client download (keep): server Inbox unchanged", len(env.files("dave", "INBOX")) == n1)
    out, _ = env.run("dave", login(A("dave"), PW["dave"]) + ["7", "y"] + signout_exit())
    check("download again: nothing new (UIDL remembers)", "Downloaded 0 new messages" in out)
    out, _ = env.run("dave", login(A("dave"), PW["dave"]) + ["7", "n", ""] + signout_exit())
    check("client download (don't keep): removed from server", "removed from the server" in out and env.files("dave", "INBOX") == [])
    out, _ = env.run("dave", login(A("dave"), PW["dave"]) + ["6", "1", "b", ""] + signout_exit())
    check("local copies readable without IMAP", "Saved on this computer" in out and "pop test" in out)


def t_imap(env):
    section("10. IMAP")
    im = Imap(env)
    check("greeting lists capabilities", "IMAP4rev1" in im.greeting and "UIDPLUS" in im.greeting)
    r = im.cmd("SELECT INBOX")
    check("commands before LOGIN refused", " NO " in r[-1], r[-1])
    r = im.cmd(f'LOGIN "{A("carol")}" "{PW["carol"]}"')
    check("LOGIN", "OK" in r[-1])
    r = im.cmd('LIST "" "*"')
    check("LIST shows INBOX Sent Drafts Trash with special-use", "\\Sent" in "\n".join(r) and "\\Trash" in "\n".join(r))
    r = im.cmd("SELECT Nowhere")
    check("SELECT unknown folder -> NO", " NO " in r[-1])
    r = im.cmd("SELECT INBOX")
    exists = int(re.search(r"\* (\d+) EXISTS", "\n".join(r)).group(1))
    check("SELECT INBOX reports EXISTS/UIDVALIDITY/UIDNEXT", exists >= 1 and "UIDVALIDITY" in "\n".join(r) and "UIDNEXT" in "\n".join(r))
    r = im.cmd("UID FETCH 1:* (UID FLAGS)")
    uids = re.findall(r"UID (\d+)", "\n".join(r))
    check("UID FETCH flags", len(uids) == exists)
    im.cmd(f"UID STORE {uids[0]} -FLAGS (\\Seen)")
    # a second device sees the change (sync)
    im2 = Imap(env)
    im2.cmd(f'LOGIN "{A("carol")}" "{PW["carol"]}"')
    r = im2.cmd("STATUS INBOX (MESSAGES UNSEEN)")
    check("another session sees the unread flag (sync)", "UNSEEN" in r[0] and int(re.search(r"UNSEEN (\d+)", r[0]).group(1)) >= 1)
    im2.cmd("SELECT INBOX")
    r = im2.cmd(f"UID FETCH {uids[0]} (BODY[])")
    r = im.cmd(f"UID FETCH {uids[0]} (FLAGS)")
    check("reading on device 2 marks \\Seen for device 1", "\\Seen" in r[0], r[0])
    r = im.cmd("SEARCH UNSEEN")
    check("SEARCH UNSEEN", r[0].startswith("* SEARCH"))
    r = im.append("Drafts", "\\Draft", b"Subject: raw draft\r\n\r\nhello")
    check("APPEND returns APPENDUID", "APPENDUID" in r[-1], r[-1])
    im.cmd("SELECT INBOX")
    r = im.cmd(f"UID MOVE {uids[0]} Trash")
    check("UID MOVE to Trash returns COPYUID and EXPUNGE", "COPYUID" in "\n".join(r) and "EXPUNGE" in "\n".join(r))
    im.cmd("SELECT Trash")
    r = im.cmd("UID FETCH 1:* (UID)")
    tu = re.findall(r"UID (\d+)", "\n".join(r))
    im.cmd(f"UID STORE {tu[-1]} +FLAGS (\\Deleted)")
    r = im.cmd(f"UID EXPUNGE {tu[-1]}")
    check("UID STORE \\Deleted + UID EXPUNGE deletes permanently", "EXPUNGE" in r[0])
    r = im.cmd("FROBNICATE")
    check("unknown command -> BAD", " BAD " in r[-1])
    r = im.cmd("LOGOUT")
    check("LOGOUT -> BYE + OK", r[0].startswith("* BYE") and "OK" in r[-1])
    im.close()
    im2.close()


def t_concurrency(env):
    section("11. Several clients at the same time")
    before = len(env.files("alice", "INBOX"))
    errs = []

    def sender(i):
        try:
            r = smtp_send_raw(env, A("carol"), PW["carol"], A("alice"), f"parallel {i}")
            if not r.startswith("250"):
                errs.append(r)
        except Exception as e:
            errs.append(repr(e))

    th = [threading.Thread(target=sender, args=(i,)) for i in range(20)]
    for t in th:
        t.start()
    for t in th:
        t.join()
    after = env.files("alice", "INBOX")
    check("20 simultaneous SMTP sessions all delivered", not errs and len(after) == before + 20, str(errs[:3]))
    check("every message got its own UID (file lock)", len(set(after)) == len(after))
    outs = []

    def ui(u):
        outs.append(env.run(u, login(A(u), PW[u]) + ["2", ""] + signout_exit()))

    th = [threading.Thread(target=ui, args=(u,)) for u in ["alice", "bob", "carol", "alice", "erin"]]
    for t in th:
        t.start()
    for t in th:
        t.join()
    check("5 client programs at once (two as the same user)", all("Welcome" in o and "Goodbye." in o for o, _ in outs))
    ips = [l.split("--server ")[1].split()[0] for l in env.read_log().splitlines() if "Clients on other machines connect with" in l]
    if ips:
        r = subprocess.run(env.client_args() + ["--server", ips[0]], input=("\n".join(login(A("alice"), PW["alice"]) + signout_exit()) + "\n").encode(),
                           capture_output=True, cwd=env.client_dir("alice"), timeout=60)
        o = r.stdout.decode()
        check(f"client connects through the network address {ips[0]} (not only 127.0.0.1)", "Welcome, Alice Smith" in o, o[-300:])
    else:
        check("server lists a non-loopback address", False, "no address found")


def t_bad_requests(env):
    section("11. Malformed requests and interrupted connections")
    c = LineConn(env.ports[0])
    c.reply()
    for line, want in [("HELLO", "500"), ("MAIL FROM:<x@y>", "503"), ("EHLO", "501"), ("EHLO t", "250"),
                       ("MAIL FROM:<carol@inlook.test>", "530"), ("RCPT TO:<a@b>", "503")]:
        c.send(line)
        r = c.reply()
        if not r.startswith(want):
            check(f"SMTP {line!r} -> {want}", False, r)
    check("SMTP: wrong order / missing auth / junk answered with error codes", True)
    c.send("AUTH PLAIN " + base64.b64encode(f"\0{A('carol')}\0{PW['carol']}".encode()).decode())
    c.reply()
    c.send(f"MAIL FROM:<{A('bob')}>")
    r = c.reply()
    check("SMTP: cannot send as someone else (553)", r.startswith("553"), r)
    c.send(f"MAIL FROM:<{A('carol')}>")
    c.reply()
    c.send("RCPT TO:<someone@gmail.com>")
    r = c.reply()
    check("SMTP: no relaying to other domains (550)", r.startswith("550") and "Relaying denied" in r, r)
    c.send(f"RCPT TO:<{A('alice')}>")
    c.reply()
    c.send("DATA")
    c.reply()
    before = len(env.files("alice", "INBOX"))
    c.f.write(b"Subject: half\r\n\r\nthis message is never finis")
    c.f.flush()
    c.close()  # client vanishes in the middle of DATA
    time.sleep(0.5)
    check("client disconnecting mid-message: nothing half-delivered", len(env.files("alice", "INBOX")) == before)
    check("server logs the interrupted message", "was not completed" in env.read_log())
    s = socket.create_connection(("127.0.0.1", env.ports[2]), timeout=10)
    s.recv(1000)
    try:
        s.sendall(b"A1 " + b"X" * (2 * 1024 * 1024) + b"\r\n")
        resp = s.recv(1000)
    except OSError as e:
        resp = repr(e).encode()
    s.close()
    check("2 MB single line is refused and the connection closed", b"BYE" in resp or b"reset" in resp.lower(), resp[:80])
    s = socket.create_connection(("127.0.0.1", env.ports[1]), timeout=10)
    s.recv(1000)
    s.sendall(b"\x00\xff\xfe binary junk\r\nRETR 1\r\n")
    resp = b""
    try:
        while resp.count(b"\r\n") < 2:
            resp += s.recv(1000)
    except OSError:
        pass
    s.close()
    check("POP3: binary junk and commands before login get -ERR", resp.count(b"-ERR") == 2, resp)
    im = Imap(env)
    r = im.cmd(f'LOGIN "{A("carol")}" "{PW["carol"]}"')
    r = im.cmd("FETCH 1 (FLAGS)")
    check("IMAP FETCH without SELECT -> BAD", " BAD " in r[-1])
    im.raw("")
    l = im.readline()
    check("IMAP empty line -> BAD", "BAD" in l, l)
    im.close()
    check("server still serving after all of that", Imap(env).greeting.startswith("* OK"))


def t_timeouts(env):
    section("11. Timeouts")
    env.stop()
    env.start(["--idle-timeout", "3"])
    im = Imap(env)
    im.cmd(f'LOGIN "{A("carol")}" "{PW["carol"]}"')
    t0 = time.time()
    try:
        l = im.readline()
        closed = False
        try:
            im.readline()
        except EOFError:
            closed = True
    except Exception as e:
        l, closed = repr(e), False
    check(f"idle client disconnected after the timeout ({time.time() - t0:.1f}s)", "BYE Autologout" in l and closed, l)
    check("server logs the timeout", "silent for too long (timeout)" in env.read_log())
    env.stop()
    env.start([])
    t0 = time.time()
    r = subprocess.run([CLIENT, "--server", "10.255.255.1", "--imap-port", "1143"], input=b"2\nalice@inlook.test\nalice123\n0\n",
                       capture_output=True, timeout=60)
    el = time.time() - t0
    o = r.stdout.decode()
    check(f"unreachable server address: client gives up in {el:.1f}s with a message", "not available" in o and el < 25, o[-300:])
    # a "server" that accepts the connection, greets, then never answers (hung or network stalled)
    hang = socket.socket()
    hang.bind(("127.0.0.1", 0))
    hang.listen(5)
    conns = []

    def acceptor():
        while True:
            try:
                s, _ = hang.accept()
            except OSError:
                return
            s.sendall(b"* OK fake server that never answers\r\n")
            conns.append(s)

    threading.Thread(target=acceptor, daemon=True).start()
    t0 = time.time()
    r = subprocess.run([CLIENT, "--server", "127.0.0.1", "--imap-port", str(hang.getsockname()[1])],
                       input=b"2\nalice@inlook.test\nalice123\n0\n", capture_output=True, timeout=90)
    el = time.time() - t0
    o = r.stdout.decode()
    hang.close()
    check(f"server stops answering: client times out after {el:.0f}s instead of hanging", "timed out" in o and 25 < el < 45 and "Goodbye." in o,
          o[-300:])
    port = free_port()
    r = subprocess.run([CLIENT, "--server", "127.0.0.1", "--imap-port", str(port)], input=b"2\nalice@inlook.test\nalice123\n0\n",
                       capture_output=True, timeout=30)
    o = r.stdout.decode()
    check("no server running: 'connection refused' explained", "connection refused" in o and "Goodbye." in o, o[-300:])


def t_client_shutdown(env):
    section("5. Client exit and Ctrl-C")
    out, rc = env.run("alice", login(A("alice"), PW["alice"]) + signout_exit())
    check("menu: Sign out then Exit", "Signed out." in out and "Goodbye." in out and rc == 0)
    lv = Live(env, "alice")
    lv.send(*login(A("alice"), PW["alice"]))
    lv.wait_for("Choose 0-7")
    lv.sigint()
    rc = lv.finish()
    check("Ctrl-C at the menu: signs out and exits cleanly (exit code 0)",
          "Ctrl-C pressed. Signing out and closing the program." in lv.out() and "Goodbye." in lv.out() and rc == 0, lv.out()[-300:])
    nd = len(env.files("alice", "Drafts"))
    lv = Live(env, "alice")
    lv.send(*login(A("alice"), PW["alice"]), "1", A("bob"), "", "", "Interrupted", "half written text")
    lv.wait_for("Step 3 of 4")
    time.sleep(0.5)
    lv.sigint()
    ok = lv.wait_for("Your message is saved in Drafts")
    lv.send(*signout_exit())
    rc = lv.finish()
    check("Ctrl-C while writing: compose closes, draft kept, program continues", ok and rc == 0 and len(env.files("alice", "Drafts")) == nd + 1,
          lv.out()[-400:])
    out, rc = env.run("alice", login(A("alice"), PW["alice"]) + ["1", A("bob")])  # input ends (Ctrl-D) mid-compose
    check("end of input mid-compose: draft kept, clean exit", "saved in Drafts" in out and "Goodbye." in out and rc == 0, out[-300:])
    check("server shows clean client disconnects", "Client disconnected" in env.read_log())


def t_server_crash(env):
    section("5. Server crash, client reconnection, sending while the server is down")
    lv = Live(env, "alice")
    lv.send(*login(A("alice"), PW["alice"]))
    lv.wait_for("Choose 0-7")
    env.kill9()
    mark = len(lv.out())
    lv.send("")
    ok = lv.wait_for("The mail server is not available", 20, mark)
    check("client notices the server is gone and explains it", ok and "still signed in" in lv.out()[mark:], lv.out()[-400:])
    mark = len(lv.out())
    lv.send("2")
    ok = lv.wait_for("Cannot open Inbox", 20, mark)
    check("opening a folder while the server is down fails gracefully", ok)
    # write a message while the server is down: kept on this computer
    mark = len(lv.out())
    lv.send("1", A("bob"), "", "", "Written offline", "server is down", ".", "n", "1")
    ok = lv.wait_for("Not sent:", 20, mark)
    lv.send("2")
    ok2 = lv.wait_for("saved on this computer instead", 20, mark)
    check("send while server is down: not sent, explained, nothing lost", ok and ok2, lv.out()[-600:])
    env.start()
    mark = len(lv.out())
    lv.send("")
    ok = lv.wait_for("2. Inbox", 20, mark) and "(!)" not in lv.out()[mark:]
    check("server back: the same client reconnects by itself", ok, lv.out()[-400:])
    lv.send("6")
    lv.wait_for("Open message", 10, mark)
    o = lv.out()[mark:]
    rows = re.findall(r"^\s+(\d+)\s+U\s+", o, re.M)
    check("offline message listed as U (unsent) on this computer", bool(rows), o[-500:])
    before = len(env.files("bob", "INBOX"))
    mark = len(lv.out())
    lv.send(rows[0] if rows else "1", "e", "1")
    ok = lv.wait_for("Message sent to 1 recipient", 20, mark)
    lv.send("", *signout_exit())
    lv.finish()
    left = [f for f in os.listdir(os.path.join(env.client_dir("alice"), "localmail", "alice")) if f.startswith("unsent-")] \
        if os.path.isdir(os.path.join(env.client_dir("alice"), "localmail", "alice")) else []
    check("it can be sent once the server is back; local copy removed", ok and len(env.files("bob", "INBOX")) == before + 1 and not left,
          lv.out()[-400:])


def t_graceful_shutdown(env):
    section("5. Graceful server shutdown")
    r = subprocess.run([SERVER] + env.server_args(), capture_output=True, text=True, timeout=10)
    check("a second server on the same data is refused", r.returncode == 1 and "already running" in (r.stdout + r.stderr))
    smtp_send_raw(env, A("bob"), PW["bob"], A("carol"), "keep me")
    n_carol = len(env.files("carol", "INBOX"))
    im = Imap(env)
    im.cmd(f'LOGIN "{A("alice")}" "{PW["alice"]}"')
    sm = LineConn(env.ports[0])
    sm.reply()
    sm.send("EHLO t")
    sm.reply()
    po = LineConn(env.ports[1])
    po.line()
    po.send("USER " + A("carol"))
    po.line()
    po.send("PASS " + PW["carol"])
    po.line()
    po.send("DELE 1")
    po.line()
    time.sleep(0.3)
    t0 = time.time()
    r = env.stop()
    el = time.time() - t0
    check(f"'mailserver stop' from another terminal works ({el:.1f}s)", "has shut down" in r.stdout and env.server.returncode == 0, r.stdout)
    try:
        bye = im.readline()
    except Exception as e:
        bye = repr(e)
    check("connected IMAP client is told '* BYE Server is shutting down'", "BYE Server is shutting down" in bye, bye)
    try:
        r421 = sm.reply()
    except Exception as e:
        r421 = repr(e)
    check("connected SMTP client gets '421 ... shutting down'", r421.startswith("421") and "shutting down" in r421, r421)
    try:
        rp = po.line()
    except Exception as e:
        rp = repr(e)
    check("connected POP3 client gets -ERR, and its DELE is not applied", "shutting down" in rp and len(env.files("carol", "INBOX")) == n_carol, rp)
    log = env.read_log().split("Shutdown initiated")[-1]
    check("server log shows each shutdown step", all(s in log for s in ["no new connections are accepted", "Asking 3 connected",
                                                                         "All client sessions closed", "Shutdown completed"]), log[-600:])
    check("pid file removed", not os.path.exists(os.path.join(env.data, "mailserver.pid")))
    r = subprocess.run([SERVER, "stop", "--data", env.data], capture_output=True, text=True, timeout=10)
    check("'stop' with no server running says so", "No mail server is running" in r.stdout and r.returncode == 1)
    env.start()
    check("ports are free again: restart works immediately (SO_REUSEADDR)", Imap(env).greeting.startswith("* OK"))
    os.killpg(env.server.pid, signal.SIGINT)  # Ctrl-C in the server's terminal
    time.sleep(1.5)
    im = Imap(env)
    alive = im.greeting.startswith("* OK")
    im.close()
    check("Ctrl-C in the server terminal is ignored; the server keeps running",
          env.server.poll() is None and alive and "Ctrl-C ignored" in env.read_log())
    env.stop()
    env.server = None


if __name__ == "__main__":
    sys.exit(main())
