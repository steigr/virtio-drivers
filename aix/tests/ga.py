#!/usr/bin/env python3
"""A small QEMU guest agent client, for the AIX test guest's agent (dompteur's,
on the second vty): commands, and files in and out.

  ga.py SOCK exec 'shell command' [timeout]
  ga.py SOCK put LOCAL... REMOTE        (REMOTE ending in / is a directory)
  ga.py SOCK get REMOTE LOCAL
  ga.py SOCK wait [timeout]

The agent's socket takes one client at a time, so a test that needs a command
running in the background uses start() and wait() on its one connection.  No
line to the agent may be longer than 4 KB (AIX's console driver), which is why
files go in 2 KB pieces.
"""
import base64, json, random, socket, sys, time


class Agent:
    def __init__(self, path, timeout=10):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(timeout)
        self.s.connect(path)
        self.buf = b""
        self.sync()

    def _line(self, deadline):
        while b"\n" not in self.buf:
            if time.time() > deadline:
                raise TimeoutError("agent")
            try:
                d = self.s.recv(65536)
            except socket.timeout:
                continue
            if not d:
                raise EOFError("agent closed")
            self.buf += d
        line, self.buf = self.buf.split(b"\n", 1)
        return line

    def sync(self):
        n = random.randint(1, 1 << 30)
        self.s.sendall(b"\xff" + json.dumps({"execute": "guest-sync-delimited", "arguments": {"id": n}}).encode() + b"\n")
        deadline = time.time() + 15
        while True:
            line = self._line(deadline).lstrip(b"\xff").strip()
            if not line:
                continue
            try:
                r = json.loads(line)
            except ValueError:
                continue
            if r.get("return") == n:
                return

    def call(self, cmd, args=None, timeout=60):
        m = {"execute": cmd}
        if args is not None:
            m["arguments"] = args
        data = json.dumps(m).encode() + b"\n"
        assert len(data) < 4000, "line too long for the AIX console driver"
        self.s.sendall(data)
        deadline = time.time() + timeout
        while True:
            line = self._line(deadline).lstrip(b"\xff").strip()
            if not line:
                continue
            r = json.loads(line)
            if "error" in r:
                raise RuntimeError(r["error"])
            if "return" in r:
                return r["return"]

    def start(self, cmd):
        """Start a shell command; returns its pid for wait()."""
        return self.call("guest-exec", {"path": "/bin/sh", "arg": ["-c", cmd], "capture-output": True})["pid"]

    def run(self, cmd, timeout=300):
        return self.wait(self.start(cmd), timeout, cmd)

    def wait(self, pid, timeout=300, what="command"):
        """(exit status, stdout, stderr) of what start() began."""
        deadline = time.time() + timeout
        while True:
            st = self.call("guest-exec-status", {"pid": pid})
            if st.get("exited"):
                out = base64.b64decode(st.get("out-data", "")).decode(errors="replace")
                err = base64.b64decode(st.get("err-data", "")).decode(errors="replace")
                return st.get("exitcode", -1), out, err
            if time.time() > deadline:
                raise TimeoutError(what)
            time.sleep(0.3)

    def put(self, local, remote):
        h = self.call("guest-file-open", {"path": remote, "mode": "w"})
        with open(local, "rb") as f:
            while True:
                chunk = f.read(2048)
                if not chunk:
                    break
                self.call("guest-file-write", {"handle": h, "buf-b64": base64.b64encode(chunk).decode()})
        self.call("guest-file-close", {"handle": h})

    def get(self, remote, local):
        h = self.call("guest-file-open", {"path": remote, "mode": "r"})
        with open(local, "wb") as f:
            while True:
                r = self.call("guest-file-read", {"handle": h, "count": 2048})
                f.write(base64.b64decode(r.get("buf-b64", "")))
                if r.get("eof") or r.get("count", 0) == 0:
                    break
        self.call("guest-file-close", {"handle": h})


def main():
    sock, op = sys.argv[1], sys.argv[2]
    if op == "wait":
        limit = time.time() + float(sys.argv[3] if len(sys.argv) > 3 else 600)
        while time.time() < limit:
            try:
                Agent(sock, timeout=5).call("guest-ping", timeout=5)
                print("agent up")
                return 0
            except Exception:
                time.sleep(5)
        print("agent never answered")
        return 1
    a = Agent(sock)
    if op == "exec":
        rc, out, err = a.run(sys.argv[3], float(sys.argv[4]) if len(sys.argv) > 4 else 300)
        sys.stdout.write(out)
        sys.stderr.write(err)
        return rc
    if op == "put":
        for local in sys.argv[3:-1]:
            remote = sys.argv[-1]
            if remote.endswith("/"):
                remote += local.rsplit("/", 1)[-1]
            a.put(local, remote)
        return 0
    if op == "get":
        a.get(sys.argv[3], sys.argv[4])
        return 0
    return 2


if __name__ == "__main__":
    sys.exit(main())
