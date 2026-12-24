#!/bin/bash
# raidkm-lost-files.py: the files it names for the blocks on the lost list.
#
# A 4+2 array with a lost list and an ext4 on it (4 KiB blocks, then 1 KiB),
# plain files, one with holes, one preallocated, and two made to look like
# Lustre OST objects (trusted.fid, and trusted.lma as newer servers write
# it).  A dirty image of it gets stale parity under chosen blocks, and is
# started without a member:
#   F1. every file is read, 4 KiB at a time: the damaged bytes the tool
#       names are the ones that cannot be read, no more, no less, with the
#       right path.
#   F2. the objects: parent FID, and the bytes of the *file*.
#   F3. a free block, a preallocated one and a metadata one are told apart.
#   F4. nothing listed: it says so and names nothing.
#   The metadata block is one of an inode table.  mkfs may leave out the marks
#   by which debugfs skips tables not in use (Lustre's e2fsprogs do so); it
#   then gives up there.  So F1-F4 run with and without the marks.
#   F6. a block of the inode table in use is lost: the files whose inode is in
#       another one are still named, and a warning tells about the rest.
#   F5. with --snapshots, two snapshots and files changed after each: F1 for
#       the array and for each snapshot (--snapshot); again after a checkpoint
#       and the newer snapshot's destroy.
# Needs ~800 MB in LF_DIR, and debugfs.
set -u

. "$(dirname "${BASH_SOURCE[0]}")/raidkm-test-lib.sh"

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
LF_DIR="${LF_DIR:-/var/tmp/raidkm-lost-files}"
MD=/dev/md173 MDN=md173
MNT="$LF_DIR/mnt"
N=6 MISS=2
L=()

lf_teardown() {
	local l
	for l in "$MNT" "$MNT".{origin,s1,s2}; do mountpoint -q "$l" && sudo umount "$l"; done
	sudo "$MDADM" --stop $MD >/dev/null 2>&1
	sudo udevadm settle 2>/dev/null
	for l in $(sudo losetup -a | grep "$LF_DIR/" | cut -d: -f1); do sudo losetup -d "$l"; done
}
trap 'lf_teardown; sudo rm -rf "$LF_DIR"; rk_unmask_md_udev' EXIT

# 512-byte sectors on any disk: newer kernels give a direct-io loop file its
# disk's, and an ext4 with 1 KiB blocks needs smaller ones than 4 KiB
lf_attach() {	# <dir>
	local i
	L=()
	for i in $(seq 0 $((N - 1))); do L+=("$(sudo losetup --direct-io=on -b 512 -f --show "$1/m$i")"); done
}

lf_py() { sudo python3 "$LF_DIR/t.py" "$@"; }

lf_mount() {	# <snapshot>
	sudo mount -o ro,noload "$(sudo awk -v n="name=$1" '$1 == "snap" && $2 == n {sub("dev=", "", $5); print $5}' \
		/sys/block/$MDN/md/rk_snap)" "$MNT.$1"
}

lf_mktree() {	# <member size>: LF_DIR anew, with the members and the helper
	local i
	lf_teardown
	sudo rm -rf "$LF_DIR"; sudo mkdir -p "$LF_DIR/live" "$LF_DIR/img" "$MNT"; sudo chmod 1777 "$LF_DIR" "$LF_DIR/live"
	for i in $(seq 0 $((N - 1))); do truncate -s $1 "$LF_DIR/live/m$i"; done
	cat > "$LF_DIR/t.py" <<'EOP'
import fcntl, json, mmap, os, random, struct, subprocess, sys
CS, K, M, N, MISS = 128, 4, 2, 6, 2		# chunk sectors; as the shell has them
cmd = sys.argv[1]
def where(asect):		# array sector -> member, member sector, the member with P
    c, off = divmod(asect, CS); row, g = divmod(c, K); pd = N - 1 - row % N
    return (pd + M + g) % N, row * CS + off, pd
def fiemap(path):		# [(logical, physical, length, flags)] in bytes
    fd = os.open(path, os.O_RDONLY); out = []; start = 0
    while True:
        b = bytearray(struct.pack("=QQLLLL", start, (1 << 64) - 1 - start, 1, 0, 128, 0) + bytes(56 * 128))
        fcntl.ioctl(fd, 0xC020660B, b); n = struct.unpack_from("=L", b, 20)[0]
        for i in range(n):
            l, p, ln, _, _, fl = struct.unpack_from("=QQQQQL", b, 32 + 56 * i); out.append((l, p, ln, fl))
        if not n or out[-1][3] & 1: break
        start = out[-1][0] + out[-1][2]
    os.close(fd); return out
if cmd == "make":		# <mount>
    m = sys.argv[2]; r = random.Random(5)
    os.makedirs(m + "/d/e")
    for i in range(12):
        with open("%s/d/f%d" % (m, i), "wb") as f:
            for _ in range(6): f.write(os.urandom(r.randrange(30000, 900000)))
    with open(m + "/d/e/holes", "wb") as f:
        for i in range(40): f.seek(i * 300000 // 4096 * 4096); f.write(os.urandom(50000))
    for n in ("objfid", "objlma"):
        with open(m + "/" + n, "wb") as f: f.write(os.urandom(5 << 20))
    os.setxattr(m + "/objfid", "trusted.fid", struct.pack("<QIIIIQQIII", 0x200000401, 5, 1, 65536, 4, 0, 1 << 30, 0, 0, 0))
    os.setxattr(m + "/objfid", "trusted.lma", struct.pack("<IIQII", 0, 0, 0x100000000, 77, 0))
    os.setxattr(m + "/objlma", "trusted.lma", struct.pack("<IIQIIQIIIIQQ", 0x30, 0, 0x100000000, 78, 0,
                0x200000402, 9, 3 << 16 | 2, 1 << 20, 4, 1 << 22, 1 << 40))
    fd = os.open(m + "/prealloc", os.O_RDWR | os.O_CREAT); os.posix_fallocate(fd, 0, 4 << 20); os.close(fd)
    fd = os.open(m + "/gone", os.O_RDWR | os.O_CREAT); os.write(fd, os.urandom(4 << 20)); os.fsync(fd); os.close(fd)
elif cmd == "pick":		# <mount> <out>: blocks of the missing member, some per file
    r = random.Random(6); pick = {}
    for d, _, fs in os.walk(sys.argv[2]):
        for f in fs:
            p = os.path.join(d, f); c = []
            for l, ph, ln, fl in fiemap(p):
                for a in range((ph + 4095) // 4096 * 4096, (ph + ln) // 4096 * 4096, 4096):
                    if where(a // 512)[0] == MISS: c.append(a // 512)
            if c: pick[f] = r.sample(c, min(len(c), 1 + r.randrange(6)))
    json.dump(pick, open(sys.argv[3], "w"))
elif cmd == "stale":		# <picks> <img dir> <data offset> <a metadata block, bytes>
    pick = json.load(open(sys.argv[2])); l = [a for v in pick.values() for a in v]
    if int(sys.argv[5]): l.append(int(sys.argv[5]) // 512)
    for a in l:
        _, ms, pd = where(a)
        fd = os.open("%s/m%d" % (sys.argv[3], pd), os.O_WRONLY)
        os.pwrite(fd, os.urandom(4096), (int(sys.argv[4]) + ms) * 512); os.close(fd)
elif cmd == "meta":		# <a..b blocks of an inode table> <bs>: one on the missing member
    a, b, bs = map(int, sys.argv[2:])
    print(next((x for x in range((a * bs + 4095) // 4096 * 4096, (b + 1) * bs - 4095, 4096) if where(x // 512)[0] == MISS), 0))
elif cmd == "hide":		# <picks> <a..b blocks of the first inode table> <md>: 256-byte inodes, 4 KiB blocks
    pick = json.load(open(sys.argv[2])); a, b = map(int, sys.argv[3:5])
    for x in range(a + 2, b + 1):
        if where(x * 8)[0] != MISS: continue
        ino = (x - a) * 16 + 1
        out = subprocess.run(["debugfs", "-R", "ncheck " + " ".join(map(str, range(ino, ino + 16))), sys.argv[5]], capture_output=True, text=True).stdout
        hidden = {l.split("/")[-1] for l in out.splitlines() if "/many/" in l}; near = [n for n in pick if n in hidden]
        if near or not hidden: break
    far = [n for n in sorted(pick) if n not in hidden][::5][:150]
    json.dump({n: pick[n] for n in near + far}, open(sys.argv[2], "w"))
    print(x * 4096, ino, sum(len(pick[n]) for n in near), len(hidden), " ".join("/many/" + n for n in far))
elif cmd == "change":		# <mount> <seed>: after a snapshot
    m = sys.argv[2]; r = random.Random(int(sys.argv[3]))
    for i in range(12):
        p = "%s/d/f%d" % (m, i)
        if not os.path.exists(p) or r.random() < .3: continue
        with open(p, "r+b") as f:
            for _ in range(12):
                f.seek(r.randrange(os.path.getsize(p) // 4096) * 4096); f.write(os.urandom(4096 * r.randrange(1, 5)))
    os.unlink("%s/d/f%d" % (m, 9 + int(sys.argv[3])))
    with open("%s/d/new%s" % (m, sys.argv[3]), "wb") as f: f.write(os.urandom(1500000))
elif cmd == "pick2":		# <img dir> <data offset> <mount>...: by content, blocks of the missing member
    r = random.Random(7); where_ = {}
    for n, m in enumerate(sys.argv[4:]):
        for d, _, fs in os.walk(m):
            for f in fs:
                b = open(os.path.join(d, f), "rb").read()
                for o in range(0, len(b) - 4095, 4096):
                    where_.setdefault(b[o:o + 4096], set()).add(n)
    where_.pop(bytes(4096), None); cls = {}
    with open("%s/m%d" % (sys.argv[2], MISS), "rb") as f:
        f.seek(int(sys.argv[3]) * 512); ms = 0
        while b := f.read(4096):
            if b in where_: cls.setdefault(tuple(sorted(where_[b])), []).append(ms)
            ms += 8
    for c, l in sorted(cls.items()):
        l = r.sample(l, min(len(l), 12)); print("in %s: %d" % ("+".join(("origin", "s1", "s2")[i] for i in c), len(l)), end="; ")
        for ms in l:
            pd = N - 1 - ms // CS % N
            fd = os.open("%s/m%d" % (sys.argv[2], pd), os.O_WRONLY)
            os.pwrite(fd, os.urandom(4096), (int(sys.argv[3]) + ms) * 512); os.close(fd)
elif cmd == "check":		# <mount> <tool> <md> <picks>, or <mount> <tool> <md> - [args]: F1 only
    m = sys.argv[2]; buf = mmap.mmap(-1, 4096); bad = {}
    for d, _, fs in os.walk(m):
        for f in fs:
            p = os.path.join(d, f); fd = os.open(p, os.O_RDONLY | os.O_DIRECT); s = set()
            for o in range(0, os.fstat(fd).st_size, 4096):
                try: os.preadv(fd, [buf], o)
                except OSError: s.add(o)
            os.close(fd)
            if s: bad["/" + os.path.relpath(p, m)] = s
    p = subprocess.run([sys.executable, sys.argv[3], "--json"] + sys.argv[6:] + [sys.argv[4]], capture_output=True, text=True)
    if p.returncode: print("F1 BAD tool failed: " + p.stderr.replace("\n", " ")); sys.exit(1)
    r = json.loads(p.stdout); got = {}; lus = {}; unw = {}
    for f in r["files"]:
        n = (f.get("paths") or ["inode %d" % f["inode"]])[0]
        if "fid" in f.get("lustre", {}): n = {"[0x200000401:0x5:0x0]": "/objfid", "[0x200000402:0x9:0x0]": "/objlma"}.get(f["lustre"]["fid"], f["lustre"]["fid"]); lus[n] = f
        s = {o // 4096 * 4096 for a, b in f["bytes"] for o in range(a, b, 512)}
        if s: got[n] = s
        if f["unwritten"]: unw[n] = f["unwritten"]
    ok = got == bad and len(bad) >= (4 if sys.argv[5] == "-" else 10)
    print("F1 %s files %d blocks %d%s" % ("ok" if ok else "BAD", len(bad), sum(map(len, bad.values())),
          "" if ok else " only read errors %s only tool %s" % ({k: sorted(v - got.get(k, set())) for k, v in bad.items() if v - got.get(k, set())},
                                                        {k: sorted(v - bad.get(k, set())) for k, v in got.items() if v - bad.get(k, set())})))
    if sys.argv[5] == "-": sys.exit(0)
    ok = set(lus) == {"/objfid", "/objlma"}
    for n, ss, sc, idx in (("/objfid", 65536, 4, 1), ("/objlma", 1 << 20, 3, 2)):
        rev = {f // ss // sc * ss + f % ss: f for f in range(0, (5 << 20) * sc + sc * ss, 4096) if f // ss % sc == idx}
        want = {rev[o] for o in bad.get(n, ())}
        have = {x // 4096 * 4096 for a, b in (lus.get(n) or {}).get("file_bytes") or () for x in range(a, b, 512)}
        ok = ok and want == have and want
    print("F2 %s %s" % ("ok" if ok else "BAD", {n: f["file_bytes"] for n, f in lus.items()}))
    pick = json.load(open(sys.argv[5])); u = sum(unw.values())
    bs = os.statvfs(m).f_bsize; per = 4096 // bs
    ok = r["free"] == len(pick["gone"]) * per and unw == {"/prealloc": len(pick["prealloc"]) * per} and len(r["metadata"]) == per
    print("F3 %s free %d (want %d) unwritten %s (want %d) metadata %d (want %d)" % ("ok" if ok else "BAD", r["free"], len(pick["gone"]) * per, unw,
          len(pick["prealloc"]) * per, len(r["metadata"]), per))
EOP
}

lf_round() {	# <fs block size> <mkfs -O>
	local t="[$1 $2]" i off v
	lf_mktree 100M
	lf_attach "$LF_DIR/live"
	if ! sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --layout=rotating --raid-devices=$N \
		--chunk=64 --bitmap=internal --lost-list --run "${L[@]}" >"$LF_DIR/create.log" 2>&1; then
		rk_fail "$t create: $(tail -1 "$LF_DIR/create.log")"; return
	fi
	rk_wait_idle
	echo 600 | sudo tee /sys/block/$MDN/md/safe_mode_delay >/dev/null
	sudo mkfs.ext4 -q -F -b "$1" -O "$2" -E lazy_itable_init=0 $MD && sudo mount $MD "$MNT" || { rk_fail "$t mkfs or mount"; return; }
	v=$(sudo "$HERE/raidkm-lost-files.py" $MD 2>&1)
	[ "$v" = "$MD: 0 block(s) of 4 KiB on the lost list" ] && rk_pass "F4 $t: nothing listed: $v" || rk_fail "F4 $t: nothing listed: $v"
	lf_py make "$MNT"; sync
	lf_py pick "$MNT" "$LF_DIR/picks"
	sudo rm "$MNT/gone"
	sudo umount "$MNT"
	# an inode table block of the last group with none of its inodes in use
	v=$(sudo dumpe2fs $MD 2>/dev/null | sed -nE 's/.*Inode table at ([0-9]+)-([0-9]+).*/\1 \2/p' | tail -1)
	v=$(lf_py meta $v "$1")
	sudo cp --sparse=always "$LF_DIR"/live/m* "$LF_DIR/img/"
	off=$(sudo "$MDADM" --examine "${L[0]}" | awk '/Data Offset/{print $4}')
	lf_teardown
	lf_py stale "$LF_DIR/picks" "$LF_DIR/img" "$off" "$v"
	lf_attach "$LF_DIR/img"
	unset "L[$MISS]"
	sudo "$MDADM" --assemble --run $MD "${L[@]}" >/dev/null 2>&1
	# every row checked: the list is whole
	sudo dd if=$MD of=/dev/null bs=1M iflag=direct conv=noerror status=none 2>/dev/null
	rk_wait_idle
	sudo mount -o ro,noload $MD "$MNT" || { rk_fail "$t: the damaged image does not mount"; return; }
	while read -r c r i; do
		[ "$r" = ok ] && rk_pass "$c $t: $i" || rk_fail "$c $t: $r $i"
	done < <(lf_py check "$MNT" "$HERE/raidkm-lost-files.py" $MD "$LF_DIR/picks" 2>&1)
	if [ -n "${LF_SHOW:-}" ]; then sudo "$HERE/raidkm-lost-files.py" $MD; fi
}

lf_itable() {	# F6: many small files, one 4 KiB block of their inodes lost
	local off v ino blk want got near hidden
	lf_mktree 100M
	lf_attach "$LF_DIR/live"
	if ! sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --layout=rotating --raid-devices=$N \
		--chunk=64 --bitmap=internal --lost-list --run "${L[@]}" >"$LF_DIR/create.log" 2>&1; then
		rk_fail "F6 create: $(tail -1 "$LF_DIR/create.log")"; return
	fi
	rk_wait_idle
	echo 600 | sudo tee /sys/block/$MDN/md/safe_mode_delay >/dev/null
	sudo mkfs.ext4 -q -F -b 4096 -I 256 -E lazy_itable_init=0 $MD && sudo mount $MD "$MNT" || { rk_fail "F6 mkfs or mount"; return; }
	sudo mkdir "$MNT/many"
	sudo python3 -c 'import os, sys
for i in range(3000):
    with open("%s/many/f%04d" % (sys.argv[1], i), "wb") as f: f.write(os.urandom(16384))' "$MNT"
	lf_py pick "$MNT" "$LF_DIR/picks"
	sudo umount "$MNT"
	# lose a table block on the missing member, past the root's and /many's,
	# whose files have data there too; blocks of 150 other files with it
	v=$(sudo dumpe2fs $MD 2>/dev/null | sed -nE 's/.*Inode table at ([0-9]+)-([0-9]+).*/\1 \2/p' | head -1)
	read -r blk ino near hidden want < <(lf_py hide "$LF_DIR/picks" $v $MD)
	sudo cp --sparse=always "$LF_DIR"/live/m* "$LF_DIR/img/"
	off=$(sudo "$MDADM" --examine "${L[0]}" | awk '/Data Offset/{print $4}')
	lf_teardown
	lf_py stale "$LF_DIR/picks" "$LF_DIR/img" "$off" "$blk"
	lf_attach "$LF_DIR/img"
	unset "L[$MISS]"
	sudo "$MDADM" --assemble --run $MD "${L[@]}" >/dev/null 2>&1
	sudo dd if=$MD of=/dev/null bs=1M iflag=direct conv=noerror status=none 2>/dev/null
	rk_wait_idle
	got=$(sudo "$HERE/raidkm-lost-files.py" --json $MD 2>&1 | python3 -c 'import json, sys
r = json.load(sys.stdin); n = sorted(f["paths"][0] for f in r["files"] if f.get("paths") and f["bytes"])
print(len(r["metadata"]) - 1, any("1 block(s) of the inode tables" in w for w in r["warnings"]), " ".join(n))' 2>&1)
	[ "$near" -gt 0 ] && [ "$got" = "$near True $want" ] &&
		rk_pass "F6: block of inodes $ino-$((ino + 15)) lost: $(wc -w <<<"$want") other files named, $near blocks of its $hidden files not, with a warning" ||
		rk_fail "F6: block of inodes $ino-$((ino + 15)) lost: want $near True ${want:0:200} got ${got:0:300}"
}

lf_same() {	# <what>: the array and each snapshot that is there
	local x r i n=0 bad=
	for x in origin s1 s2; do
		mountpoint -q "$MNT.$x" || continue
		read -r _ r i < <(lf_py check "$MNT.$x" "$HERE/raidkm-lost-files.py" $MD - \
			$([ $x = origin ] || echo "--snapshot $x") 2>&1)
		n=$((n + 1)); v="$x $i"; [ "$r" = ok ] || bad+="$x: $r $i; "
		LF_WHAT+="$x: $i; "
	done
	[ -z "$bad" ] && [ $n = "$2" ] && rk_pass "F5 $1: ${LF_WHAT%; }" || rk_fail "F5 $1 ($n of $2 mounted): $bad"
	LF_WHAT=
}
LF_WHAT=

lf_snaps() {
	local i off v s=/sys/block/$MDN/md/rk_snap
	lf_mktree 170M
	lf_attach "$LF_DIR/live"
	if ! sudo "$MDADM" --create $MD --level=raidkm --parity-count=2 --layout=rotating --raid-devices=$N \
		--chunk=64 --bitmap=internal --lost-list --snapshots=50 --run "${L[@]}" >"$LF_DIR/create.log" 2>&1; then
		rk_fail "F5 create: $(tail -1 "$LF_DIR/create.log")"; return
	fi
	rk_wait_idle
	echo 600 | sudo tee /sys/block/$MDN/md/safe_mode_delay >/dev/null
	sudo mkfs.ext4 -q -F -b 4096 -E lazy_itable_init=0 $MD && sudo mkdir -p "$MNT".{origin,s1,s2} &&
		sudo mount $MD "$MNT.origin" || { rk_fail "F5 mkfs or mount"; return; }
	lf_py make "$MNT.origin"; sync
	for i in 1 2; do
		echo "create s$i" | sudo tee $s >/dev/null; sudo udevadm settle
		lf_py change "$MNT.origin" $i; sync
		lf_mount "s$i"
	done
	sudo cp --sparse=always "$LF_DIR"/live/m* "$LF_DIR/img/"
	off=$(sudo "$MDADM" --examine "${L[0]}" | awk '/Data Offset/{print $4}')
	v=$(lf_py pick2 "$LF_DIR/img" "$off" "$MNT".{origin,s1,s2})
	lf_teardown
	lf_attach "$LF_DIR/img"
	unset "L[$MISS]"
	sudo "$MDADM" --assemble --run $MD "${L[@]}" >/dev/null 2>&1; sudo udevadm settle
	for i in $MD $(sudo awk '$1 == "snap" {sub("dev=", "", $5); print $5}' $s); do
		sudo dd if="$i" of=/dev/null bs=1M iflag=direct conv=noerror status=none 2>/dev/null
	done
	rk_wait_idle
	sudo mount -o ro,noload $MD "$MNT.origin"; lf_mount s1; lf_mount s2
	lf_same "from the journal ($v)" 3
	echo checkpoint | sudo tee $s >/dev/null
	lf_same "from a checkpoint" 3
	sudo umount "$MNT.s2"; echo "destroy s2" | sudo tee $s >/dev/null
	lf_same "s2 destroyed" 2
}

rk_load_modules || exit 1
rk_mask_md_udev
command -v python3 >/dev/null 2>&1 || rk_skip "python3 not installed"
command -v debugfs >/dev/null 2>&1 || rk_skip "debugfs (e2fsprogs) not installed"
rk_dmesg_clear
lf_round 4096 metadata_csum
lf_round 4096 ^metadata_csum,^uninit_bg
lf_round 1024 metadata_csum
lf_round 1024 ^metadata_csum,^uninit_bg
lf_itable
lf_snaps
lf_teardown
rk_dmesg_window_close
[ "$RK_DMESG_BAD" = 0 ] && rk_pass "no kernel warnings" || rk_fail "$RK_DMESG_BAD kernel warning(s)"
rk_summary
