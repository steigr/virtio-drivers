#!/usr/bin/env python3
"""End-to-end test of the AIX virtio_serial driver: runs on the host against a
guest started with aix/tests/boot-aix.sh, drives it through its guest agent and
plays the host ends of the ports itself.

    aix/virtio_serial/tests/run_tests.py WORKDIR [--bytes N] [--quick]

WORKDIR is boot-aix.sh's work directory, which holds agent.sock and the ports'
sockets.  The run copies aix/ into the guest, builds and installs the driver,
configures it with cfgmgr, tests it with interrupts and polled, and leaves the
adapter Defined.  --quick skips the copy and build.
"""
import argparse
import os
import socket
import subprocess
import sys
import tarfile
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
AIX = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(AIX, "tests"))
import ga  # noqa: E402

VSTEST = "/tmp/vstest"
AGENT = "/dev/virtio-ports/org.test.0"
UNWIRED = "/dev/virtio-ports/org.test.1"
CONSOLE = "/dev/vser0p0"

agent = None
results = []


def guest(cmd, timeout=300):
    """Run a shell command in the guest; returns (exit status, output)."""
    rc, out, err = agent.run(cmd, timeout)
    return rc, out + err


class GuestJob:
    """A guest command running while the host side does its part.  The agent
    takes one client, so this is the same connection: start now, wait later."""

    def __init__(self, cmd, timeout=300):
        self.cmd, self.timeout = cmd, timeout
        self.pid = agent.start(cmd)

    def finish(self):
        try:
            rc, out, err = agent.wait(self.pid, self.timeout, self.cmd)
            return rc, out + err
        except Exception as e:  # reported as the job's result
            return 125, repr(e)


def check(name, ok, detail=""):
    results.append((name, ok))
    print(f"{'PASS' if ok else 'FAIL'}  {name}" + (f"\n      {detail}" if detail and not ok else ""))
    sys.stdout.flush()


def connect(path, guest_path=None):
    """The host end of a port.

    QEMU notices that a host end went away only while the guest has the port
    open, since only then does it read the socket; until it notices, it takes no
    new client.  So a refused connection gets the guest to open the port, which
    lets QEMU see the hang-up, and is tried again.
    """
    for attempt in range(3):
        for _ in range(10):
            s = socket.socket(socket.AF_UNIX)
            s.settimeout(120)
            try:
                s.connect(path)
                return s
            except ConnectionRefusedError:
                s.close()
                time.sleep(0.2)
        if guest_path is not None:
            let_go(guest_path)
    raise ConnectionRefusedError(path)


def let_go(guest_path):
    """Hold the port open in the guest for a moment, so that QEMU reads its
    socket and sees a host end that has gone.  Not a read to end of file: QEMU
    sends no close for a console port, and that read would never end."""
    guest(f"{VSTEST} eof {guest_path} >/dev/null 2>&1 & sleep 3; kill $! 2>/dev/null; wait", timeout=60)


def recv_exact(s, n):
    data = b""
    while len(data) < n:
        chunk = s.recv(min(65536, n - len(data)))
        if not chunk:
            break
        data += chunk
    return data


def push_tree():
    """aix/ into the guest at /tmp/src/aix."""
    with tempfile.NamedTemporaryFile(suffix=".tar", delete=False) as f:
        tar = f.name
    with tarfile.open(tar, "w") as t:
        t.add(AIX, arcname="aix", filter=lambda i: None if "/." in i.name else i)
    agent.put(tar, "/tmp/aix.tar")
    os.unlink(tar)
    rc, out = guest("rm -rf /tmp/src && mkdir -p /tmp/src && cd /tmp/src && tar -xf /tmp/aix.tar")
    return rc == 0


def build():
    rc, out = guest("cd /tmp/src/aix/virtio_serial && make clean >/dev/null && make 2>&1 | tail -30"
                    f" && cp /tmp/virtio_serial.obj/vstest {VSTEST} && make install 2>&1 | tail -5", 900)
    check("build and install driver, methods, test program", rc == 0 and "rror" not in out, out)
    return rc == 0


def configure():
    rc, out = guest("cfgmgr -l pci0 2>&1; lsdev -l vser0; ls /dev/virtio-ports")
    ok = "vser0" in out and "Available" in out and "org.test.0" in out and "org.test.1" in out
    check("cfgmgr configures vser0, ports in /dev/virtio-ports", ok, out)
    return ok


def unconfigure(expect_gone=True):
    rc, out = guest("rmdev -l vser0; ls /dev/vser0p* 2>&1; genkex | grep virtioser")
    check("rmdev unconfigures vser0, special files and driver gone",
          "Defined" in out and "not found" in out and "virtioser" not in out, out)


def set_intr(level):
    rc, out = guest(f"rmdev -l vser0 && chdev -l vser0 -a intr_level={level} && mkdev -l vser0"
                    " && echo configured; tail -3 /tmp/kern.log 2>/dev/null; vmstat -i | grep virtioser")
    return "configured" in out, out


def test_info():
    _, out = guest(f"{VSTEST} info {CONSOLE}; {VSTEST} info {AGENT}; {VSTEST} info {UNWIRED}")
    check("console port: number and flag", "port=0 console=1" in out, out)
    check("named port: number and name", "port=1 console=0" in out and "name=org.test.0" in out, out)
    check("connected host end reported", "port=1 console=0 host_open=1" in out, out)
    check("unwired port reports no host", "port=2 console=0 host_open=0 name=org.test.1" in out, out)


def test_guest_to_host(sock):
    rc, out = guest(f"{VSTEST} send {AGENT} hello-from-aix")
    data = recv_exact(sock, len("hello-from-aix"))
    check("guest to host", rc == 0 and data == b"hello-from-aix", f"{out!r} {data!r}")


def test_host_to_guest(sock):
    job = GuestJob(f"{VSTEST} recv {AGENT} 14")
    time.sleep(3)  # bytes are held until the guest opens the port
    sock.sendall(b"hello-from-mac")
    rc, out = job.finish()
    check("host to guest", rc == 0 and "hello-from-mac" in out, out)


def test_console_port(workdir):
    s = connect(os.path.join(workdir, "vcon0.sock"), CONSOLE)
    time.sleep(1)
    rc, out = guest(f"{VSTEST} send {CONSOLE} on-port-zero")
    data = recv_exact(s, len("on-port-zero"))
    s.close()
    let_go(CONSOLE)
    check("port 0", rc == 0 and data == b"on-port-zero", f"{out!r} {data!r}")


def test_errors():
    rc, out = guest(f"{VSTEST} busy {AGENT}")
    check("second open is EBUSY", rc == 0 and "EBUSY" in out, out)
    rc, out = guest(f"{VSTEST} signal {AGENT}", timeout=60)
    check("a signal interrupts a blocked read", rc == 0 and "EINTR" in out, out)
    rc, out = guest(f"{VSTEST} nonblock {AGENT}")
    check("empty O_NONBLOCK read is EAGAIN", rc == 0 and "EAGAIN" in out, out)
    rc, out = guest(f"{VSTEST} eof {UNWIRED}", timeout=60)
    check("read on an unconnected host end is end of file", rc == 0 and "eof after 0" in out, out)


def test_eof_on_disconnect(s):
    """On the connection the tests have used all along: closing it while the
    guest reads is also what lets QEMU take the next client (see connect)."""
    job = GuestJob(f"{VSTEST} eof {AGENT}")
    time.sleep(3)
    s.sendall(b"abcde")
    time.sleep(1)
    s.close()
    rc, out = job.finish()
    check("host disconnect ends a blocked read", rc == 0 and "eof after 5 bytes" in out, out)


def test_echo(sock, nbytes, label):
    stop = threading.Event()

    def echo():
        sock.settimeout(1)
        while not stop.is_set():
            try:
                d = sock.recv(65536)
            except socket.timeout:
                continue
            if not d:
                break
            sock.sendall(d)

    t = threading.Thread(target=echo, daemon=True)
    t.start()
    started = time.time()
    rc, out = guest(f"{VSTEST} sum {AGENT} {nbytes}", timeout=900)
    took = time.time() - started
    stop.set()
    t.join(5)
    sock.settimeout(120)
    check(f"echo {nbytes} bytes both ways, verified, with poll(), {label}",
          rc == 0 and f"ok {nbytes} bytes" in out, out)
    print(f"      {nbytes} bytes each way in {took:.1f}s, {nbytes / took / 1024:.0f} KiB/s", flush=True)


def main():
    global agent
    ap = argparse.ArgumentParser()
    ap.add_argument("workdir")
    ap.add_argument("--bytes", type=int, default=1 << 22)
    ap.add_argument("--quick", action="store_true")
    a = ap.parse_args()
    workdir = os.path.abspath(a.workdir)
    agent_sock = os.path.join(workdir, "agent.sock")
    agent = ga.Agent(agent_sock)

    if not a.quick and (not push_tree() or not build()):
        return 1
    # As a run that stopped half way may have left it.
    guest(f"ps -ef | awk '/[v]stest/ {{print $2}}' | xargs kill 2>/dev/null; sleep 1;"
          " rmdev -l vser0 >/dev/null 2>&1;"
          " chdev -l vser0 -a intr_level=auto >/dev/null 2>&1")
    if not configure():
        return 1
    sock = connect(os.path.join(workdir, "vsp0.sock"), AGENT)
    time.sleep(1)
    test_info()
    test_guest_to_host(sock)
    test_host_to_guest(sock)
    test_console_port(workdir)
    test_errors()
    _, out = guest("vmstat -i | grep virtioser")
    before = int(out.split()[3]) if out.split() else 0
    test_echo(sock, a.bytes, "interrupts")
    _, out = guest("vmstat -i | grep virtioser")
    after = int(out.split()[3]) if out.split() else 0
    check("the echo ran on interrupts", after > before, f"{before} then {after}")
    test_eof_on_disconnect(sock)

    ok, out = set_intr("none")
    check("reconfigure without an interrupt", ok and "polling" in out, out)
    sock = connect(os.path.join(workdir, "vsp0.sock"), AGENT)
    time.sleep(1)
    test_echo(sock, a.bytes // 4, "polled")
    sock.close()
    let_go(AGENT)
    ok, out = set_intr("auto")
    check("reconfigure with the interrupt", ok, out)
    unconfigure()

    failed = [n for n, ok in results if not ok]
    print(f"\n{len(results) - len(failed)} of {len(results)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
