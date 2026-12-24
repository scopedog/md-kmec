#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""raidkm: which files do the blocks on the lost list belong to?

  sudo raidkm-lost-files.py /dev/md70
  sudo raidkm-lost-files.py --client-mount /mnt/lustre /dev/md70
  sudo raidkm-lost-files.py --snapshot s1 /dev/md70

An array made with --lost-list lists the 4 KiB blocks it could not rebuild
after a crash with a member missing; they read as errors until written again
(docs/raidkm-field-manual.md).  This names what they hold, for an ext4 or
ldiskfs filesystem on the array:

  - a Lustre OST object: the file's FID, and the damaged bytes of the file
    (from the object's trusted.fid or trusted.lma: parent FID, stripe index,
    stripe size and count); the path too, given a client mount to ask
    (`lfs fid2path`), else the command to run on a client;
  - any other file: its path and the damaged bytes;
  - free space, or space allocated and never written: nothing is lost;
  - the filesystem's own metadata: run e2fsck.

One unreadable block in an inode table stops debugfs' search for the owners.
The tool then reads the inode tables itself, around such blocks; a file whose
own inode is lost has no name then, and a warning says so.

Read only: the list comes from the members' reserve (md/rk_lost_list shows
one page of it), the filesystem is read with debugfs.  It may be mounted: a
file being changed right now may then show as it was a moment ago.  Finding
the owner of a block reads every inode of the filesystem once.

With native snapshots (--snapshots=<pct>) it answers for the array itself, and
says how many listed blocks only snapshots still hold; --snapshot NAME answers
for what that snapshot reads.
"""
import argparse
import bisect
import collections
import json
import mmap
import os
import re
import struct
import subprocess
import sys
import tempfile

from raidkm_meta import Array, LAYOUT_DCL, LAYOUT_LOST, LAYOUT_SNAP, Snaps, die, get_list

LMAC_STRIPE_INFO, LMAC_COMP_INFO = 0x10, 0x20


# ---- the filesystem -----------------------------------------------------------
class Fs:
    def __init__(self, dev, offset):
        self.path, self.offset, self.scan, self.lost_inodes, self.unowned = dev, offset, None, 0, False
        self.dev = dev + ("?offset=%d" % offset if offset else "")
        out = self.run(["show_super_stats -h"])
        bs = re.search(r"^Block size:\s+(\d+)", out, re.M)
        if not bs:
            die("no ext4 or ldiskfs filesystem on %s: %s" % (self.dev, self.err.strip() or "?"))
        self.bs = int(bs.group(1))
        self.nblocks = int(re.search(r"^Block count:\s+(\d+)", out, re.M).group(1))

    def run(self, cmds, *opts):
        with tempfile.NamedTemporaryFile("w", suffix=".dbg") as f:
            f.write("\n".join(cmds) + "\n")
            f.flush()
            return self.debugfs(*opts, "-f", f.name)

    def debugfs(self, *args):
        p = subprocess.run(["debugfs", *args, self.dev], capture_output=True,
                           text=True, errors="replace", env=dict(os.environ, DEBUGFS_PAGER="cat", LC_ALL="C"))
        self.err = p.stderr
        return p.stdout

    def check(self, cmd, nums):
        """icheck or ncheck.  Not from a file: debugfs cuts its lines at 8 KiB;
        one argument may be 128 KiB.  Each call reads every inode."""
        out = err = ""
        for i in range(0, len(nums), 8000):
            out += self.debugfs("-R", " ".join([cmd] + [str(n) for n in nums[i:i + 8000]]))
            err += self.err
        self.err = err
        return out

    def owners(self, blocks):
        """block -> inode, "free" or "metadata" """
        own = {}
        for l in self.run(["testb %d" % b for b in blocks]).splitlines():
            m = re.match(r"^Block (\d+) (marked|not) in use", l)
            if m:
                own[int(m.group(1))] = "metadata" if m.group(2) == "marked" else "free"
        for l in self.check("icheck", blocks).splitlines():
            m = re.match(r"^(\d+)\t(\d+)$", l)
            if m:
                own[int(m.group(1))] = int(m.group(2))
        if "inode scan" in self.err:
            self.scan = Scan(self)
        if self.scan:
            self.unowned = True		# maybe: a block of a file whose inode is lost
            own.update(self.scan.owners(blocks))	# free ones too: after a crash the bitmap may be wrong
        return own

    def inode(self, ino):
        return Inode(self, ino)

    def paths(self, inos):
        res = {}
        if inos and not self.scan:
            for l in self.check("ncheck", inos).splitlines():
                m = re.match(r"^(\d+)\t/*(/.+)$", l)	# "//name" in the root
                if m:
                    res.setdefault(int(m.group(1)), m.group(2))
            if "inode scan" in self.err:	# icheck ends once it has all its answers
                self.scan = Scan(self)
                self.scan.owners(())
        return self.scan.paths(set(inos)) if inos and self.scan else res


class Scan:
    """icheck and ncheck without debugfs, which stops at the first block of an
    inode table it cannot read: this one goes on behind it"""
    def __init__(self, fs):
        self.fs, self.bs = fs, fs.bs
        self.fd = os.open(fs.path, os.O_RDONLY)
        self.direct, self.buf = os.open(fs.path, os.O_RDONLY | os.O_DIRECT), mmap.mmap(-1, 4096 + -(-self.bs // 4096) * 4096)
        out = fs.run(["show_super_stats"])
        num = lambda k, d=0: int((re.search(r"^%s:\s+(\d+)" % k, out, re.M) or [0, d])[1])
        self.isize, self.per = num("Inode size", 128), num("Inodes per group")
        self.groups = [(int(g), int(t), int(u or 0)) for g, t, u in re.findall(
            r"^ Group +(\d+): .*?inode table at (\d+)(?:(?!^ Group ).)*?free inodes?,(?:(?!^ Group ).)*?used director(?:y|ies)"
            r"(?:, (\d+) unused inodes?)?", out, re.M | re.S)]
        first, per = num("First block"), num("Blocks per group")
        if not self.per or not per or len(self.groups) != -(-(fs.nblocks - first) // per):
            die("cannot read the group descriptors of %s" % fs.dev)
        self.bad, self.dirs, self.inline = 0, [], []	# blocks of inode tables that cannot be read

    def read(self, block, n=1):
        try:
            b = os.pread(self.fd, n * self.bs, self.fs.offset + block * self.bs)
            return b if len(b) == n * self.bs else None
        except OSError:
            if n > 1:
                return None
        # the page cache fails the whole folio: ask for the 4 KiB it is in alone
        at = self.fs.offset + block * self.bs
        skip = at % 4096
        try:
            with memoryview(self.buf) as v:
                if os.preadv(self.direct, [v[:-(-(skip + self.bs) // 4096) * 4096]], at - skip) >= skip + self.bs:
                    return self.buf[skip:skip + self.bs]
        except OSError:
            pass
        return None

    def once(self, block, seen):
        """a block of an inode's map; a damaged one may point back at itself"""
        if block in seen:
            return None
        seen.add(block)
        return self.read(block)

    def inodes(self):
        """(number, the inode) of each one in use that can be read"""
        self.bad = 0
        for g, table, unused in self.groups:
            left = -(-(self.per - unused) * self.isize // self.bs)
            for at in range(0, left, 64):
                n = min(64, left - at)
                b = self.read(table + at, n)
                part = [(at, b)] if b else [(at + i, self.read(table + at + i)) for i in range(n)]
                for a, b in part:
                    if b is None:
                        self.bad += 1
                        continue
                    first = g * self.per + a * self.bs // self.isize + 1
                    for o in range(0, len(b), self.isize):
                        if b[o:o + 2] != b"\0\0" and b[o + 26:o + 28] != b"\0\0":	# i_mode, i_links_count
                            yield first + o // self.isize, b[o:o + 128]

    def extents(self, i):
        """[(first block, how many, data?)] an inode has; not data: its map, an xattr"""
        mode, flags = struct.unpack_from("<H", i)[0], struct.unpack_from("<I", i, 32)[0]
        out, seen = [], set()
        acl = struct.unpack_from("<I", i, 104)[0] | struct.unpack_from("<H", i, 118)[0] << 32
        if acl:
            out.append((acl, 1, False))
        if mode >> 12 not in (4, 8, 10) or flags & 0x10000000:	# directory, file, symlink; inline data
            return out
        if flags & 0x80000:
            todo = [(i[40:100], 5)]		# a node, how deep it may still be
            while todo:
                b, most = todo.pop()
                magic, n, _, depth = struct.unpack_from("<HHHH", b)
                if magic != 0xf30a or 12 + 12 * n > len(b) or depth > most:
                    continue
                for e in range(12, 12 + 12 * n, 12):
                    if depth:
                        lo, hi = struct.unpack_from("<IH", b, e + 4)
                        out.append((lo | hi << 32, 1, False))
                        b2 = self.once(lo | hi << 32, seen)
                        if b2:
                            todo.append((b2, depth - 1))
                    else:
                        ln, hi, lo = struct.unpack_from("<HHI", b, e + 4)
                        out.append((lo | hi << 32, ln - 32768 if ln > 32768 else ln, True))
        elif mode >> 12 != 10 or struct.unpack_from("<I", i, 28)[0] > (self.bs // 512 if acl else 0):
            ptr = struct.unpack_from("<15I", i, 40)
            todo = [(p, 0) for p in ptr[:12]] + [(p, d + 1) for d, p in enumerate(ptr[12:])]
            while todo:
                p, d = todo.pop()
                if p:
                    out.append((p, 1, not d))
                    b = self.once(p, seen) if d else None
                    if b:
                        todo += [(q, d - 1) for q in struct.unpack("<%dI" % (self.bs // 4), b)]
        return out

    def owners(self, blocks):
        blocks, own = sorted(blocks), {}
        self.dirs, self.inline = [], []
        for ino, i in self.inodes():
            ex = self.extents(i)
            for p, n, _ in ex:
                for k in range(bisect.bisect_left(blocks, p), bisect.bisect_left(blocks, p + n)):
                    own[blocks[k]] = ino
            if i[1] >> 4 == 4:
                self.dirs.append((ino, [(p, n) for p, n, data in ex if data]))
                if i[35] & 0x10:		# its entries are in the inode
                    self.inline.append(ino)
        self.fs.lost_inodes = self.bad
        return own

    def paths(self, want):
        up = {}				# inode -> (its directory, name)
        dirs, d = {d for d, _ in self.dirs}, None
        for l in self.fs.run(["ls -p <%d>" % d for d in self.inline]).splitlines() if self.inline else ():
            m = re.match(r"^debugfs: +ls -p <(\d+)>", l)
            if m:
                d = int(m.group(1))
            m = re.match(r"^/(\d+)/\d+/\d*/\d*/([^/]+)/", l)
            if m and m.group(2) not in (".", "..") and (int(m.group(1)) in want or int(m.group(1)) in dirs):
                up.setdefault(int(m.group(1)), (d, m.group(2)))
        for d, ex in self.dirs:
            for p, n in ex:
                for b in filter(None, (self.read(p + k) for k in range(n))):
                    o = 0
                    while o + 8 <= self.bs:
                        ino, ln, nl = struct.unpack_from("<IHB", b, o)
                        ln = ln if ln not in (0, 65535) else self.bs
                        name = b[o + 8:o + 8 + nl]
                        if (ino in want or ino in dirs) and name not in (b".", b"..", b""):
                            up.setdefault(ino, (d, name.decode(errors="replace")))
                        if ln < 8:
                            break
                        o += ln
        res = {}
        for ino in want:
            path, x, seen = "", ino, set()
            while x in up and x not in seen:
                seen.add(x)
                x, name = up[x]
                path = "/" + name + path
            if path and x == 2:
                res[ino] = path
            elif ino == 2:
                res[ino] = "/"
        return res


class Inode:
    def __init__(self, fs, ino):
        self.ino, self.map, self.other = ino, [], []
        with tempfile.TemporaryDirectory() as d:
            cmds = ["stat <%d>" % ino] + ["ea_get -f %s/%s <%d> trusted.%s" % (d, x, ino, x) for x in ("fid", "lma")]
            out = fs.run(cmds)
            if "Type: " not in out:		# next to a lost block: not through the page cache
                out = fs.run(cmds, "-D")
            self.ea = {}
            for x in ("fid", "lma"):
                try:
                    with open("%s/%s" % (d, x), "rb") as f:
                        self.ea[x] = f.read()
                except OSError:
                    self.ea[x] = b""
        t = re.search(r"Type: (\S+)", out)
        self.type = t.group(1) if t else "?"
        s = re.search(r"\bSize: (\d+)", out)
        self.size = int(s.group(1)) if s else 0
        # EXTENTS: / BLOCKS: "(0-15):100-115, (16[u]):200, (ETB0):33, (IND):40"
        tail = re.split(r"^(?:EXTENTS|BLOCKS):$", out, maxsplit=1, flags=re.M)
        for l0, l1, u, w, p0, p1 in re.findall(
                r"\((?:(\d+)(?:-(\d+))?(\[u\])?|([A-Z]+\d*))\):(\d+)(?:-(\d+))?", tail[1] if len(tail) > 1 else ""):
            p0 = int(p0)
            p1 = int(p1) if p1 else p0
            if w:
                self.other.append((p0, p1))
            else:
                self.map.append((p0, p1, int(l0), bool(u)))

    def logical(self, block):
        """(logical block, unwritten), or None: not data (the extent tree, an xattr)"""
        for p0, p1, l0, u in self.map:
            if p0 <= block <= p1:
                return l0 + block - p0, u
        return None

    def lustre(self):
        """of an OST object: parent FID, stripe index, size and count; else None"""
        fid, lma = self.ea["fid"], self.ea["lma"]
        own = None
        if len(lma) >= 24:
            own = "[0x%x:0x%x:0x%x]" % struct.unpack_from("<QII", lma, 8)
        if len(fid) >= 16:
            seq, oid, idx = struct.unpack_from("<QII", fid)
            ss = sc = comp = 0
            if len(fid) == 44 or len(fid) >= 52:
                ss, sc, _, _, comp = struct.unpack_from("<IIQQI", fid, 16)
        elif len(lma) >= 64 and struct.unpack_from("<I", lma)[0] & LMAC_STRIPE_INFO:
            seq, oid, ver, ss, comp = struct.unpack_from("<QIIII", lma, 24)
            idx, sc = ver & 0xffff, ver >> 16
            if not struct.unpack_from("<I", lma)[0] & LMAC_COMP_INFO:
                comp = 0
        else:
            return {"object": own} if own else None
        if not seq:
            return {"object": own}
        return {"object": own, "fid": "[0x%x:0x%x:0x0]" % (seq, oid), "stripe": idx,
                "stripe_size": ss, "stripe_count": sc, "component": comp}


def merge(ranges):
    out = []
    for s, e in sorted(set(ranges)):
        if out and s <= out[-1][1]:
            out[-1][1] = max(out[-1][1], e)
        else:
            out.append([s, e])
    return out


def file_range(lu, s, e):
    """object bytes [s, e) -> file bytes: the object holds every
    stripe_count'th stripe of the file, in a component as well"""
    ss, sc = lu.get("stripe_size"), lu.get("stripe_count")
    if not ss or not sc:
        return [(s, e)] if sc == 1 else None
    res = []
    while s < e:
        n = min(e, (s // ss + 1) * ss) - s
        f = (s // ss * sc + lu["stripe"]) * ss + s % ss
        res.append((f, f + n))
        s += n
    return res


def fid2path(mnt, fid):
    p = subprocess.run(["lfs", "fid2path", mnt, fid], capture_output=True, text=True, errors="replace")
    return p.stdout.splitlines() if p.returncode == 0 else []


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("md", help="the array, e.g. /dev/md70")
    ap.add_argument("--offset", type=int, default=0, metavar="BYTES",
                    help="where the filesystem starts on the array (a partition or a linear LV; default 0)")
    ap.add_argument("--client-mount", metavar="DIR", help="a Lustre client mount: look the paths up there")
    ap.add_argument("--snapshot", metavar="NAME", help="what this native snapshot reads, not the array")
    ap.add_argument("--blocks", action="store_true", help="only list the blocks: member, member sector, array sector")
    ap.add_argument("--json", action="store_true")
    o = ap.parse_args()
    if os.geteuid():
        die("run it as root")

    a = Array(o.md)
    if not a.layout & LAYOUT_LOST:
        die("%s has no lost list (mdadm --create ... --lost-list)" % o.md)
    if a.layout & LAYOUT_DCL:
        die("declustered arrays have no lost list")
    st = a.counters("rk_lost")
    warn = []
    if o.snapshot and not a.layout & LAYOUT_SNAP:
        die("%s has no native snapshots" % o.md)
    gen, ents, w = get_list(a)
    if w:
        warn.append(w)
    if st.get("checking") == "1":
        warn.append("rows are still being checked: more blocks may be listed until the resync is done")
    blocks = [(m, s, f, a.array_sector(m, s)) for m, s, f in ents]
    dev, elsewhere = a.dev, 0
    if a.layout & LAYOUT_SNAP and (blocks or o.snapshot):
        rs = a.k * a.cs
        sn = Snaps(a, {b[3] // rs for b in blocks if b[3] is not None}, bool(o.snapshot))
        if o.snapshot:
            ident, at = sn.reads(o.snapshot)
            dev = "%ss%d" % (a.dev, ident)
        else:
            at = lambda p: sn.row(p)[1] if sn.row(p)[0] == sn.ORIGIN else None
        here = []
        for m, s, f, x in blocks:
            l = at(x // rs) if x is not None else None
            if l is None:
                elsewhere += 1
            else:
                here.append((m, s, f, l * rs + x % rs))
        blocks = here
    if o.blocks:
        if o.json:
            print(json.dumps({"array": a.dev, "device": dev, "elsewhere": elsewhere, "generation": gen, "warnings": warn, "blocks": [
                {"member": m, "member_sector": s, "final": f, "array_sector": x} for m, s, f, x in blocks]}, indent=1))
        else:
            for m, s, _, x in blocks:
                print("member %d sector %d array sector %s" % (m, s, "-" if x is None else x))
            for x in warn:
                print("warning: " + x, file=sys.stderr)
        return

    res = {"array": a.dev, "device": dev, "elsewhere": elsewhere, "generation": gen, "listed": len(blocks), "warnings": warn,
           "files": [], "free": 0, "metadata": [], "outside": 0, "parity": 0}
    if blocks:
        fs = Fs(dev, o.offset)
        where = collections.OrderedDict()	# fs block -> bytes of it that are lost
        for _, _, _, x in sorted(blocks, key=lambda b: (b[3] is None, b[3] or 0)):
            if x is None:
                res["parity"] += 1
                continue
            b = x * 512 - o.offset
            if b < 0 or b >= fs.nblocks * fs.bs:
                res["outside"] += 1
                continue
            for p in range(b, b + 4096, min(fs.bs, 4096)):
                where.setdefault(p // fs.bs, []).append((p % fs.bs, p % fs.bs + min(fs.bs, 4096)))
        own = fs.owners(list(where))
        byino = collections.OrderedDict()
        for b in where:
            v = own.get(b)
            if isinstance(v, int):
                byino.setdefault(v, []).append(b)
            elif v == "free":
                res["free"] += 1
            else:
                res["metadata"].append(b)
        for ino, bl in byino.items():
            i = fs.inode(ino)
            rng, inner, unwritten = [], 0, 0
            for b in bl:
                l = i.logical(b)
                if l is None:
                    inner += 1
                elif l[1] or l[0] * fs.bs >= i.size > 0 and i.type == "regular":
                    unwritten += 1
                else:
                    rng += [(l[0] * fs.bs + s, l[0] * fs.bs + e) for s, e in where[b]]
            lu = i.lustre()
            f = {"inode": ino, "type": i.type, "size": i.size, "bytes": merge(rng),
                 "map_blocks": inner, "unwritten": unwritten}
            if lu:
                f["lustre"] = lu
                if "fid" in lu:
                    fr = [file_range(lu, s, min(e, i.size)) for s, e in f["bytes"]]
                    f["file_bytes"] = None if None in fr else merge([r for x in fr for r in x])
                    if o.client_mount:
                        f["paths"] = fid2path(o.client_mount, lu["fid"])
            res["files"].append(f)
        p = fs.paths([f["inode"] for f in res["files"] if "fid" not in f.get("lustre", {})])
        if fs.lost_inodes:
            warn.append("%d block(s) of the inode tables cannot be read: files whose inode is there are not named%s"
                        % (fs.lost_inodes, ", their blocks count as metadata" if fs.unowned else ""))
        for f in res["files"]:
            if f["inode"] in p:
                f["paths"] = [p[f["inode"]]]
            elif f["inode"] == 8:
                f["type"], f["paths"] = "journal", ["of the filesystem: run e2fsck"]
    if o.json:
        print(json.dumps(res, indent=1))
        return

    show = lambda r: ", ".join("%d-%d" % (s, e - 1) for s, e in r[:8]) + (
        " and %d more ranges" % (len(r) - 8) if len(r) > 8 else "")
    print("%s: %d block(s) of 4 KiB on the lost list" % (dev, len(blocks)))
    if elsewhere:
        print("  %d more %s" % (elsewhere, "not in this snapshot" if o.snapshot else
                                "only in snapshots (--snapshot NAME)"))
    for x in warn:
        print("  warning: " + x)
    ask = []
    for f in res["files"]:
        lu = f.get("lustre") or {}
        name = " ".join(f.get("paths") or [])
        if "fid" in lu:
            print("file %s%s" % (lu["fid"], "  " + name if name else ""))
            print("  OST object %s inode %d, stripe %d%s" % (
                lu["object"] or "?", f["inode"], lu["stripe"],
                " of %d x %d bytes" % (lu["stripe_count"], lu["stripe_size"]) if lu["stripe_count"] else ""))
            if f["bytes"] and f["file_bytes"] is None:
                print("  damaged bytes of the object: %s (it does not say the stripe size: lfs getstripe)" % show(f["bytes"]))
            elif f["bytes"]:
                print("  damaged bytes of the file: %s" % show(f["file_bytes"]))
            if not name:
                ask.append(lu["fid"])
        else:
            print("%s %s" % (f["type"] if f["type"] != "regular" else "file", name or "inode %d" % f["inode"]) +
                  (" (Lustre object %s, no parent file recorded)" % lu["object"] if lu.get("object") else ""))
            if f["bytes"]:
                print("  damaged bytes: %s" % show(f["bytes"]))
            if f["type"] == "directory":
                print("  entries of this directory cannot be read: run e2fsck")
        if f["map_blocks"]:
            print("  %d block(s) of its block map or attributes: other parts of it may not be readable, run e2fsck" % f["map_blocks"])
        if f["unwritten"]:
            print("  %d block(s) allocated but never written: no data there" % f["unwritten"])
    if res["metadata"]:
        print("filesystem metadata: %d block(s) (%s%s): run e2fsck" % (
            len(res["metadata"]), ", ".join(map(str, res["metadata"][:8])), ", ..." if len(res["metadata"]) > 8 else ""))
    if res["free"]:
        print("free space: %d block(s), nothing lost" % res["free"])
    if res["outside"]:
        print("outside the filesystem: %d block(s)" % res["outside"])
    if ask:
        print("paths, on a Lustre client:")
        for i in range(0, len(ask), 20):
            print("  lfs fid2path <mount point> %s" % " ".join("'%s'" % x for x in ask[i:i + 20]))


if __name__ == "__main__":
    main()
