#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""raidkm: copy a native snapshot to another array, whole or as the changes
since an older one.

  raidkm-snap-send.py send /dev/md70 monday | ssh backup raidkm-snap-send.py receive /dev/md80
  raidkm-snap-send.py send --from monday /dev/md70 tuesday | ssh backup raidkm-snap-send.py receive /dev/md80
  raidkm-snap-send.py send --from monday --estimate /dev/md70 tuesday

Both arrays are made with --snapshots.  A copy-on-write moves a row the first
time it is written after a snapshot, so the array knows which rows differ
between two of its snapshots: the changes are found without reading the data
(from the members' reserve), and sent row by row.

The receiver writes them to the array itself and then takes a snapshot of the
same name there; it remembers which one it is a copy of (its "recv"
attribute).  A change set is taken only by an array that has the older
snapshot and was not written since, other than by a receive of the same set
that did not finish: that one is just sent again.  The array received into
must not be mounted; mount its snapshots.  A stream that ends early or is
damaged leaves no snapshot, and the older ones there as they were.

A whole snapshot goes without the rows never written, or discarded since: what
they read as is undefined, here and there.
"""
import argparse
import bisect
import collections
import concurrent.futures
import fcntl
import json
import mmap
import os
import struct
import sys
import time
import zlib

from raidkm_meta import Array, LAYOUT_DCL, LAYOUT_SNAP, Snaps, die, written_rows

MAGIC = b"RKSNAP1\n"
REC = struct.Struct("<BIQI")		# type, bytes, offset, crc32 of the data
DATA, ZERO, END = 1, 2, 3
WAYS = 8
BLKGETSIZE64 = 0x80081272


def size_of(fd):
    return struct.unpack("Q", fcntl.ioctl(fd, BLKGETSIZE64, bytes(8)))[0]


def snap_attr(a, ident, what):
    with open("/sys/block/%ss%d/rk_snap/%s" % (a.name, ident, what)) as f:
        return f.read().strip()


def open_array(dev):
    a = Array(dev)
    if not a.layout & LAYOUT_SNAP:
        die("%s has no native snapshots (mdadm --create ... --snapshots=<pct>)" % dev)
    if a.layout & LAYOUT_DCL:
        die("%s: declustered arrays are not supported yet" % dev)
    return a


def runs(rows, most):
    """sorted rows -> [first, count], at most @most long"""
    out = []
    for r in rows:
        if out and out[-1][0] + out[-1][1] == r and out[-1][1] < most:
            out[-1][1] += 1
        else:
            out.append([r, 1])
    return out


def human(n):
    for u in ("B", "KiB", "MiB", "GiB", "TiB"):
        if n < 1024 or u == "TiB":
            return "%.*f %s" % (0 if u == "B" else 1, n, u)
        n /= 1024


def send(o):
    a = open_array(o.md)
    out = sys.stdout.buffer
    if not o.estimate and out.isatty():
        die("the stream goes to stdout: redirect it, or pipe it to receive")
    sn = Snaps(a, (), True)
    slot = sn.slot(o.snapshot)
    ident = sn.snaps[slot][0]
    rb = sn.rs * 512
    # open: the snapshot cannot be destroyed meanwhile
    fd = os.open("%ss%d" % (a.dev, ident), os.O_RDONLY | os.O_DIRECT)
    size = size_of(fd)
    # what an older snapshot has does not change any more, but for a destroy
    sn = Snaps(a, (), True)
    base = None
    if o.since:
        rows = sn.changed(o.since, o.snapshot)
        base = sn.snaps[sn.slot(o.since)]
    else:
        written, (_, at) = written_rows(a), sn.reads(o.snapshot)
        rows = sorted({at(p) for p in set(range(sn.O)) | set(sn.rmap) if written(p)} - {None})
    rows = [r for r in rows if r * rb < size]
    print("%s %s%s: %d of %d rows, %s of %s" % (
        a.dev, "%s -> " % o.since if base else "", o.snapshot, len(rows), sn.O,
        human(len(rows) * rb), human(size)), file=sys.stderr)
    if o.estimate:
        return
    uuid = a.uuid()
    head = json.dumps({
        "size": size, "row": rb, "rows": runs(rows, 1 << 40),
        "id": "%s:%d" % (uuid, ident), "name": o.snapshot, "ctime": int(snap_attr(a, ident, "ctime")),
        "attrs": [x for x in snap_attr(a, ident, "attrs").split() if not x.startswith("recv=")],
        "base": base and {"id": "%s:%d" % (uuid, base[0]), "name": base[1]}}).encode()
    out.write(MAGIC + struct.pack("<II", len(head), zlib.crc32(head)) + head)

    def read(run):
        off, n = run[0] * rb, min(run[1] * rb, size - run[0] * rb)
        buf = mmap.mmap(-1, n)
        try:
            if os.preadv(fd, [buf], off) != n:
                raise OSError(5, "short read")
        except OSError as e:
            return off, None, "%s: rows %d-%d cannot be read: %s" % (o.snapshot, run[0], run[0] + run[1] - 1, e.strerror)
        return off, buf, None

    most = max(1, (4 << 20) // rb)
    t0, sent, last = time.monotonic(), 0, time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(WAYS) as ex:
        todo, q = iter(runs(rows, most)), collections.deque()
        while True:
            while len(q) < 2 * WAYS and (r := next(todo, None)):
                q.append(ex.submit(read, r))
            if not q:
                break
            off, buf, err = q.popleft().result()
            if err:
                for f in q:
                    f.cancel()
                die(err + " (raidkm-lost-files.py names the files); nothing usable was sent")
            if buf.find(b"\0") == 0 and buf[:] == bytes(len(buf)):
                out.write(REC.pack(ZERO, len(buf), off, 0))
            else:
                out.write(REC.pack(DATA, len(buf), off, zlib.crc32(buf)))
                out.write(buf)
            sent += len(buf)
            buf.close()
            if time.monotonic() - last > 10:
                last = time.monotonic()
                print("  %s, %s/s" % (human(sent), human(sent / (last - t0))), file=sys.stderr)
    out.write(REC.pack(END, 0, len(rows), 0))
    out.flush()
    os.close(fd)


def receive(o):
    a = open_array(o.md)
    src = sys.stdin.buffer
    if src.isatty():
        die("the stream comes on stdin")

    def take(n):
        b = src.read(n)
        if len(b) != n:
            die("the stream ends early: no snapshot was made on %s" % a.dev)
        return b
    if take(len(MAGIC)) != MAGIC:
        die("this is not a stream of raidkm-snap-send.py send")
    n, crc = struct.unpack("<II", take(8))
    head = take(n)
    if zlib.crc32(head) != crc:
        die("the stream is damaged")
    h = json.loads(head)
    name = o.name or h["name"]
    try:
        # exclusive: not mounted, and nobody mounts it meanwhile
        fd = os.open(a.dev, os.O_RDWR | os.O_DIRECT | os.O_EXCL)
    except OSError as e:
        die("%s is in use (mounted?): %s" % (a.dev, e.strerror))
    size = size_of(fd)
    if size < h["size"]:
        die("%s is %d bytes, the snapshot %d" % (a.dev, size, h["size"]))
    sn = Snaps(a, (), True)
    if any(v[1] == name for v in sn.snaps.values()):
        die("%s has a snapshot %s already" % (a.dev, name))
    recv = {}		# identity -> snapshot, of those received before
    for ident, nm in sn.snaps.values():
        for x in snap_attr(a, ident, "attrs").split():
            if x.startswith("recv="):
                recv[x[5:]] = nm
    rb = sn.rs * 512
    if h["base"]:
        have = recv.get(h["base"]["id"])
        if not have:
            die("%s has no copy of the snapshot the changes start from (%s): send that one first" % (a.dev, h["base"]["name"]))
        # what changed here since: only what this set writes anyway.  The
        # rows need not be of the same size: the rest of one is compared
        old = os.open("%ss%d" % (a.dev, sn.snaps[sn.slot(have)][0]), os.O_RDONLY | os.O_DIRECT)
        extra = [r for r in sn.changed(have) for x, n in outside(h, r * rb, min((r + 1) * rb, size))
                 if read_at(old, x, n) != read_at(fd, x, n)]
        os.close(old)
        if extra:
            die("%s was written after its snapshot %s (outside this set, first in row %d): it cannot take the changes" % (
                a.dev, have, extra[0]))
    elif sn.snaps and not o.force:
        die("%s has snapshots already, and this is a whole one: --force to write it over what is there" % a.dev)

    def write(off, data, n):
        buf = mmap.mmap(-1, n)
        if data:
            buf[:] = data
        done = os.pwritev(fd, [buf], off)
        buf.close()
        if done != n:
            raise OSError(28, "short write")

    q, got, bytes_, t0 = collections.deque(), 0, 0, time.monotonic()
    with concurrent.futures.ThreadPoolExecutor(WAYS) as ex:
        def reap(most):
            while len(q) > most:
                try:
                    q.popleft().result()
                except OSError as e:
                    die("writing to %s: %s (no snapshot was made)" % (a.dev, e.strerror))
        while True:
            t, n, off, crc = REC.unpack(take(REC.size))
            if t == END:
                break
            if t not in (DATA, ZERO) or n > 1 << 30 or off + n > h["size"]:
                die("the stream is damaged: no snapshot was made on %s" % a.dev)
            data = take(n) if t == DATA else None
            if data and zlib.crc32(data) != crc:
                die("the stream is damaged: no snapshot was made on %s" % a.dev)
            q.append(ex.submit(write, off, data, n))
            reap(2 * WAYS)
            got += (n + h["row"] - 1) // h["row"]
            bytes_ += n
        reap(0)
    if got != off or got != sum(c for _, c in h["rows"]):
        die("the stream is not complete: no snapshot was made on %s" % a.dev)
    os.fsync(fd)
    try:
        with open(a.md + "rk_snap", "w") as f:
            f.write(" ".join(["create", name] + h["attrs"] + ["recv=" + h["id"]]))
    except OSError as e:
        die("the snapshot %s on %s: %s" % (name, a.dev, e.strerror))
    os.close(fd)
    dt = time.monotonic() - t0
    print("%s: snapshot %s received: %d rows, %s, %s/s" % (a.dev, name, got, human(bytes_), human(bytes_ / max(dt, .001))), file=sys.stderr)


def read_at(fd, off, n):
    buf = mmap.mmap(-1, n)
    if os.preadv(fd, [buf], off) != n:
        raise OSError(5, "short read")
    return buf[:]


def outside(h, s, e):
    """the parts of bytes [s, e) that the stream's rows leave out"""
    if "starts" not in h:
        h["starts"] = [f * h["row"] for f, _ in h["rows"]]
    i, out = max(0, bisect.bisect_right(h["starts"], s) - 1), []
    for f, c in h["rows"][i:]:
        if s >= e or f * h["row"] >= e:
            break
        if f * h["row"] > s:
            out.append((s, f * h["row"] - s))
        s = max(s, (f + c) * h["row"])
    if s < e:
        out.append((s, e - s))
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("send", help="write a snapshot to stdout")
    s.add_argument("--from", dest="since", metavar="OLDER", help="only what changed since this snapshot")
    s.add_argument("--estimate", action="store_true", help="only say how much it is")
    s.add_argument("md")
    s.add_argument("snapshot")
    r = sub.add_parser("receive", help="read one from stdin into an array")
    r.add_argument("--name", help="call the snapshot this, not as on the sender")
    r.add_argument("--force", action="store_true", help="a whole snapshot: also into an array that has snapshots")
    r.add_argument("md")
    o = ap.parse_args()
    if os.geteuid():
        die("run it as root")
    try:
        send(o) if o.cmd == "send" else receive(o)
    except BrokenPipeError:
        os.dup2(os.open(os.devnull, os.O_WRONLY), 1)
        die("the receiver went away")


if __name__ == "__main__":
    main()
