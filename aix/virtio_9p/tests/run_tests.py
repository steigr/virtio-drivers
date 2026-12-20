#!/usr/bin/env python3
"""End-to-end test of the AIX 9p filesystem: runs on the host against a guest
started with aix/tests/boot-aix.sh, drives it through its guest agent, and looks
at the share from this side too.

    aix/virtio_9p/tests/run_tests.py WORKDIR [--share DIR] [--mb N] [--quick] [--readonly]

WORKDIR is boot-aix.sh's work directory; the share is P9_SHARE (default
WORKDIR/share), whose contents are this test's to create and remove.  The run
copies aix/ into the guest, builds and installs the filesystem, configures v9p0
with cfgmgr, tests it, and leaves the adapter Defined.  --quick skips the copy
and build.  --readonly is for a guest booted with P9_READONLY=1.
"""
import argparse
import hashlib
import os
import shutil
import sys
import tarfile
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
AIX = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(AIX, "tests"))
import ga  # noqa: E402

MNT = "/mnt/9p"
OBJ = "/tmp/virtio_9p.obj"

agent = None
results = []


def guest(cmd, timeout=300):
    rc, out, err = agent.run(cmd, timeout)
    return rc, out + err


def check(name, ok, detail=""):
    results.append((name, ok))
    print(f"{'PASS' if ok else 'FAIL'}  {name}" + (f"\n      {detail}" if detail and not ok else ""))
    sys.stdout.flush()


def push_tree():
    with tempfile.NamedTemporaryFile(suffix=".tar", delete=False) as f:
        tar = f.name
    with tarfile.open(tar, "w") as t:
        t.add(AIX, arcname="aix", filter=lambda i: None if "/." in i.name else i)
    agent.put(tar, "/tmp/aix.tar")
    os.unlink(tar)
    rc, _ = guest("rm -rf /tmp/src && mkdir -p /tmp/src && cd /tmp/src && tar -xf /tmp/aix.tar")
    return rc == 0


def build():
    rc, out = guest("cd /tmp/src/aix/virtio_9p && make clean >/dev/null && make 2>&1 | tail -30"
                    " && gcc -maix32 -O2 -o /tmp/p9test.32 tests/p9test.c"
                    f" && cp {OBJ}/p9test /tmp/p9test.64 && make install 2>&1 | tail -5"
                    f" && mkdir -p {MNT}", 900)
    check("build and install filesystem, methods, mount_9p, test programs",
          rc == 0 and "rror" not in out, out)
    return rc == 0


def configure():
    rc, out = guest("cfgmgr -l pci0 2>&1; lsdev -l v9p0; grep '^9p ' /etc/vfs; genkex | grep virtio9p")
    ok = "Available" in out and "9p " in out and "virtio9p" in out
    check("cfgmgr configures v9p0 and registers the 9p type", ok, out)
    return ok


def unconfigure():
    rc, out = guest("rmdev -l v9p0; genkex | grep virtio9p")
    check("rmdev unconfigures v9p0 and unloads the filesystem",
          "Defined" in out and "virtio9p" not in out, out)


def mount(opts=""):
    o = f"-o {opts} " if opts else ""
    rc, out = guest(f"mount_9p {o}share {MNT} && mount | grep ' {MNT} '")
    check(f"mount {opts or 'rw'}", rc == 0 and MNT in out, out)
    return rc == 0


def umount():
    rc, out = guest(f"cd /; umount {MNT}; mount | grep -c ' {MNT} '")
    check("umount", "0" in out.split(), out)


def test_guest_program(bits):
    rc, out = guest(f"mkdir -p {MNT}/t; /tmp/p9test.{bits} all {MNT}/t; rm -rf {MNT}/t", timeout=600)
    bad = [line for line in out.splitlines() if line.startswith("FAIL")]
    check(f"file operations from a {bits}-bit program", rc == 0 and not bad and "0 failed" in out,
          "\n      ".join(bad) or out)


def test_readdir(bits, n):
    rc, out = guest(f"mkdir -p {MNT}/r; /tmp/p9test.{bits} readdir {MNT}/r {n}; rm -rf {MNT}/r", timeout=900)
    check(f"directory of {n} entries, {bits}-bit getdirent", rc == 0 and "FAIL" not in out, out)


def test_mmap_and_exec(share):
    for bits in ("64", "32"):
        rc, out = guest(f"mkdir -p {MNT}/u; /tmp/p9test.{bits} mmap {MNT}/u; rm -rf {MNT}/u", timeout=300)
        bad = [line for line in out.splitlines() if line.startswith("FAIL")]
        check(f"mmap from a {bits}-bit program: shared, written, private", rc == 0 and not bad
              and "0 failed" in out, "\n      ".join(bad) or out)
    with open(os.path.join(share, "hello.c"), "w") as f:
        f.write('#include <stdio.h>\nint main(void) { puts("ran from 9p"); return 0; }\n')
    rc, out = guest(f"gcc -o {MNT}/hello {MNT}/hello.c && {MNT}/hello; "
                    f"cp /usr/bin/ls {MNT}/ls && {MNT}/ls -d /; rm -f {MNT}/hello {MNT}/hello.c {MNT}/ls",
                    timeout=300)
    check("compile on the share and run the result", "ran from 9p" in out, out)
    check("a system program copied to the share runs", "/" in out.split(), out)


def test_host_to_guest(share):
    with open(os.path.join(share, "fromhost"), "w") as f:
        f.write("first\n")
    os.makedirs(os.path.join(share, "hostdir"), exist_ok=True)
    rc, out = guest(f"cat {MNT}/fromhost; ls {MNT}/hostdir | wc -l")
    check("guest sees a file the host made", "first" in out, out)
    with open(os.path.join(share, "fromhost"), "w") as f:
        f.write("second, and longer\n")
    rc, out = guest(f"cat {MNT}/fromhost")
    check("guest sees the host's rewrite", "second, and longer" in out and "first" not in out, out)
    with open(os.path.join(share, "hostdir", "new"), "w") as f:
        f.write("late")
    rc, out = guest(f"ls {MNT}/hostdir")
    check("a new file in a known directory", "new" in out, out)
    os.remove(os.path.join(share, "hostdir", "new"))
    rc, out = guest(f"ls {MNT}/hostdir | wc -l; cat {MNT}/hostdir/new")
    check("a file the host removed is gone", "No such file" in out or "cannot open" in out, out)
    os.rename(os.path.join(share, "fromhost"), os.path.join(share, "renamed"))
    rc, out = guest(f"cat {MNT}/renamed; ls {MNT}/fromhost")
    check("a file the host renamed", "second" in out and ("No such file" in out or "not found" in out), out)
    os.remove(os.path.join(share, "renamed"))
    shutil.rmtree(os.path.join(share, "hostdir"))


def test_guest_to_host(share):
    rc, out = guest(f"echo from-the-guest > {MNT}/g; chmod 640 {MNT}/g")
    p = os.path.join(share, "g")
    ok = rc == 0 and os.path.exists(p) and open(p).read() == "from-the-guest\n"
    check("host sees what the guest wrote", ok, out)
    check("host sees the guest's chmod", ok and (os.stat(p).st_mode & 0o777) == 0o640)
    rc, out = guest(f"ln -s g {MNT}/gl; mkdir {MNT}/gd; mv {MNT}/g {MNT}/gd/g2")
    check("host sees symlink, mkdir and rename", os.path.islink(os.path.join(share, "gl")) and
          os.path.exists(os.path.join(share, "gd", "g2")), out)
    rc, out = guest(f"rm -rf {MNT}/gd {MNT}/gl")
    check("rm -rf", not os.path.exists(os.path.join(share, "gd")) and
          not os.path.lexists(os.path.join(share, "gl")), out)


def test_special_names(share):
    weird = "a name with spaces & #marks"
    open(os.path.join(share, weird), "w").close()
    outside = os.path.join(os.path.dirname(os.path.abspath(share)), "9p-outside-the-share")
    with open(outside, "w") as f:
        f.write("HOST SECRET\n")
    os.symlink(outside, os.path.join(share, "outward"))
    os.symlink("../9p-outside-the-share", os.path.join(share, "outward2"))
    os.mkfifo(os.path.join(share, "fifo"))
    # A FIFO is AIX's own to open, as over NFS: a reader waits for a writer in
    # the guest, so this only looks at it.
    rc, out = guest(f"ls -l {MNT}/ | grep spaces; cat {MNT}/outward; cat {MNT}/outward2; "
                    f"ls -ld {MNT}/fifo")
    check("names with spaces", "#marks" in out, out)
    check("a host symlink out of the share does not leave it", "HOST SECRET" not in out, out)
    check("a host FIFO shows up as one", "prw" in out, out)
    for n in (weird, "outward", "outward2", "fifo"):
        os.remove(os.path.join(share, n))
    os.remove(outside)


def pattern_sha(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            d = f.read(1 << 20)
            if not d:
                return h.hexdigest()
            h.update(d)


def test_bulk(share, mb):
    started = time.time()
    rc, out = guest(f"/tmp/p9test.64 mkbig {MNT}/big {mb}", timeout=1800)
    took = time.time() - started
    check(f"guest writes {mb} MiB", rc == 0 and "written" in out, out)
    print(f"      {mb / took:.1f} MiB/s", flush=True)
    check("the file on the host is the right size", os.path.getsize(os.path.join(share, "big")) == mb << 20)
    host = pattern_sha(os.path.join(share, "big"))
    started = time.time()
    rc, out = guest(f"/tmp/p9test.64 ckbig {MNT}/big {mb}", timeout=1800)
    took = time.time() - started
    check("guest reads it back, verified", rc == 0 and "verified" in out, out)
    print(f"      {mb / took:.1f} MiB/s", flush=True)
    data = os.urandom(3 << 20)
    with open(os.path.join(share, "rnd"), "wb") as f:
        f.write(data)
    rc, out = guest(f"cksum {MNT}/rnd /dev/null | head -1")
    check("guest reads a file from the host", rc == 0 and out.split()[1] == str(len(data)), out)
    os.remove(os.path.join(share, "rnd"))
    rc, out = guest(f"cp {MNT}/big {MNT}/big2; cmp {MNT}/big {MNT}/big2 && echo same", timeout=1800)
    check("cp within the share", "same" in out, out)
    check("cp on the host agrees", pattern_sha(os.path.join(share, "big2")) == host)
    os.remove(os.path.join(share, "big"))
    os.remove(os.path.join(share, "big2"))


def test_build_from_share(share):
    dest = os.path.join(share, "src")
    shutil.rmtree(dest, ignore_errors=True)
    shutil.copytree(AIX, dest, ignore=shutil.ignore_patterns(".*"))
    rc, out = guest(f"cd {MNT}/src/virtio_serial && make OBJDIR=/tmp/fromshare.obj > /tmp/fs.log 2>&1;"
                    " echo rc=$?; tail -3 /tmp/fs.log; ls -l /tmp/fromshare.obj/virtioser", timeout=900)
    check("a build that reads its sources from the share", "rc=0" in out and "virtioser" in out, out)
    rc, out = guest(f"cd {MNT} && tar cf /tmp/s.tar src && mkdir tx && cd tx && tar xf /tmp/s.tar"
                    " && cd .. && diff -r src tx/src && echo identical", timeout=600)
    check("tar out and back", "identical" in out, out)
    rc, out = guest(f"rm -rf {MNT}/src {MNT}/tx /tmp/fromshare.obj", timeout=300)
    check("clean up the tree", not os.path.exists(dest), out)


def test_busy():
    guest(f"echo x > {MNT}/held")
    rc, out = guest(f"/tmp/p9test.64 hold {MNT}/held > /dev/null 2>&1 & sleep 2; cd /; umount {MNT}; "
                    f"mount | grep -c ' {MNT} '; rmdev -l v9p0; kill $!")
    check("umount of a busy filesystem refuses", "busy" in out.lower() and "1" in out.split(), out)
    check("and the device will not unconfigure under a mount", "Available" not in out or "busy" in out.lower(), out)
    time.sleep(1)
    guest(f"rm -f {MNT}/held")


def test_readonly_mount(share):
    with open(os.path.join(share, "ro"), "w") as f:
        f.write("readable\n")
    if not mount("ro"):
        return
    rc, out = guest(f"cat {MNT}/ro; echo x > {MNT}/ro; touch {MNT}/new; rm {MNT}/ro; mkdir {MNT}/d")
    check("a read-only mount reads", "readable" in out, out)
    check("a read-only mount refuses writes", open(os.path.join(share, "ro")).read() == "readable\n"
          and not os.path.exists(os.path.join(share, "new")) and not os.path.exists(os.path.join(share, "d")), out)
    check("and says why", "ead-only" in out, out)
    umount()
    os.remove(os.path.join(share, "ro"))


def test_aname(share):
    os.makedirs(os.path.join(share, "sub"), exist_ok=True)
    with open(os.path.join(share, "sub", "under"), "w") as f:
        f.write("under the aname\n")
    rc, out = guest(f"mount_9p -o aname=sub share {MNT} && cat {MNT}/under; ls -a {MNT}; cd /; umount {MNT}")
    check("mount a directory of the share with aname", "under the aname" in out, out)
    rc, out = guest(f"mount_9p -o aname=nonesuch share {MNT}; mount | grep -c ' {MNT} '")
    check("an aname that is not there fails", "0" in out.split(), out)
    rc, out = guest(f"mount_9p notthetag {MNT}; mount | grep -c ' {MNT} '")
    check("a tag that is not there fails", "0" in out.split(), out)
    shutil.rmtree(os.path.join(share, "sub"))


def main():
    global agent
    ap = argparse.ArgumentParser()
    ap.add_argument("workdir")
    ap.add_argument("--share")
    ap.add_argument("--mb", type=int, default=64)
    ap.add_argument("--quick", action="store_true", help="skip the copy and build")
    ap.add_argument("--readonly", action="store_true", help="the device itself is read-only")
    a = ap.parse_args()
    workdir = os.path.abspath(a.workdir)
    share = os.path.abspath(a.share or os.path.join(workdir, "share"))
    agent = ga.Agent(os.path.join(workdir, "agent.sock"))

    if os.listdir(share):
        print(f"{share} is not empty")
        return 2
    if not a.quick and (not push_tree() or not build()):
        return 1
    guest(f"umount {MNT} >/dev/null 2>&1; rmdev -l v9p0 >/dev/null 2>&1")
    if not configure():
        return 1
    if a.readonly:
        with open(os.path.join(share, "ro"), "w") as f:
            f.write("readable\n")
        mount()
        rc, out = guest(f"cat {MNT}/ro; echo x > {MNT}/ro; mkdir {MNT}/d")
        check("a read-only device reads", "readable" in out, out)
        check("a read-only device refuses writes", open(os.path.join(share, "ro")).read() == "readable\n"
              and not os.path.exists(os.path.join(share, "d")), out)
        umount()
        os.remove(os.path.join(share, "ro"))
    else:
        if not mount():
            return 1
        for bits in ("64", "32"):
            test_guest_program(bits)
        for bits in ("64", "32"):
            test_readdir(bits, 1500)
        test_guest_to_host(share)
        test_host_to_guest(share)
        test_special_names(share)
        test_mmap_and_exec(share)
        test_bulk(share, a.mb)
        if not a.quick:
            test_build_from_share(share)
        test_busy()
        umount()
        test_readonly_mount(share)
        test_aname(share)
    unconfigure()
    # Twice round: nothing the first configuration left behind may be in the way.
    if configure() and mount():
        rc, out = guest(f"echo again > {MNT}/again; cat {MNT}/again; rm {MNT}/again")
        check("after reconfiguring the adapter", "again" in out, out)
        umount()
        unconfigure()

    failed = [n for n, ok in results if not ok]
    print(f"\n{len(results) - len(failed)} of {len(results)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
