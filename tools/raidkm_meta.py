# SPDX-License-Identifier: GPL-2.0-or-later
"""raidkm: what the tools here read from a running array's sysfs and from its
members' reserves (the lost list, the native snapshots' maps).  Read only."""
import collections
import mmap
import os
import struct
import sys
import time

LAYOUT_M, LAYOUT_ROTATING, LAYOUT_DCL, LAYOUT_SNAP, LAYOUT_LOST = 0xff, 0x100, 0x400, 0x1000, 0x2000
PAGE, COPY_PAGES, LOST_MAGIC, LOST_MAX, HDR_EVENTS = 4096, 128, 0x534c4b52, 127 * 256, 64


def die(msg):
    sys.exit("%s: %s" % (os.path.basename(sys.argv[0]).removesuffix(".py"), msg))


def crc32c(crc, data):
    """as the kernel's crc32c(): no inversion"""
    for b in data:
        crc = CRC_TABLE[(crc ^ b) & 0xff] ^ (crc >> 8)
    return crc


def _crc_table():
    t = []
    for i in range(256):
        for _ in range(8):
            i = (i >> 1) ^ (0x82f63b78 if i & 1 else 0)
        t.append(i)
    return t


CRC_TABLE = _crc_table()


# ---- the array ---------------------------------------------------------------
class Array:
    def __init__(self, dev):
        self.name = os.path.basename(os.path.realpath(dev))
        self.md = "/sys/block/%s/md/" % self.name
        if not os.path.isdir(self.md):
            die("%s is not a running md array" % dev)
        self.dev = "/dev/" + self.name
        if self.attr("level") != "raidkm":
            die("%s is level %s, not raidkm" % (dev, self.attr("level")))
        self.layout = int(self.attr("layout").split()[0])
        self.n = int(self.attr("raid_disks").split()[0])
        self.m = self.layout & LAYOUT_M
        self.k = self.n - self.m
        self.cs = int(self.attr("chunk_size").split()[0]) // 512
        comp = int(self.attr("component_size")) * 2
        self.region = comp - comp % self.cs	# the list is first after the data
        self.members = []
        for d in sorted(os.listdir(self.md)):
            if not d.startswith("dev-"):
                continue
            slot = self.attr(d + "/slot")
            state = self.attr(d + "/state").split(",")
            if slot.isdigit() and "faulty" not in state:
                self.members.append((int(slot), "/dev/" + os.path.basename(
                    os.path.realpath(self.md + d + "/block")),
                    int(self.attr(d + "/offset")), "in_sync" in state))

    def attr(self, name):
        try:
            with open(self.md + name) as f:
                return f.read().strip()
        except OSError as e:
            die("%s%s: %s" % (self.md, name, e.strerror))

    def uuid(self):
        """from a member's superblock (metadata 1.1 or 1.2)"""
        for _, dev, _, _ in self.members:
            fd = os.open(dev, os.O_RDONLY | os.O_DIRECT)
            try:
                for off in (PAGE, 0):
                    b = read_direct(fd, off, PAGE)
                    if struct.unpack_from("<I", b)[0] == 0xa92b4efc:
                        return b[16:32].hex()
            finally:
                os.close(fd)
        die("%s: no superblock found on its members" % self.dev)

    def counters(self, name):
        return dict((l.split() + [""])[:2] for l in self.attr(name).splitlines() if l.strip())

    def array_sector(self, member, msect):
        """array sector of a member's block; None: a parity block"""
        row, off = divmod(msect, self.cs)
        if self.layout & LAYOUT_ROTATING:
            pd = self.n - 1 - row % self.n
            g = (member - pd - self.m) % self.n
        else:
            g = member
        return None if g >= self.k else (row * self.k + g) * self.cs + off


def read_direct(fd, off, n):
    buf = mmap.mmap(-1, n)
    if os.preadv(fd, [buf], off) != n:
        raise OSError("short read")
    return buf[:]


def read_list(a):
    """the newest good copy on any member -> (generation, [(member, msect, final)])"""
    heads = []
    for _, dev, data_off, _ in a.members:
        for c in (0, 1):
            off = (data_off + a.region) * 512 + c * COPY_PAGES * PAGE
            try:
                fd = os.open(dev, os.O_RDONLY | os.O_DIRECT)
                try:
                    h = read_direct(fd, off, PAGE)
                finally:
                    os.close(fd)
            except OSError:
                continue
            magic, _, gen, count, ecrc, hcrc, _, dcp, nonce, mask = struct.unpack_from("<IIQIIIIQII", h)
            if magic != LOST_MAGIC or count > LOST_MAX:
                continue
            crc = crc32c(0, h[:24])
            if dcp:
                crc = crc32c(crc, h[32:40])
            if nonce or mask:
                crc = crc32c(crc, h[40:48])
            if crc32c(crc, h[HDR_EVENTS:HDR_EVENTS + 256 * 8]) ^ LOST_MAGIC == hcrc:
                heads.append((gen, count, ecrc, dev, off))
    for gen, count, ecrc, dev, off in sorted(heads, reverse=True):
        try:
            fd = os.open(dev, os.O_RDONLY | os.O_DIRECT)
            try:
                size = (count * 16 + PAGE - 1) // PAGE * PAGE
                ents = read_direct(fd, off + PAGE, size)[:count * 16] if count else b""
            finally:
                os.close(fd)
        except OSError:
            continue
        if crc32c(0, ents) == ecrc:
            return gen, [(m, s, bool(f & 1)) for s, m, f in struct.iter_unpack("<QII", ents)]
    return 0, []


def get_list(a):
    """what is on disk trails the array by up to 5 s (blocks taken off)"""
    for i in range(9):
        gen, ents = read_list(a)
        want = int(a.counters("rk_lost").get("count", 0))
        if len(ents) == want:
            return gen, ents, None
        time.sleep(1)
    return gen, ents, ("the list on the members has %d blocks, the array says %d (read-only: "
                       "it writes the list out before the first write)" % (len(ents), want))


# ---- native snapshots (km/raid_km_snap.h) ---------------------------------------
class Snaps:
    """which row of the origin, or of a snapshot, a row of the members is:
    the last checkpoint and the journal after it, from the members"""
    HDR, TBL, PMAP, RMAP, JRNL = 0x524b5348, 0x524b5354, 0x524b5350, 0x524b5352, 0x524b534a
    BODY, PER_PAGE, SLOTS, JPAGES = 4080, 510, 64, 1024
    ORIGIN, SNAP0, FREE = 1, 2, 0xffff

    def __init__(self, a, rows, full):
        self.a = a
        self.region = int(a.counters("rk_rowmap")["snap_region"])
        self.fds = [(os.open(dev, os.O_RDONLY | os.O_DIRECT), off) for _, dev, off, sync in a.members if sync]
        try:
            for _ in range(5):	# a checkpoint may be written meanwhile
                if self.load(rows, full):
                    return
                time.sleep(.5)
        finally:
            for fd, _ in self.fds:
                os.close(fd)
        die("%s: the snapshot metadata cannot be read" % a.dev)

    def get(self, pg, kind, lo, hi):
        """the newest good copy of a page, generation lo..hi -> (gen, body)"""
        best = None
        for fd, off in self.fds:
            try:
                b = read_direct(fd, (off + self.region) * 512 + pg * PAGE, PAGE)
            except OSError:
                continue
            gen, = struct.unpack_from("<Q", b, self.BODY + 4)
            if lo <= gen <= hi and (best is None or gen > best[0]) and \
               crc32c(0, b[:self.BODY + 12]) ^ kind == struct.unpack_from("<I", b, self.BODY + 12)[0]:
                best = gen, b
                if lo == hi:
                    break
        return best

    def load(self, rows, full):
        top = (1 << 64) - 1
        h = max(filter(None, (self.get(i, self.HDR, 0, top) for i in (0, 1))), default=None, key=lambda x: x[0])
        if not h:
            return False
        _, ver, _, jp, R, O, self.rs, c, tail, _, _, N = struct.unpack_from("<IIIIQQQQQIIQ", h[1])
        if ver != 1 or jp != self.JPAGES:
            die("%s: snapshot metadata of an unknown version" % self.a.dev)
        if not R:	# as mdadm made it: no checkpoint yet
            sn = self.a.counters("rk_snap")
            self.O = int(sn["origin_rows"])
            N = (self.O + int(sn["reserve_rows"]) + self.PER_PAGE - 1) // self.PER_PAGE
            self.rs = self.a.k * self.a.cs
        else:
            self.O = O
        pmp = (N + self.BODY - 1) // self.BODY
        off_pmap, off_jrnl = 46, 46 + 2 * pmp + 2 * N
        ops = []	# the journal after the checkpoint
        while len(ops) < self.JPAGES:
            r = self.get(off_jrnl + tail % self.JPAGES, self.JRNL, tail, tail)
            if not r:
                break
            ops.append(r[1])
            tail += 1
        ops = [o for r in ops for o in self.ops(r)]
        full = full or any(o[0] == 3 for o in ops)
        self.snaps = {}		# slot -> [id, name]
        self.rmap = {}		# member row -> (owner, row), where not the default
        if c:
            for i in range(22):
                t = self.get(2 + (c & 1) * 22 + i, self.TBL, c, c)
                if not t:
                    return False
                for k in range(3):
                    ident, used, _, name = struct.unpack_from("<IIQ64s", t[1], k * 1104)
                    if used and i * 3 + k < self.SLOTS:
                        self.snaps[i * 3 + k] = [ident, name.split(b"\0")[0].decode(errors="replace")]
            pmap = b""
            for p in range(pmp):
                t = self.get(off_pmap + (c & 1) * pmp + p, self.PMAP, c, c)
                if not t:
                    return False
                pmap += t[1][:self.BODY]
            for p in range(N) if full else sorted({r // self.PER_PAGE for r in rows}):
                if not pmap[p] & 1:
                    continue
                t = self.get(46 + 2 * pmp + (N if pmap[p] & 2 else 0) + p, self.RMAP, 0, c)
                if not t:
                    return False
                for i, (l, owner, _) in enumerate(struct.iter_unpack("<IHH", t[1][:self.BODY])):
                    if owner:
                        self.rmap[p * self.PER_PAGE + i] = owner, l
        for o in ops:
            if o[0] == 1:
                newest = max(self.snaps, key=lambda s: self.snaps[s][0])
                self.rmap[o[2]] = self.SNAP0 + newest, o[1]
                self.rmap[o[3]] = self.ORIGIN, o[1]
            elif o[0] == 2:
                self.snaps[o[1]] = [o[2], o[3]]
            elif o[0] == 3:
                g = self.snaps.pop(o[1])
                older = [s for s in self.snaps if self.snaps[s][0] < g[0]]
                older = max(older, key=lambda s: self.snaps[s][0]) if older else None
                has = {l for w, l in self.rmap.values() if older is not None and w == self.SNAP0 + older}
                for p, (w, l) in list(self.rmap.items()):
                    if w == self.SNAP0 + o[1]:
                        self.rmap[p] = (self.FREE, 0) if older is None or l in has else (self.SNAP0 + older, l)
            elif o[0] == 4:
                self.snaps[o[1]][1] = o[2]
        return True

    @staticmethod
    def ops(rec):
        n, p, res = struct.unpack_from("<H", rec, 8)[0], 10, []
        text = lambda b: b.split(b"\0")[0].decode(errors="replace")
        end = p + n
        while p < end:
            t = rec[p]
            if t == 1:
                res.append((1,) + struct.unpack_from("<III", rec, p + 1))
                p += 13
            elif t == 2:
                slot, ident, _, name, an = struct.unpack_from("<BIq64sH", rec, p + 1)
                res.append((2, slot, ident, text(name)))
                p += 1 + 79 + an
            elif t == 3:
                res.append((3, rec[p + 1]))
                p += 2
            elif t == 4:
                res.append((4, rec[p + 1], text(rec[p + 2:p + 66])))
                p += 66
            elif t == 5:
                p += 4 + struct.unpack_from("<H", rec, p + 2)[0]
            else:
                die("unknown snapshot journal record")
        return res

    def row(self, p):
        return self.rmap.get(p, (self.ORIGIN, p) if p < self.O else (self.FREE, 0))

    def order(self):
        """slots, oldest snapshot first"""
        return sorted(self.snaps, key=lambda s: self.snaps[s][0])

    def slot(self, name):
        for s, v in self.snaps.items():
            if v[1] == name:
                return s
        die("%s has no snapshot %s" % (self.a.dev, name))

    def changed(self, since, to=None):
        """the rows in which snapshot @to (None: the array now) differs from
        the older @since: a snapshot from @since on, before @to, has kept
        its own copy of them (a full load)"""
        order = self.order()
        i = order.index(self.slot(since))
        j = order.index(self.slot(to)) if to else len(order)
        if i >= j:
            die("snapshot %s is not older than %s" % (since, to))
        own = {self.SNAP0 + s for s in order[i:j]}
        return sorted({l for w, l in self.rmap.values() if w in own})

    def reads(self, name):
        """member row -> row of snapshot @name, for the rows it reads that
        the origin or a snapshot holds as their own (a full load)"""
        order, me = self.order(), self.slot(name)
        exc = collections.defaultdict(dict)	# row -> slot -> member row
        for p, (w, l) in self.rmap.items():
            if self.SNAP0 <= w < self.FREE:
                exc[l][w - self.SNAP0] = p
        later = order[order.index(me):]

        def at(p):
            w, l = self.row(p)
            if w == self.FREE:
                return None
            for s in later:
                if s in exc.get(l, ()):
                    return l if exc[l][s] == p else None
            return l if w == self.ORIGIN else None
        return self.snaps[me][0], at


def written_rows(a):
    """member row -> False if the row map (--row-map, --snapshots) has it as
    never written.  A row's state is on every member before its first write."""
    body, res = 4080, {}
    base = int(a.counters("rk_rowmap")["map_region"])

    def page(p):
        best = None
        for _, dev, off, sync in a.members:
            if not sync:
                continue
            fd = os.open(dev, os.O_RDONLY | os.O_DIRECT)
            try:
                b = read_direct(fd, (off + base) * 512 + p * PAGE, PAGE)
            finally:
                os.close(fd)
            gen, = struct.unpack_from("<Q", b, body + 4)
            if (best is None or gen > best[0]) and any(b) and \
               struct.unpack_from("<I", b, body + 12)[0] == crc32c(0, b[:body + 12]) ^ 0x524b524d:
                best = gen, b
        return best and best[1]

    def at(row):
        p, i = divmod(row, body * 4)
        if p not in res:
            res[p] = page(p)
        # no page: nothing in it was ever written
        return bool(res[p] and res[p][i // 4] >> (i % 4 * 2) & 3)
    return at
