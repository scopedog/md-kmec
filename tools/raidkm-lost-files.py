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

Read only: the list comes from the members' reserve (md/rk_lost_list shows
one page of it), the filesystem is read with debugfs.  It may be mounted: a
file being changed right now may then show as it was a moment ago.  Finding
the owner of a block reads every inode of the filesystem once.

With native snapshots (--snapshots=<pct>) it answers for the array itself, and
says how many listed blocks only snapshots still hold; --snapshot NAME answers
for what that snapshot reads.
"""
import argparse
import collections
import json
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
        self.dev = dev + ("?offset=%d" % offset if offset else "")
        out = self.run(["show_super_stats -h"])
        bs = re.search(r"^Block size:\s+(\d+)", out, re.M)
        if not bs:
            die("no ext4 or ldiskfs filesystem on %s: %s" % (self.dev, self.err.strip() or "?"))
        self.bs = int(bs.group(1))
        self.nblocks = int(re.search(r"^Block count:\s+(\d+)", out, re.M).group(1))

    def run(self, cmds):
        with tempfile.NamedTemporaryFile("w", suffix=".dbg") as f:
            f.write("\n".join(cmds) + "\n")
            f.flush()
            p = subprocess.run(["debugfs", "-f", f.name, self.dev], capture_output=True,
                               text=True, errors="replace", env=dict(os.environ, DEBUGFS_PAGER="cat", LC_ALL="C"))
        self.err = p.stderr
        return p.stdout

    def owners(self, blocks):
        """block -> inode, "free" or "metadata" """
        own = {}
        for i in range(0, len(blocks), 2000):
            part = blocks[i:i + 2000]
            out = self.run(["icheck " + " ".join(map(str, part))] + ["testb %d" % b for b in part])
            for l in out.splitlines():
                m = re.match(r"^(\d+)\t(\d+)$", l)
                if m:
                    own[int(m.group(1))] = int(m.group(2))
                m = re.match(r"^Block (\d+) (marked|not) in use", l)
                if m and not isinstance(own.get(int(m.group(1))), int):
                    own[int(m.group(1))] = "metadata" if m.group(2) == "marked" else "free"
        return own

    def inode(self, ino):
        return Inode(self, ino)

    def paths(self, inos):
        res = {}
        if inos:
            for l in self.run(["ncheck " + " ".join(map(str, inos))]).splitlines():
                m = re.match(r"^(\d+)\t/*(/.+)$", l)	# "//name" in the root
                if m:
                    res.setdefault(int(m.group(1)), m.group(2))
        return res


class Inode:
    def __init__(self, fs, ino):
        self.ino, self.map, self.other = ino, [], []
        with tempfile.TemporaryDirectory() as d:
            out = fs.run(["stat <%d>" % ino] + ["ea_get -f %s/%s <%d> trusted.%s" % (d, x, ino, x)
                                               for x in ("fid", "lma")])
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
