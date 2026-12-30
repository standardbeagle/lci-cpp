#!/usr/bin/env python3
"""statewalk driver for lci (driver protocol 1: JSON lines on stdin/stdout).

One driver serves every model under models/statewalk and the ones of models/races that are
driven; the model name in `hello` picks the bindings. Every binding goes through lci's public surface, as models/README.md's contract
names it:

  - the CLI: `lci search`, `lci server --daemon`, `lci shutdown`, `lci status --json`,
    `lci servers --json`, `lci --version`;
  - the documented HTTP API over the root's Unix socket (docs http-socket-api.mdx):
    GET /ping, POST /search, POST /reindex. The socket address is the one `lci servers --json`
    reports.

The environment actions are the one exception the contract names: `crash` kills the server
process (its pid from `lci servers --json`) and `idle` lets time pass. File edits are the
person's own actions on their files, not on lci.

Isolation. Every lci process the driver starts gets a private XDG_RUNTIME_DIR, so its sockets
and instance registry are its own: `lci servers` and `lci shutdown --all` see only the servers
this driver started, never anyone else's. The roots are temporary directories. `bye` and exit
stop every server the driver started.

Environment:
  LCI_BIN       the build under test (build "1")                      required
  LCI_BIN_NEXT  a newer build (build "2"), for the upgrade actions     optional
  LCI_MODELS_WORK  where roots and the runtime dir go (short path)     default: a temp dir
"""
from __future__ import annotations

import http.client
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

PROTOCOL = 1
IDLE_TIMEOUT_SEC = 4          # the lifecycle root's server { idle_timeout_sec }
INDEX_DELAY_MS = 3000         # holds `serve`'s index back so Indexing is observable
SETTLE_DEADLINE_SEC = 10.0    # how long the watched root may take to apply a change
CMD_TIMEOUT_SEC = 120


def log(*args):
    print("lci-driver:", *args, file=sys.stderr, flush=True)


class UnixHTTPConnection(http.client.HTTPConnection):
    def __init__(self, path, timeout=30):
        super().__init__("localhost", timeout=timeout)
        self.unix_path = path

    def connect(self):
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(self.timeout)
        s.connect(self.unix_path)
        self.sock = s


def http_call(address, method, path, body=None, timeout=30):
    """One request to a server's socket; returns (status, parsed JSON or None)."""
    conn = UnixHTTPConnection(address, timeout=timeout)
    try:
        payload = None if body is None else json.dumps(body)
        headers = {"Content-Type": "application/json"} if payload is not None else {}
        conn.request(method, path, body=payload, headers=headers)
        resp = conn.getresponse()
        raw = resp.read()
        try:
            return resp.status, json.loads(raw) if raw else None
        except ValueError:
            return resp.status, None
    finally:
        conn.close()


class Lci:
    """The lci CLI and socket API, for one private runtime dir."""

    def __init__(self, work):
        self.runtime = os.path.join(work, "rt")
        os.makedirs(self.runtime, mode=0o700, exist_ok=True)
        os.chmod(self.runtime, 0o700)
        self.bins = {"1": os.environ["LCI_BIN"]}
        if os.environ.get("LCI_BIN_NEXT"):
            self.bins["2"] = os.environ["LCI_BIN_NEXT"]
        self.versions = {b: self.version_of(p) for b, p in self.bins.items()}
        if len(set(self.versions.values())) != len(self.versions):
            raise RuntimeError(f"the two builds report the same version: {self.versions}")

    def env(self, extra=None):
        e = dict(os.environ)
        e["XDG_RUNTIME_DIR"] = self.runtime
        e.pop("LCI_DEBUG_INDEX_DELAY_MS", None)
        if extra:
            e.update(extra)
        return e

    def run(self, build, args, cwd=None, extra_env=None, timeout=CMD_TIMEOUT_SEC):
        p = subprocess.run([self.bins[build], *args], cwd=cwd, env=self.env(extra_env),
                           capture_output=True, text=True, timeout=timeout,
                           stdin=subprocess.DEVNULL)
        return p.returncode, p.stdout, p.stderr

    def version_of(self, path):
        p = subprocess.run([path, "--version"], capture_output=True, text=True, timeout=30)
        return p.stdout.strip()

    def servers(self):
        code, out, err = self.run("1", ["servers", "--json"])
        if code != 0:
            raise RuntimeError(f"lci servers failed: {err.strip()}")
        return json.loads(out or "[]")

    def server_for(self, root):
        want = os.path.realpath(root)
        for s in self.servers():
            if s.get("root") and os.path.realpath(s["root"]) == want:
                return s
        return None

    def status(self, root):
        code, out, err = self.run("1", ["status", "--json", "-r", root])
        if code != 0:
            return {"status": "error", "error": err.strip()}
        return json.loads(out)

    def ping(self, address):
        try:
            status, body = http_call(address, "GET", "/ping", timeout=5)
        except OSError:
            return None
        return body if status == 200 else None

    def search(self, address, pattern):
        """Paths and matched lines a /search returns; None when the server cannot answer."""
        try:
            status, body = http_call(address, "POST", "/search",
                                     {"pattern": pattern, "max_results": 1000}, timeout=30)
        except OSError:
            return None
        if status != 200 or body is None:
            return None
        hits = []
        for r in body.get("results", []):
            lines = " ".join(r.get("context", {}).get("lines", []) or [])
            hits.append((r.get("path", ""), r.get("match", "") + " " + lines))
        return hits

    def clear_logs(self):
        d = os.path.join(self.runtime, "lci")
        for n in os.listdir(d) if os.path.isdir(d) else []:
            if n.endswith(".log"):
                os.remove(os.path.join(d, n))

    def daemon_logs(self):
        d = os.path.join(self.runtime, "lci")
        text = []
        for n in sorted(os.listdir(d)) if os.path.isdir(d) else []:
            if n.endswith(".log"):
                with open(os.path.join(d, n), errors="replace") as f:
                    text.append(f"[{n}] " + f.read()[-1500:])
        return "\n".join(text)

    def daemon_log_artifacts(self):
        """Copies of the daemon logs, kept past the reset that clears the runtime dir."""
        out = []
        d = os.path.join(self.runtime, "lci")
        keep = os.environ.get("LCI_MODELS_ARTIFACTS")
        if not keep or not os.path.isdir(d):
            return out
        os.makedirs(keep, exist_ok=True)
        for n in os.listdir(d):
            if n.endswith(".log"):
                dst = os.path.join(keep, f"{int(time.time() * 1000)}-{n}")
                shutil.copyfile(os.path.join(d, n), dst)
                out.append({"kind": "log", "path": dst, "note": "the root's daemon log"})
        return out

    def own_address(self, root):
        """The socket every CLI command for this root dials (<runtime>/lci/lci-<uid>-<hash>.sock),
        found the way the HTTP API docs say to: list the runtime dir and ask each socket's
        /ping which root it serves."""
        d = os.path.join(self.runtime, "lci")
        want = os.path.realpath(root)
        try:
            names = sorted(os.listdir(d))
        except OSError:
            return None
        for n in names:
            if not n.endswith(".sock"):
                continue
            p = os.path.join(d, n)
            ping = self.ping(p)
            if ping and os.path.realpath(ping.get("root", "")) == want:
                return p
        return None

    def orphans(self, root):
        """lci server processes for this root that no socket reaches. No public surface can
        show them (that is the defect when there are any), so they are found by command line,
        among the driver's own processes only. Used to name a state the model does not have,
        never to make an observation pass, and to clean up."""
        want = os.path.realpath(root)
        found = []
        for pid in os.listdir("/proc"):
            if not pid.isdigit():
                continue
            try:
                with open(f"/proc/{pid}/cmdline", "rb") as f:
                    argv = f.read().split(b"\0")
                with open(f"/proc/{pid}/environ", "rb") as f:
                    env = f.read()
            except OSError:
                continue
            args = [a.decode(errors="replace") for a in argv if a]
            if "server" in args and "--root" in args and \
                    f"XDG_RUNTIME_DIR={self.runtime}".encode() in env:
                i = args.index("--root")
                if i + 1 < len(args) and os.path.realpath(args[i + 1]) == want:
                    found.append(int(pid))
        return found

    def stop_all(self):
        """Stops every server this driver started (its private registry only)."""
        try:
            self.run("1", ["shutdown", "--all"], timeout=30)
        except Exception as e:  # noqa: BLE001 - cleanup must not raise
            log("shutdown --all:", e)
        try:
            for s in self.servers():
                kill_pid(s.get("pid"))
        except Exception as e:  # noqa: BLE001
            log("cleanup:", e)
        # A server whose socket was unlinked under it is in no registry; stop it by pid.
        for pid in self.orphans_any():
            kill_pid(pid)

    def orphans_any(self):
        found = []
        for pid in os.listdir("/proc"):
            if not pid.isdigit():
                continue
            try:
                with open(f"/proc/{pid}/environ", "rb") as f:
                    if f"XDG_RUNTIME_DIR={self.runtime}".encode() not in f.read():
                        continue
                with open(f"/proc/{pid}/cmdline", "rb") as f:
                    args = f.read().split(b"\0")
            except OSError:
                continue
            if b"server" in args and int(pid) != os.getpid():
                found.append(int(pid))
        return found


def kill_pid(pid, sig=signal.SIGKILL, wait=10.0):
    if not pid:
        return
    try:
        os.kill(pid, sig)
    except ProcessLookupError:
        return
    deadline = time.monotonic() + wait
    while time.monotonic() < deadline:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return
        time.sleep(0.05)


def write_corpus(root, files=8):
    """A small Go corpus, enough for the indexer to have work and symbols."""
    os.makedirs(root, exist_ok=True)
    for i in range(files):
        with open(os.path.join(root, f"pkg{i}.go"), "w") as f:
            f.write(f"package corpus\n\n// Hello{i} greets.\nfunc Hello{i}() string {{\n"
                    f"\treturn \"hello {i}\"\n}}\n")


# -- lci-server-lifecycle ----------------------------------------------------------------------

class Lifecycle:
    """Bindings for models/statewalk/server-lifecycle.kdl."""

    def __init__(self, lci, work):
        self.lci = lci
        self.root = os.path.join(work, "lifecycle")

    def reset(self, fixture):
        if fixture != "stopped":
            return {"result": "unsupported", "message": f"no fixture {fixture}"}
        self.lci.stop_all()
        self.lci.clear_logs()
        shutil.rmtree(self.root, ignore_errors=True)
        write_corpus(self.root)
        with open(os.path.join(self.root, ".lci.kdl"), "w") as f:
            f.write(f"server {{\n    idle_timeout_sec {IDLE_TIMEOUT_SEC}\n}}\n")
        return {"result": "ok"}

    def perform(self, req):
        action = req["action"]
        if action in ("query1", "query2"):
            build = action[-1]
            if build not in self.lci.bins:
                return {"result": "unsupported", "message": "LCI_BIN_NEXT not set"}
            code, out, err = self.lci.run(build, ["search", "Hello1", "-r", self.root])
            if code == 0 and "Hello1" in out:
                return {"result": "done"}
            return {"result": "refused", "code": classify(err), "message": tail(err or out)}
        if action == "serve":
            code, out, err = self.lci.run(
                "1", ["server", "--daemon", "-r", self.root],
                extra_env={"LCI_DEBUG_INDEX_DELAY_MS": str(INDEX_DELAY_MS)})
            if code != 0:
                return {"result": "refused", "code": classify(err), "message": tail(err or out)}
            # Exit 0 is the command saying the server is starting. The daemon child reports a
            # refused start only in its log, so success is taken at the command's word; the
            # observation that follows says what really happened.
            if self.wait_listed(5.0):
                return {"result": "done", "message": tail(out)}
            # Started by the command's word, never listed: keep the server's own log, the only
            # place the daemon child reports why.
            return {"result": "done", "message": "not listed within 5 s; daemon log: "
                    + tail(self.lci.daemon_logs(), 800),
                    "artifacts": self.lci.daemon_log_artifacts()}
        if action == "shutdown":
            code, out, err = self.lci.run("1", ["shutdown", "-r", self.root])
            if code == 0:
                return {"result": "done"}
            return {"result": "refused", "code": classify(err), "message": tail(err or out)}
        if action == "indexed":
            # The environment finishing the build: wait for the product to say so.
            deadline = time.monotonic() + 60
            while time.monotonic() < deadline:
                if self.lci.status(self.root).get("ready") is True:
                    return {"result": "done"}
                time.sleep(0.1)
            return {"result": "fault", "message": "index not ready within 60 s"}
        if action == "crash":
            s = self.lci.server_for(self.root)
            if not s:
                return {"result": "fault", "message": "no listed server to kill"}
            kill_pid(s["pid"])
            return {"result": "done"}
        if action == "idle":
            time.sleep(IDLE_TIMEOUT_SEC + 3.0)
            return {"result": "done"}
        return {"result": "unsupported", "message": f"no binding for {action}"}

    def wait_listed(self, seconds):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if self.lci.server_for(self.root):
                return True
            time.sleep(0.05)
        return False

    def observe(self, req):
        """The state from the documented HTTP API (GET /ping, GET /status) on the address
        `lci servers` lists, cross-checked with the root's own socket address that every CLI
        command uses. `lci status` is not used here: it fails while the server indexes
        (exit 1, HTTP 503 from /stats), which repro/status_fails_while_indexing.py covers."""
        listed = self.lci.server_for(self.root)
        own = self.lci.own_address(self.root)
        own_ping = self.lci.ping(own) if own else None
        if not listed and own_ping is None:
            orphans = self.lci.orphans(self.root)
            if orphans:
                return {"result": "ok", "state": f"Orphaned(pids={orphans})"}
            return {"result": "ok", "state": "Stopped"}
        if not listed or own_ping is None:
            return {"result": "ok",
                    "state": f"Inconsistent(listed={bool(listed)}, socket_answers={own_ping is not None})"}
        version = own_ping.get("version") or ""
        build = next((b for b, v in self.lci.versions.items() if version and v.endswith(version)), "?")
        try:
            code, st = http_call(listed["address"], "GET", "/status", timeout=10)
        except OSError:
            code, st = 0, None
        if code != 200 or st is None:
            return {"result": "ok", "state": f"NoStatus(http={code})"}
        return {"result": "ok", "state": f"{'Ready' if st.get('ready') else 'Indexing'}{build}"}


def classify(err):
    """The refusal code a person reads in lci's message."""
    text = (err or "").lower()
    if "already serving" in text or "already running" in text or "is starting" in text:
        return "already_serving"
    if "no server is running" in text:
        return "no_server"
    if "not ready" in text or "503" in text:
        return "not_ready"
    return "error"


def tail(text, n=400):
    text = (text or "").strip()
    return text[-n:]


# -- lci-freshness-unwatched / lci-freshness-watched ---------------------------------------------

class Freshness:
    """Bindings for the two freshness models. One file per root; each write carries a new
    version marker, MARK<inst>v<n>, so a search tells which version the index holds."""

    def __init__(self, lci, work, watched):
        self.lci = lci
        self.watched = watched
        self.root = os.path.join(work, "watched" if watched else "unwatched")
        self.version = 0
        self.on_disk = None      # version on disk, None when absent
        self.inst = None

    def path(self):
        return os.path.join(self.root, f"{self.inst}.go")

    def marker(self, v):
        return f"MARK{self.inst}v{v}"

    def reset(self, fixture):
        if fixture != "root-ready":
            return {"result": "unsupported", "message": f"no fixture {fixture}"}
        self.lci.stop_all()
        shutil.rmtree(self.root, ignore_errors=True)
        write_corpus(self.root)
        if not self.watched:
            with open(os.path.join(self.root, ".lci.kdl"), "w") as f:
                f.write("index {\n    watch_mode false\n}\n")
        self.version = 0
        self.on_disk = None
        code, out, err = self.lci.run("1", ["search", "Hello1", "-r", self.root])
        if code != 0:
            return {"result": "fault", "message": "server did not start: " + tail(err)}
        return {"result": "ok"}

    def address(self):
        s = self.lci.server_for(self.root)
        return s["address"] if s else None

    def indexed_versions(self):
        addr = self.address()
        if addr is None:
            return None
        hits = self.lci.search(addr, f"MARK{self.inst}v")
        if hits is None:
            return None
        found = set()
        rx = re.compile(re.escape(f"MARK{self.inst}v") + r"(\d+)")
        for _path, text in hits:
            found.update(int(m) for m in rx.findall(text))
        return found

    def state(self):
        idx = self.indexed_versions()
        if idx is None:
            return "NoServer"
        if self.on_disk is None:
            return "Ghost" if idx else "Absent"
        if not idx:
            return "Unseen"
        if idx == {self.on_disk}:
            return "Current"
        if len(idx) == 1:
            return "Stale"
        return f"Torn({sorted(idx)})"

    def write(self):
        self.version += 1
        with open(self.path(), "w") as f:
            f.write(f"package corpus\n\n// {self.marker(self.version)} is version "
                    f"{self.version}.\nfunc {self.marker(self.version)}() int {{ return "
                    f"{self.version} }}\n")
        self.on_disk = self.version

    def perform(self, req):
        self.inst = req["instance"]
        action = req["action"]
        exists = self.on_disk is not None
        if action == "create":
            if exists:
                return {"result": "unsupported", "message": "the file exists"}
            self.write()
        elif action == "edit":
            if not exists:
                return {"result": "unsupported", "message": "no file to edit"}
            self.write()
        elif action == "delete":
            if not exists:
                return {"result": "unsupported", "message": "no file to delete"}
            os.remove(self.path())
            self.on_disk = None
        elif action == "reindex":
            addr = self.address()
            if addr is None:
                return {"result": "fault", "message": "no server for the root"}
            status, body = http_call(addr, "POST", "/reindex", {}, timeout=60)
            if status != 200:
                return {"result": "refused", "code": f"http_{status}", "message": str(body)}
            # /reindex answers before the run commits; wait for the product to say it is done.
            if not self.wait_ready(60):
                return {"result": "fault", "message": "reindex did not finish within 60 s"}
        elif action == "restart":
            code, out, err = self.lci.run("1", ["shutdown", "-r", self.root])
            if code != 0:
                return {"result": "refused", "code": classify(err), "message": tail(err)}
            code, out, err = self.lci.run("1", ["search", "Hello1", "-r", self.root])
            if code != 0:
                return {"result": "fault", "message": "restart query failed: " + tail(err)}
        else:
            return {"result": "unsupported", "message": f"no binding for {action}"}
        if self.watched:
            self.settle()
        return {"result": "done"}

    def wait_ready(self, seconds):
        deadline = time.monotonic() + seconds
        time.sleep(0.2)
        while time.monotonic() < deadline:
            st = self.lci.status(self.root)
            if st.get("ready") is True:
                addr = self.address()
                code, body = http_call(addr, "GET", "/status") if addr else (0, None)
                if code == 200 and body and not body.get("indexing_active", False):
                    return True
            time.sleep(0.1)
        return False

    def settle(self):
        """Watch mode: give the watcher until the deadline to reach the disk's state. lci
        exposes no change event, so this re-reads the index until it agrees or time is up."""
        deadline = time.monotonic() + SETTLE_DEADLINE_SEC
        while time.monotonic() < deadline:
            if self.state() in ("Current", "Absent"):
                return
            time.sleep(0.1)

    def observe(self, req):
        self.inst = req["instance"]
        return {"result": "ok", "state": self.state()}


# -- lci-worktree-lifecycle ----------------------------------------------------------------------

class Worktrees:
    """Bindings for models/statewalk/worktree-lifecycle.kdl. One file, mark.go, differs between
    the worktrees; every save gives it a marker that no other version of it ever had."""

    COMMITTED = "MARKcommitted"

    def __init__(self, lci, work):
        self.lci = lci
        self.base = os.path.join(work, "worktrees")
        self.saves = 0

    def root(self, name):
        return os.path.join(self.base, name)

    def git(self, *args):
        subprocess.run(["git", "-C", self.root("main"), "-c", "user.name=t", "-c",
                        "user.email=t@example.invalid", *args],
                       check=True, capture_output=True, text=True, timeout=60)

    def write(self, name, marker):
        with open(os.path.join(self.root(name), "mark.go"), "w") as f:
            f.write(f"package corpus\n\nfunc {marker}() {{}}\n")

    def on_disk(self, name):
        with open(os.path.join(self.root(name), "mark.go")) as f:
            return set(re.findall(r"MARK\w+", f.read()))

    def reset(self, fixture):
        if fixture != "one-worktree":
            return {"result": "unsupported", "message": f"no fixture {fixture}"}
        self.lci.stop_all()
        shutil.rmtree(self.base, ignore_errors=True)
        write_corpus(self.root("main"))
        self.write("main", self.COMMITTED)
        self.git("init", "-q")
        self.git("add", ".")
        self.git("commit", "-q", "-m", "corpus")
        return {"result": "ok"}

    def perform(self, req):
        action, name = req["action"], req["instance"]
        if action.startswith("query-"):
            code, out, err = self.lci.run("1", ["search", "Hello1", "-r", self.root(name)])
            if code != 0 or "Hello1" not in out:
                return {"result": "refused", "code": classify(err), "message": tail(err or out)}
        elif action.startswith("edit-"):
            self.saves += 1
            self.write(name, f"MARK{name}{self.saves}")
        elif action == "checkout":
            subprocess.run(["git", "-C", self.root(name), "checkout", "-q", "--", "mark.go"],
                           check=True, capture_output=True, timeout=60)
        elif action == "add":
            self.git("worktree", "add", "-q", "--detach", self.root(name))
        elif action == "remove":
            self.git("worktree", "remove", "--force", self.root(name))
        elif action.startswith("shutdown-"):
            force = ["--force"] if name == "linked" else []
            code, out, err = self.lci.run("1", ["shutdown", *force, "-r", self.root(name)])
            if code != 0:
                return {"result": "refused", "code": classify(err), "message": tail(err or out)}
        elif action.startswith("crash-"):
            s = self.lci.server_for(self.root(name))
            if not s:
                return {"result": "fault", "message": "no listed server to kill"}
            kill_pid(s["pid"])
        else:
            return {"result": "unsupported", "message": f"no binding for {action}"}
        return {"result": "done"}

    def state(self, name):
        listed = self.lci.server_for(self.root(name))
        exists = os.path.isdir(self.root(name))
        if not listed:
            return "Idle" if exists else "Absent"
        if not exists:
            return "ServedWithoutFiles"
        other = self.lci.server_for(self.root("linked" if name == "main" else "main"))
        if other and other["pid"] != listed["pid"]:
            return "ServedByAnotherProcess"
        hits = self.lci.search(listed["address"], "MARK")
        if hits is None:
            return "NoAnswer"
        found = {m for _path, text in hits for m in re.findall(r"MARK\w+", text)}
        if found == self.on_disk(name):
            return "Served"
        return f"Wrong(found={sorted(found)})"

    def observe(self, req):
        """lci exposes no change event, so an edit or a removal gets until the deadline to show."""
        deadline = time.monotonic() + SETTLE_DEADLINE_SEC
        while True:
            state = self.state(req["instance"])
            if state in ("Absent", "Idle", "Served") or time.monotonic() > deadline:
                return {"result": "ok", "state": state}
            time.sleep(0.1)


# -- shutdown-right-root ------------------------------------------------------------------------

class RightRoot:
    """Bindings for models/races/shutdown-right-root.kdl: `lci shutdown` for the root `ours`,
    with real servers. Each state is read from what answers and what still runs, never from the
    action asked for, so a command that stops the wrong server shows as another state.

    Two things a test cannot wait for are arranged with links, as the public contract in
    models/README.md says: the address of `ours` leads to the neighbour's server (in the wild
    their hashes collide), and the server of `ours` sits on another address (its root resolved
    differently when it was started)."""

    def __init__(self, lci, work):
        self.lci = lci
        self.ours = os.path.join(work, "ours")
        self.neighbour = os.path.join(work, "neighbour")
        # A server started with another runtime dir binds an address there.
        self.elsewhere = os.path.join(work, "rt2")
        self.address = None      # derived from `ours`
        self.taken_by = None     # who was put on the address: "Ours" or "Neighbours"
        self.command = "Typed"

    def reset(self, fixture):
        if fixture != "two-roots-one-address":
            return {"result": "unsupported", "message": f"no fixture {fixture}"}
        self.stop_elsewhere()
        self.lci.stop_all()
        if self.address and os.path.lexists(self.address):
            os.unlink(self.address)
        for root in (self.ours, self.neighbour):
            shutil.rmtree(root, ignore_errors=True)
            write_corpus(root)
        shutil.rmtree(self.elsewhere, ignore_errors=True)
        os.makedirs(self.elsewhere, mode=0o700)
        self.taken_by = None
        self.command = "Typed"
        return {"result": "ok"}

    def start(self, root, extra_env=None):
        code, out, err = self.lci.run("1", ["server", "--daemon", "--json", "-r", root],
                                      extra_env=extra_env)
        if code != 0:
            raise RuntimeError(f"no server for {root}: {tail(err or out)}")
        return json.loads(out)

    def stop_elsewhere(self):
        if os.path.isdir(self.elsewhere):
            self.lci.run("1", ["shutdown", "--all"],
                         extra_env={"XDG_RUNTIME_DIR": self.elsewhere})

    def derived_address(self):
        """Where every command for `ours` looks first, learned from a server there."""
        if self.address is None:
            endpoint = self.start(self.ours)
            self.address = endpoint["address"]
            code, out, err = self.lci.run("1", ["shutdown", "-r", self.ours])
            if code != 0:
                raise RuntimeError(f"cannot learn the address: {tail(err or out)}")
        return self.address

    def register_elsewhere(self):
        """A server of `ours` on another address, which the registry names."""
        endpoint = self.start(self.ours, {"XDG_RUNTIME_DIR": self.elsewhere})
        there, here = (os.path.join(d, "lci") for d in (self.elsewhere, self.lci.runtime))
        for name in os.listdir(there):
            if name.endswith(".json"):
                shutil.copyfile(os.path.join(there, name), os.path.join(here, name))
        if self.lci.server_for(self.ours) is None:
            raise RuntimeError(f"the registry does not name {endpoint['address']}")
        return endpoint["address"]

    def perform(self, req):
        action = req["action"]
        address = self.derived_address()
        if action == "take-ours":
            if self.start(self.ours)["address"] != address:
                raise RuntimeError("the server of `ours` is on another address")
            self.taken_by = "Ours"
            return {"result": "done"}
        if action == "take-neighbours":
            os.symlink(self.start(self.neighbour)["address"], address)
            self.taken_by = "Neighbours"
            return {"result": "done"}
        if action not in ("stop-there", "stop-registered", "say-none"):
            return {"result": "unsupported", "message": f"no binding for {action}"}

        registered = self.register_elsewhere() if action == "stop-registered" else None
        code, out, err = self.lci.run("1", ["shutdown", "-r", self.ours])
        said = tail(err or out)
        if code != 0:
            self.command = "SaidNone" if "no server is running" in err else f"Failed({said})"
        elif registered and self.lci.ping(registered) is None:
            self.command = "StoppedRegistered"
        elif not self.lci.ping(address):
            self.command = "StoppedThere"
        else:
            self.command = "StoppedNothing"
        return {"result": "done", "message": said}

    def serves(self, address, root):
        ping = self.lci.ping(address)
        return bool(ping) and os.path.realpath(ping.get("root", "")) == os.path.realpath(root)

    def observe(self, req):
        if req["instance"] == "command":
            return {"result": "ok", "state": self.command}
        address = self.derived_address()
        if self.serves(address, self.ours):
            state = "Ours"
        elif self.serves(address, self.neighbour):
            state = "Neighbours"
        else:
            state = {None: "Free", "Ours": "Vacated", "Neighbours": "NeighbourStopped"}[self.taken_by]
        return {"result": "ok", "state": state}

    def close(self):
        self.stop_elsewhere()


# -- protocol loop ------------------------------------------------------------------------------

def main():
    # A stopped run (tman kill, statewalk's deadline) still stops the servers it started.
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    work = os.environ.get("LCI_MODELS_WORK") or tempfile.mkdtemp(prefix="lcimb-", dir="/tmp")
    os.makedirs(work, exist_ok=True)
    lci = None
    model = None
    try:
        for line in sys.stdin:
            line = line.strip()
            if not line:
                continue
            req = json.loads(line)
            rid, op = req.get("id"), req.get("op")
            try:
                if op == "hello":
                    lci = lci or Lci(work)
                    name = req.get("model")
                    if name == "lci-server-lifecycle":
                        model = Lifecycle(lci, work)
                    elif name == "lci-freshness-unwatched":
                        model = Freshness(lci, work, watched=False)
                    elif name == "lci-freshness-watched":
                        model = Freshness(lci, work, watched=True)
                    elif name == "lci-worktree-lifecycle":
                        model = Worktrees(lci, work)
                    elif name == "shutdown-right-root":
                        model = RightRoot(lci, work)
                    else:
                        reply = {"result": "fault", "message": f"no bindings for model {name}"}
                        send(rid, reply)
                        continue
                    reply = {"result": "ok", "driver": "lci-driver", "adapters": ["cli"],
                             "capabilities": []}
                elif op == "reset":
                    reply = model.reset(req.get("fixture"))
                elif op in ("perform", "advance"):
                    reply = model.perform(req)
                elif op == "observe":
                    reply = model.observe(req)
                elif op == "bye":
                    send(rid, {"result": "ok"})
                    break
                else:
                    reply = {"result": "fault", "message": f"unknown op {op}"}
            except Exception as e:  # noqa: BLE001 - a driver error is a fault, never a verdict
                reply = {"result": "fault", "message": f"{type(e).__name__}: {e}"}
            send(rid, reply)
    finally:
        if hasattr(model, "close"):
            model.close()
        if lci is not None:
            lci.stop_all()
        if not os.environ.get("LCI_MODELS_WORK"):
            shutil.rmtree(work, ignore_errors=True)


def send(rid, reply):
    reply = dict(reply)
    reply["id"] = rid
    sys.stdout.write(json.dumps(reply) + "\n")
    sys.stdout.flush()


if __name__ == "__main__":
    main()
