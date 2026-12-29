# raidkm Field Manual

A Linux `md` personality implementing arbitrary **k+m** Reed–Solomon erasure
coding — forked from `raid5.c`, encoded through ISA-L (GFNI where the CPU has
it), with three parity placements, built-in per-block checksums that drive
parity self-healing, and online reshape in every direction.

| | |
|---|---|
| level | **71**, personality name `raidkm` |
| parity | **m = 2…8** |
| layouts | `rotating` (default) · `parity-last` · `declustered` |
| drivers | `mdadm` · `dmsetup` · LVM |
| kernels | RHEL 10 · RHEL 9 · mainline |
| mdadm fork | branch `raidkm-level71` |
| licence | GPL-2.0-only |

This is the operator-facing companion to [`README.md`](../README.md), which
remains the canonical record of design decisions, milestones and measurement
provenance. Everything here is drawn from that record and from the source
(`km/raid_km*.{c,h}`, `tools/`) — where the two disagree, the source wins.

---

## Contents

**Orientation** — [What it is](#what-it-is) · [Feature catalogue](#feature-catalogue) · [The three layouts](#the-three-layouts) · [Measured results](#measured-results)

**Procedures** — [1 Build & load](#1-build--load) · [2 Create an array](#2-create-an-array) · [3 Verify & scrub](#3-verify--scrub) · [4 Failure & rebuild](#4-failure--rebuild) · [5 Grow & shrink](#5-grow--shrink) · [6 Declustered operations](#6-declustered-operations) · [7 Checksums & healing](#7-checksums--healing) · [8 device-mapper & LVM](#8-device-mapper--lvm) · [9 Convert from raid6](#9-convert-from-raid6)

**Reference** — [Knob reference](#knob-reference) · [Deployment checklist](#deployment-checklist) · [Limits & gotchas](#limits--gotchas) · [Test suite](#test-suite)

---

## What it is

raidkm registers as an md personality at **level 71** under the name `raidkm`.
Stock raid4/5/6 stay untouched in the kernel — `km/raid_km.c` is a
copy-and-modify of `raid5.c`, and it reuses raid5's m=2 code paths through a
per-conf `effective_level` field rather than mutating `mddev->level` (which md
core treats as invariant after `md_run`).

Parity is the ISA-L `gf_gen_rs_matrix` Reed–Solomon code for every m. Two
deliberate asymmetries are worth knowing before you deploy:

- **Encode at m=2 is raid6's tuned SIMD.** The RS code's first two rows are
  exactly P=XOR and Q=Σ2ⁱ·Dᵢ over GF(2⁸)/0x11d, so m=2 is computed with
  `raid6_call` for speed while writing *byte-identical* parity — which is why
  the m=2 image is a valid prefix of the m=3 encoding, and why adding a third
  parity stays incremental (above m=3 the Cauchy rows share no prefix, and a
  change of m re-encodes). m≥3 calls `ec_encode_data_*` directly.
- **Decode is one unified path for every m** (`ops_run_compute_km`) — build the
  survivors' decode matrix, invert with `gf_invert_matrix`, apply with ISA-L. On
  CPUs without GFNI, single-failure rows skip ISA-L's scalar code: a row of 0/1
  coefficients runs as a plain XOR and a lost Q at m=2 through raid6's
  `gen_syndrome` (*Fast decode*, `fast_decode`). It is deliberately
  **PSHUFB-free**: never raid6's `*_recov`, never ISA-L's PSHUFB kernels, which
  keeps it clear of the StreamScale patent surface. GFNI decode
  comes straight from `isal_lib` and needs no `raid_isal.ko` — that optional
  override only swaps the m=2 *encode* and does not touch decode.

> **Version pairing.** `raidkm.ko` and the patched mdadm are co-dependent —
> features land across both repos together. Run them as a matched pair: the
> mdadm fork is branch `raidkm-level71` (currently at `24e99c1b`). Stock mdadm
> rejects level 71 outright, and stock `mdadm --examine` will `SIGABRT` on a
> raidkm member — deploy the fork as `/usr/sbin/mdadm`.

---

## Feature catalogue

Status tags: **default** is on unless you turn it off; **opt-in** needs a
create-time or sysfs switch; **scoped** ships with a documented boundary.

### Erasure-coding core

| Feature | What it does | |
|---|---|---|
| Arbitrary k+m<br>`--parity-count=2…8` | Reed–Solomon over GF(2⁸); m=2 uses the raid6 P+Q fast path, m≥3 the ISA-L encoder, m≥4 a Cauchy matrix. **m=3 is the first case stock raid6 cannot do at all.** | shipped |
| GFNI acceleration | Encode and decode select SIMD independently — `ec_encode_data_avx512_gfni` / `avx2_gfni` when the CPU has it, the scalar table-lookup base path otherwise. GFNI's encode win shows at m≥3. Without GFNI, single-failure decodes skip the base path (see *Fast decode* below). | auto |
| Degraded read | Survives up to **m** simultaneous member losses on read; verified 1/2/3-fail on GFNI and base. | shipped |
| Degraded write | Reconstruct the failed data from k survivors, re-encode all parity, write the survivors — validated m=2…5 × 1…m failures (data-only, parity-only, mixed, max-degraded). | shipped |
| m-way scrub | Re-encode-and-compare across all m; detect → repair on both SIMD paths, on healthy *and* degraded arrays. | shipped |

### Integrity & self-healing

| Feature | What it does | |
|---|---|---|
| Native per-block checksums<br>`--checksum=crc32c` | A CRC-32C per 4 KiB block that raidkm computes, stores and verifies itself — no `dm-integrity` stacking. CRCs live in a **reserved region at each member's tail** (~0.1% of capacity) in self-checking pages, served through a bounded demand-paged cache auto-sized to cover the whole region. Reads verify **inline in the bio completion**. | opt-in |
| Checksum-driven self-heal | An integrity-flagged read becomes an **m-erasure reconstruction**: the corrupt block is rebuilt from parity and rewritten, on the read path and on scrub, with mixed data+parity corruption healed in a single pass. **Validated to m=8** — eight silent corruptions in one stripe, deterministically, beyond RAID-Z3's three. | shipped |
| Integrity sources | Detection can come from native checksums, a stacked `dm-integrity`, or T10-PI passthrough. raidkm always supplies the *reconstruction*. | shipped |
| `healed_blocks` | Read-only sysfs counter of repairs performed — the signal to watch on a production array. | always |

### Parity placement

| Feature | What it does | |
|---|---|---|
| Rotating<br>`--layout=rotating` | Generalized left-symmetric: the m-slot parity block rotates one disk per stripe, spreading parity **and normal-read traffic** across all members. The create default. | default |
| Parity-last<br>`--layout=parity-last` | Dedicated tail parity, RAID4-style — data lives on disks `[0, N−m)` and never moves, which is what buys the cheap offline add-a-parity grow. | shipped |
| Declustered<br>`--layout=declustered` | Narrow k+m groups scattered over a wide N-disk pool by a seeded balanced permutation, with **distributed spare columns** instead of one hot spare. Clean-room design-theory combinatorics — same idea as dRAID, no CDDL code. | shipped |

### Reshape — every axis, online

| Feature | What it does | |
|---|---|---|
| Add data<br>`--grow --add-data` | k → k+1, capacity grows, m fixed. Drives the inherited kernel online reshape; EC tables are rebuilt for the new k and the **old-k set kept as `prev_ec_*`** so I/O either side of `reshape_position` is correct. No backup file. | shipped |
| Remove data<br>`--grow --raid-devices=N−1` | The inverse, via the same journaled COW engine walked **backwards**. Array-size-first: shrink the filesystem, clamp with `--array-size`, then reshape. One disk per invocation. | shipped |
| Add parity<br>`--grow --add-parity` | m → m+1 at fixed k. Parity-last appends cheaply (offline recreate, no data movement); rotating relocates everything, so it runs an **online journaled COW reshape** — each band staged out-of-place before its home is overwritten, no backup file, crash-recovered by a plain `--assemble`. | shipped |
| Remove parity<br>`--grow --remove-parity` | m → m−1 (≥2 remain), k and capacity fixed, so every row simply re-encodes in place — no array-size dance. The m=4→3 Cauchy→Vandermonde boundary is handled by the re-encode. Classic layouts only. | shipped |
| Pool expand / shrink<br>`--grow --raid-devices=N′` | Declustered: re-tile each row into more (or fewer) k+m groups at fixed g, m, s. Shrink removes one group's disks per reshape and runs the engine backwards. | shipped |
| Spare-count change<br>`--grow --spare-columns=s′` | Trade capacity against distributed-spare columns in either direction, on the fixed pool. | shipped |
| Crash safety | Every COW reshape journals STAGE→COMMIT→DONE. A power loss mid-reshape is recovered by a plain `mdadm --assemble` replaying the in-kernel journal — raidkm sets `RESHAPE_NO_BACKUP`, so mdadm neither demands a backup file nor runs its critical-section restore. Fault suite: **114 passed / 0 failed** on base and GFNI. Power cut mid-reshape on every member at once: **43 of 43** crashes recovered byte-identical on kernels 6.12 and 7.0. | shipped |

### Consistency & logging

| Feature | What it does | |
|---|---|---|
| Write-intent bitmap | Inherited from raid5.c, works unchanged on level 71: an unclean shutdown resyncs only the dirty bits, and `--re-add` does a bitmap-scoped recovery (measured 17 s vs 171 s full rebuild). A fresh-spare `--add` still does the full rebuild, correctly. The default consistency policy and the only one supported at every m and layout. It narrows the write hole to the resync of the dirty bits but does not close it: a crash followed by a lost member before that resync finishes can corrupt untouched blocks of the stripes that were being written. md refuses to start such a dirty degraded array unless forced, or unless it has a lost list (next row). | available |
| Lost list<br>`--lost-list` | Makes a dirty + degraded start safe instead of refused, and gives the blocks back when the missing member returns: while members are missing and the resync is not done, each row is checked against every surviving parity before its first use, and the 4 KiB blocks that cannot be rebuilt (half-written stripes) are recorded on the members and read as errors (`EIO`) until a write covers them. Nothing rebuilt from a half-written stripe is served. Needs at most half of m members missing (as many parities left over as blocks to rebuild), or a current intent log. Create-time only; costs nothing on the write path; see [procedure 4](#4-failure--rebuild) and Limits. Power-cut harness 2026-11-19: 48 dirty degraded starts at 4+2, none refused, none served wrong data. | new |
| Lost list stash mode<br>`--lost-list=stash` | The lost list plus a stash: a partial-stripe write first writes its new data and a version record (old/new xxh64 of each block it changes -- not a CRC: a filesystem block that ends in its own crc32c has the same crc32c in every version) to m rings of the members it touches (`stash_copies_m`), then the parity, then the data, so a dirty + degraded start puts its half-written stripes right instead of listing them -- no read errors for them, and no wait for the missing member. A 1-block RMW on members without a volatile cache needs no data copy: its record alone, packed with others onto two rings in turn (`stash_rmw1_nodata`, `stash_rec_rotate`). Full-stripe writes and reads cost nothing; a partial-stripe write pays one more ordered write round. Measured 2026-12-15 (8+2, GCP NVMe, write-through): 4 KiB random writes 0.79 of the same array without a stash at QD1, 0.71 at QD32 (0.75 / 0.60 before these changes); 64 KiB 0.88 (0.75); 1 MiB writes not aligned to a row 0.68 (stashed whole); row-aligned 1.00. Create-time only; see [procedure 4](#4-failure--rebuild) and Limits. Suite 2026-11-20 (8+2, one member missing, each of 10 in turn): 0 read errors where the lost list alone had 300, none wrong. With `--lost-list=stash-meta` only metadata writes are stashed, plus partial writes into rows that hold metadata (the metadata-row map), so metadata beside file data is covered too: the setting for host failover after a rack loss. | new |
| md write journal<br>`--write-journal=<dev>` | Closes the write hole by logging each write to a separate (fast) device first. m=2 on a rotating or parity-last array only; refused at m>2 and on a declustered pool (see Limits). Write-through (the default) and write-back (`md/journal_mode`) both replay after a power cut with the data intact and mismatch_cnt 0 (`raidkm-test-journal.sh`: rotating in both modes, parity-last in write-through). | scoped |
| PPL<br>`--consistency-policy=ppl` | **Refused on raidkm** (2026-11-16) at create and assemble. The m-parity extension failed power-cut testing (acknowledged writes lost with every member present), cost 43–72% of write throughput and excluded the bitmap. An array created with PPL by an earlier module comes back with `mdadm --assemble --update=no-ppl`. | refused |

### Management surfaces

| Feature | What it does | |
|---|---|---|
| mdadm | Create, assemble, grow/shrink in every direction, manage. The full-featured path — reshape is **mdadm-only**. | shipped |
| device-mapper | Level 71 rides the in-tree `dm-raid` target with **no new dm target**; a `FEATURE_FLAG_RAIDKM` superblock bit keeps stock dm-raid off a raidkm SB. Create, I/O, degraded, scrub, reassembly and rebuild-via-reload validated 21/21 base + 51/51 GFNI, m=2…6. | no reshape |
| LVM<br>`lvcreate --type raidkm` | Two segtypes — `raidkm` (rotating) and `raidkm_n` (parity-last) — carrying `parity_count`. Includes `lvconvert --repair` and dmeventd auto-repair. An LV is an ordinary cache origin, so lvmcache can front it. | no reshape |
| raid6 ↔ raidkm convert | Stock RAID6 left-symmetric m=2 and raidkm rotating m=2 are byte-for-byte identical on disk, so conversion **moves no data** — it rewrites each member's superblock level+layout and reassembles. Any other layout is refused. | shipped |

### Performance defaults

| Feature | What it does | |
|---|---|---|
| Worker groups | Auto-enabled: total worker threads default to `max(nproc/2, 2)` across one group per NUMA node. Stock ships them off. | default |
| Zero-copy writes<br>`skip_copy` | A full-page-aligned write aliases the stripe-cache page to the incoming bio page instead of memcpy'ing it in — and that copy, not the EC (≈0.6% of write-path CPU), is the dominant cost of a full-stripe write.  Helps full-stripe writes; neutral on partial RMW. | default |
| Parallel sync path | Resync/rebuild fans **multiple stripes per `sync_request`** instead of walking one stripe-window at a time.  A rebuild onto a spare skips it by default: `rk_row_rebuild` (classic layouts) and `rk_dcl_row_rebuild` (declustered population), both on by default, rebuild whole rows instead — see *Flash with a large indirection unit* under Deployment checklist. | default |
| Lockless unplug | `raid5_unplug` releases plugged stripes through the lockless `released_stripes` llist instead of the global `device_lock`. Upstream-ready and mirrored into the perf tree's raid5.c. | default |
| Stripe lanes<br>`stripe_lanes` | Stock md queues, hands out and releases every stripe under one array-wide lock (`device_lock`), so worker threads handling unrelated stripes still wait on each other: 16 KiB random writes stop near 120k IOPS however many workers run, half the CPU spinning on the lock. Each worker group is split into lanes (one per worker by default), each with its own lock and list; a stripe always goes to the same lane (by stripe number, in groups of `stripe_lanes_shift`: 4 neighbouring stripes by default, so a 16 KiB write's stripes reach one worker and its member I/Os merge: 6 of 16 KiB instead of 24 of 4 KiB on a 4+2), a worker takes from its own lane first, then from the longest lane, then from the others (a lane that no one helped drained the free stripe lists of its hashes and their requests waited with the cache mostly free: 4 KiB random write p99 14.7 ms before, 2.2 ms after; `rk_lane_stats` shows the stripes queued per lane and the free list per hash), and a stripe that only needs another pass goes back to its lane without `device_lock`. Stripes parked for the bitmap, intent log, stash, delay, sync or reshape keep the `device_lock` path. 4+2 on RAM members, 16 KiB random writes: 1.5-1.9x at 24 workers, 1.1-1.2x at 12; with the grouping, 16 KiB and 64 KiB random writes run 1.06-1.18x at the same CPU (two hosts) and 4 KiB random writes 0.96-1.01x. Below `stripe_lanes_min_workers` (8) per group the lock is not contended and one hold per batch is cheaper, so the workers use the stock protocol | default |
| Fast decode<br>`fast_decode` | A decode or parity re-encode whose coefficients are all 0 or 1 runs as a plain XOR (the kernel's SIMD `xor_blocks`) instead of GF(2⁸) math: at m≤3 P is the XOR of the data, so one lost data block (from the other data and P) and a lost P take it. At m=2 a lost Q is re-encoded by raid6's `gen_syndrome` (shift and XOR, no table lookup), so one lost member rebuilds with no GF table math. More than one loss, a lost Q or R at m=3 and every m≥4 row (a Cauchy generator, no all-ones P row) keep GF math. Used by default on CPUs **without GFNI**, where the GF path is ISA-L's scalar base code. Measured 2026-11-14 (after the 2026-11-13 benchmarks), `fast_decode=0` against the default, 3 rounds each, on an 8+2 array of 256 MiB brd members in a VM on a Ryzen 5800X host (no GFNI), at the shipping defaults (so declustered population on the row engine): degraded reads **+34%** rotating / **+26%** declustered, rebuild CPU **−58%** at the same rebuild time (the rebuild was I/O-bound), declustered population **+46% at −36% CPU**. `fast_decode` = -1 (default: only without GFNI), 1 always, 0 never; `decode_xor` / `decode_syndrome` / `decode_gf` in `/sys/module/raidkm/parameters/` count the 4 KiB blocks done each way. | default |

---

## The three layouts

Each cell below is one chunk on one member. Columns are physical disks, rows are
successive device rows. This is the single decision that is hardest to change
later, so read it before `--create`.

### parity-last — `--layout=parity-last --parity-count=2`

N=7, m=2. Data sits on a fixed prefix and never relocates; the tail m disks
carry every parity block. That immobility is exactly what makes `--add-parity` a
cheap append — and what concentrates parity read/write traffic on two members.

```
      d0   d1   d2   d3   d4   d5   d6
row 0 D0   D1   D2   D3   D4   P0   P1
row 1 D0   D1   D2   D3   D4   P0   P1
row 2 D0   D1   D2   D3   D4   P0   P1
row 3 D0   D1   D2   D3   D4   P0   P1
row 4 D0   D1   D2   D3   D4   P0   P1
```

### rotating — `--layout=rotating --parity-count=2`

N=7, m=2, the create default. `pd_idx = N − 1 − (row mod N)`, parity occupies
slots `pd_idx … pd_idx+m−1 (mod N)`, data follows. Parity and normal-read
traffic spread over all members. One slot mapping serves both classic layouts —
parity-last is simply the `pd_idx == k` case — so encode, decode and scrub
are layout-agnostic.

```
      d0   d1   d2   d3   d4   d5   d6
row 0 P1   D0   D1   D2   D3   D4   P0
row 1 D0   D1   D2   D3   D4   P0   P1
row 2 D1   D2   D3   D4   P0   P1   D0
row 3 D2   D3   D4   P0   P1   D0   D1
row 4 D3   D4   P0   P1   D0   D1   D2
row 5 D4   P0   P1   D0   D1   D2   D3
row 6 P0   P1   D0   D1   D2   D3   D4
```

There are no spare chunks in this layout — rotating moves *parity*, and every
column of every row is data or parity. A hot spare on a classic array is a whole
device sitting outside the mapping, exactly as in stock md.

### declustered — `--layout=declustered --group-width=6 --spare-columns=2`

N=14, g=6 (4+2), s=2 → `ngroups = (N−s)/g = 2`. Each row holds two independent
4+2 groups (`A*` and `B*`) plus two **spare** columns, all placed by the seeded
permutation.

```
      d0    d1    d2    d3    d4    d5    d6    d7    d8    d9    d10   d11   d12   d13
row 0 AD0   BD3   AD3   BD1   S0    AD1   BP1   AP1   BD2   AD2   S1    AP0   BP0   BD0
row 1 S1    BD2   AD2   BD0   BP1   AD0   BP0   AP0   BD1   AD1   S0    AD3   BD3   AP1
row 2 S0    BD1   AD1   AP1   BP0   S1    BD3   AD3   BD0   AD0   BP1   AD2   BD2   AP0
row 3 BP1   BD0   AD0   AP0   BD3   S0    BD2   AD2   AP1   S1    BP0   AD1   BD1   AD3
row 4 BP0   AP1   S1    AD3   BD2   BP1   BD1   AD1   AP0   S0    BD3   AD0   BD0   AD2
row 5 BD3   AP0   S0    AD2   BD1   BP0   BD0   AD0   AD3   BP1   BD2   S1    AP1   AD1
```

`A`/`B` = group, `D*` = data slot, `P*` = parity slot, `S*` = distributed spare.
Note where the spares land: they are not a disk, they are a rotating set of
columns that visits *every* member — which is why a rebuild writes across the
whole pool instead of funnelling into one replacement.

The permutation drawn here is illustrative of the construction, not the exact
seed your array will get: mdadm runs an acceptance search at create time (float
scoring is userspace-only) and records the winning seed plus geometry in a
per-member on-disk `rkdcl` block; the kernel regenerates the identical
permutation from that seed alone.

> **Constraint C1:** `(N − s) mod g == 0` — groups must tile a row without
> wrapping. mdadm validates it and suggests a legal `--spare-columns` if you
> miss. This is also a capacity-efficiency lever: N=80 takes g=13/s=2
> comfortably, while g=16 would force s=16 and burn 12.5% of the pool on spare.

---

## Measured results

| | |
|---|---|
| **≥ 1.00×** | the better layout vs stock md tuned to raidkm's knobs, on every item, both rebuild items included — 12 × NVMe at equal usable capacity (2026-12-21) |
| **2.08×** | declustered idle rebuild rate vs tuned stock, 12-disk pool, 16 KiB stripe unit; 1.63× under a foreground read while serving 1.2× the read (at the 4 KiB default: 2.05×, and 1.22× at 1.7× the read) |
| **≤ 2%** | throughput and idle rebuild-rate cost of native CRC-32C against the same layout without checksums (2026-12-21) |
| **m = 8** | simultaneous *silent* corruptions healed in one stripe, deterministically |

Method, every workload and the per-round runs: the README's *Benchmark —
raidkm vs stock raid6* and *Benchmark — native checksums*.

### Rebuild — where declustering pays

The declustered rebuild win follows from where the rebuild I/O lands, which
exact per-disk counters make device-count-independent:

| Pool | Rebuild-write funnelling¹ | Survivor read at rebalance² |
|---|---:|---:|
| N=14 g=6 (4+2) | 14.2× | 5.0× |
| N=42 g=10 (8+2) | 42.5× | 9.3× |
| N=80 g=13 (11+2) | 85.0× | 12.6× |

¹ Busiest single disk's write during the rebuild, classic ÷ declustered. The
ratio tracks N — the wider the pool, the more the single-writer bottleneck is
removed.
² Total bytes read off survivors to bring a fresh disk back, copy-from-spare
rebalance ÷ decode rebuild. The ratio tracks g−1, because decode reads g−1
survivors per lost chunk while copy-from-spare reads roughly one disk's worth.

---

## 1 Build & load

The tree is one component of the raidkm mdraid stack — build it through
`mdraid-super`, which assembles all components in the correct order. The steps
below are the direct path when you already have a built `mdraid` sibling.

```sh
# isal_lib.ko's exports come from the sibling mdraid tree
cd ../mdraid   && make          # isal_lib.ko, raid456.ko, …
cd ../md-kmec  && make          # km/raidkm.ko

# userspace; NO_LIBUDEV avoids the libudev build dep
cd ../mdadm && make CXFLAGS=-DNO_LIBUDEV mdadm
```

One source tree builds against four kernel families. The build picks a
`TARGET` from the kernel release (`tools/detect-target.sh`, the one map the
umbrella Makefile and the ABI check also use) and force-includes the matching
`compat/compat-*.h` shim, so the verbatim raid5.c fork compiles against each
kernel's personality API unchanged:

| `TARGET` | Selected when | md headers | Personality API |
|---|---|---|---|
| `rhel10` | `.el10` (10.3) | built mdraid tree | `md_submodule_head` style |
| `rhel102` | `.el10_2` | `md-rhel102/` | as rhel10; the 10.2 kernel's own headers (10.3 moved `struct bitmap_operations`, which the ABI check pins for both). The umbrella builds only isa-l from the fork there, as on RHEL 9 |
| `rhel9` | `.el9` (9.7 and earlier) | `md-rhel9/` | `md_submodule_head` style (level from `head.id`) |
| `rhel98` | `.el9_8`, or forced | `md-rhel98/` | as rhel9; 9.8 moved `struct mddev`. Force it for a 9.8-based kernel whose release lacks `.el9_8` (CentOS Stream 9, a local build) |
| `ubuntu2604` | `7.0.0-<abi>-<flavour>` | `md-ubuntu2604/` | Ubuntu 26.04: md core is builtin and stock, so raidkm compiles against the stock 7.0 headers. Flavours checked against their BTF: generic, aws, azure, azure-fde, gcp, gke, ibm, oracle, vmware, oem, nvidia, nvidia-bos |
| `vanilla` | anything else | `md-vanilla/` | mainline, Debian 6.12, Ubuntu before 26.04 |

Any other 7.x kernel, the Ubuntu `realtime` (PREEMPT_RT) flavour included, is
refused: its `struct mddev` differs, and the 6.12 headers would build a wrong
module. Override with `make TARGET=rhel10|rhel102|rhel9|rhel98|ubuntu2604|vanilla` —
useful against a KDIR whose release string lacks the distro suffix, e.g. a
locally-built debug kernel. RHEL 9 is production-grade: the 12-suite matrix
passes 211 checks under KASAN + lockdep with zero splats.

```sh
# load — the async_tx family is not pulled in by raid6_pq alone
for m in async_tx async_memcpy async_xor async_pq async_raid6_recov raid6_pq; do
        modprobe $m
done
insmod ../mdraid/isa-l/isal_lib.ko
insmod km/raidkm.ko
```

`isal_lib.ko`'s exported symbols are prefixed `isal_lib_`, so the module
coexists with any other out-of-tree module that vendors the same ISA-L code
under the upstream names.  Without the prefix the two collide on thirteen
symbols and the kernel refuses whichever loads second
(`exports duplicate symbol ... (owned by ec)`), leaving `raidkm.ko` unloadable
on that node.  The rename is a build-time macro, so source and command lines
are unchanged — the prefix shows up only in `nm` output.

---

## 2 Create an array

On the CLI, placement and count are separate knobs: `--layout=` chooses where
parity goes, `--parity-count=` chooses how much of it there is. Data disks =
`raid-devices − m`.

| Option | Meaning | Default |
|---|---|---|
| `--level=raidkm` | level 71 (also accepts `71`) | — |
| `--parity-count=N` | parity disks m, 2…8 (alias `--parities`) | `2` |
| `--layout=` | `rotating` · `parity-last` (aliases `dedicated`/`fixed`) · `declustered` | `rotating` |
| `--checksum[=crc32c]` | native per-block CRC-32C + self-healing (alias `--integrity=crc32c`) | off |
| `--group-width=g` | declustered: stripe width g = k+m, 3…255 | required for declustered |
| `--spare-columns=s` | declustered: distributed-spare columns per row, 1…127 | smallest legal value |
| `--dcl-nbase=n` | declustered, advanced: base permutations, 1…64 | chosen by search |
| `--dcl-seed=x` | declustered, advanced: pin the acceptance-search seed | chosen by search |

```sh
# 3 data + 2 parity (m=2 → the raid6-equivalent fast path), rotating
mdadm --create /dev/md70 --level=raidkm --parity-count=2 \
      --raid-devices=5 --chunk=64 /dev/ram{0,1,2,3,4}

# 4 data + 3 parity (m=3) — the first geometry stock raid6 cannot express
mdadm --create /dev/md70 --level=raidkm --parity-count=3 --layout=rotating \
      --raid-devices=7 --chunk=64 /dev/ram{0,1,2,3,4,5,6}

# 3 data + 4 parity (m=4, Cauchy matrix), dedicated tail parity
mdadm --create /dev/md70 --level=raidkm --parity-count=4 --layout=parity-last \
      --raid-devices=7 --chunk=64 /dev/ram{0,1,2,3,4,5,6}

# m=2 with native per-block checksums + self-healing
mdadm --create /dev/md70 --level=raidkm --parity-count=2 --checksum=crc32c \
      --raid-devices=5 --chunk=64 /dev/ram{0,1,2,3,4}
```

```sh
# declustered: 14-disk pool, two 4+2 groups per row, 2 spare columns
mdadm --create /dev/md0 --level=raidkm --parity-count=2 \
      --layout=declustered --group-width=6 --spare-columns=2 \
      --raid-devices=14 /dev/sd[b-o]

# same, with native checksums — the CRC region stacks after the rkdcl block
mdadm --create /dev/md0 --level=raidkm --parity-count=2 \
      --layout=declustered --group-width=6 --spare-columns=2 --checksum \
      --raid-devices=14 /dev/sd[b-o]
```

> **Choose s deliberately.** `--spare-columns` defaults to the smallest legal
> value, which is *not* the resilient choice: **`s ≥ m` is what lets the pool
> absorb m concurrent failures**, because population consumes one spare column
> per failed member. Spare columns are also the only capacity you can trade back
> later (`--grow --spare-columns=s′`), but an increase is a capacity-shrinking
> reshape, so it needs the array-size-first dance.

`--detail` / `--examine` report `Raid Level : raidkm`, `Layout : rotating` (or
`parity-last`), and `Parity Count : <N>`.

### Deprecated packed layout form

The older `--layout=N` (parity-last) / `--layout=Nr` (rotating) form, which
crammed m into `--layout`, is still accepted for back-compat but prints a
warning. Note the default flipped with the new syntax: omitting `--layout` now
means **rotating**, where it used to mean parity-last — but a bare `--layout=2`
still means parity-last as before.

Internally raidkm packs both knobs into the standard v1.x superblock `layout`
field — low byte carries m, bit `0x100` selects rotating, `0x200` native
checksums, `0x400` declustered (with g and s in the high bits). No
raidkm-specific superblock code is needed; md core round-trips level 71 and the
packed layout through v1.2 unchanged. That packing is an implementation detail
you never type.

---

## 3 Verify & scrub

```sh
mdadm --detail /dev/md70          # Raid Level : raidkm · Layout : rotating · Parity Count : 3
mdadm --examine /dev/ram0         # per-member view (needs the fork — stock mdadm aborts)
cat /proc/mdstat                  # resync / reshape / populate progress
cat /sys/block/md70/queue/optimal_io_size   # = k × chunk, the data row width
```

```sh
echo check  > /sys/block/md70/md/sync_action    # verify, count mismatches
echo repair > /sys/block/md70/md/sync_action    # verify and rewrite parity
cat /sys/block/md70/md/mismatch_cnt             # must be 0 on a healthy array
cat /sys/block/md70/md/healed_blocks            # checksum-driven repairs performed
```

The scrub is an m-way re-encode-and-compare, and it runs on a degraded array
too. With native checksums enabled it is also a self-heal pass: a silently
corrupt block detected by CRC is reconstructed from parity and rewritten rather
than merely counted, with mixed data+parity corruption healed in a single pass.
`healed_blocks` advancing on a production array is the signal that a member is
rotting — check SMART before it becomes a rebuild.

---

## 4 Failure & rebuild

A raidkm array tolerates **m** simultaneous member losses for both reads and
writes. Classic layouts rebuild onto a replacement; declustered arrays do
something different — see [procedure 6](#6-declustered-operations).

```sh
mdadm --stop /dev/md70
mdadm --assemble /dev/md70 /dev/ram{0,1,2,3,4}

# up to m members missing: --run assembles anyway, reads reconstruct
mdadm --assemble --run /dev/md70 /dev/ram{0,1,2,3,4}
```

```sh
mdadm /dev/md70 --fail /dev/ram2 --remove /dev/ram2
mdadm /dev/md70 --add  /dev/ram5      # hot spare → rebuild starts

# bitmap-scoped recovery of a member that was only briefly absent
mdadm /dev/md70 --re-add /dev/ram2    # dirty bits only, not a full rebuild

# pre-emptive migration of a still-working but suspect member
mdadm /dev/md70 --replace /dev/ram2 --with /dev/ram5
```

Recovery reconstructs data via decode and parity via re-encode, and works while
the array is *still degraded* — a spare added to a 2-of-3-lost array rebuilds
correctly. With a write-intent bitmap, `--re-add` of a briefly-absent member
resyncs only the dirty regions; a fresh-spare `--add` correctly falls back to a
full rebuild rather than wrongly scoping it.

### A dirty array with a member missing (`--lost-list`)

A host that crashes mid-write leaves the array dirty; if a member is also
missing when it starts again (a rack or a fabric path gone with the host), md
refuses the start, because a half-written stripe would rebuild the missing
member's blocks wrong. An array created with `--lost-list` starts anyway when
at most half of m members are missing (one at m=2 or 3, two at m=4 or 5), or any
number up to m with a current intent log (next section):

```sh
mdadm --create /dev/md70 --level=raidkm --parity-count=2 --layout=rotating \
      --raid-devices=10 --bitmap=internal --lost-list /dev/nvme{0..9}n1

# after a crash, one member gone: no --force (--run as for any degraded start)
mdadm --assemble --run /dev/md70 /dev/nvme{0..8}n1
cat /sys/block/md70/md/rk_lost        # count, rows_verified, torn_blocks, eio_reads ...
cat /sys/block/md70/md/rk_lost_list   # "member member-sector" per listed 4 KiB block
```

Each row past the resync point is checked against every surviving parity the
first time anything touches it (a read, a write, a discard or the resync pass);
the blocks that do not agree are written to the list on every member before the
row is used. A read of a listed block fails with `EIO`; a write that covers the
whole block takes it off the list. A two-parity array with two members missing
is still refused: no parity is left to check with. Assembled `--readonly`, the
array keeps what it finds in memory and writes it out before the first write.

A write that takes blocks off the list returns when the list without them is on
the members, their caches flushed first, so it reads back after a crash right
behind it too. **Releases up to md-kmec 9c086e3 saved the shorter list up to 5
seconds later**: after a second crash in that time such a block read as `EIO`
although its write had returned. They did not flush the members before that save
either, so on drives without power-loss protection the block could also read as
old data (found in the code, not seen).

With `--snapshots` (both at create) the list works on the rows as they lie on the
members, so the origin and the snapshots that share a row share its entries, and a
listed block reads as `EIO` in each of them. A write into such a row copies it for
the origin: the readable blocks are copied, the listed ones the write does not
cover are listed for the copy too (`cow_lost` in `md/rk_snap`), and the snapshot
keeps the old row as it was. The copy's entries are never restored from a member that
comes back -- the snapshot's are -- so where that matters, bring the member back
before writing. (One case less: a snapshot made in the few milliseconds in which a
write to a listed block waits for its row check keeps that block unreadable even if
the member returns.) Destroying a snapshot takes the entries of its own rows off
the list.

To see which files the blocks belong to, `tools/raidkm-lost-files.py /dev/md70`
reads the list and the ext4 or ldiskfs on the array (it may be mounted) and prints,
per file, the damaged bytes; for a Lustre OST object that is the file's FID and the
bytes of the file, with the path when a client mount is given
(`--client-mount /mnt/lustre`), else the `lfs fid2path` command to run on a client.
Free space, preallocated space and filesystem metadata are told apart. With
snapshots it answers for the array; `--snapshot NAME` for one of them.

Half of m, because the check needs as many parities left over as data blocks it
rebuilds. With fewer (m=3 and two missing: one left over) some half-written
stripes agree with everything that can be read: a 4 KiB write whose data and P1
reached the disks but not P0 and P2, for example, rebuilt two blocks nobody
wrote, on 7+3 (2026-11-30). **Releases up to md-kmec 0ede678
start such an array (m >= 3, more than half of m missing, no current intent
log) and can return wrong data from it.** At m=2 with one missing no single-block
write has that shape. A second hole was in every release up to
0ede678 at any m: once a row was checked, a block of *another* member that then
failed to read was rebuilt even from a half-written stripe (8+2, one missing:
wrong data, 2026-11-30). Now it reads as `EIO` unless the stripe was found whole.
Three more there, also found on 2026-11-30: a crash while the intent log's recovery
was rewriting parity, then a start without the log (the list was on disk only
afterwards; 8+2, one missing); a member re-added after a second crash, which could
be given back blocks written since the first (a test had 10 stale blocks in 8 re-adds);
and a new disk, or a member that was still being rebuilt when the host crashed,
taken for the old one when it was restored from. If more members fail after the start
and pass half of m, the resync is given up, rows already checked whole stay
readable, and the other unchecked rows list the missing blocks whole when they
are used. Such an array is refused again after a clean stop too, until a member
is back. (`md_mod.start_dirty_degraded=1` starts it; blocks that cannot be
checked then read as errors.) Two limits there: the list holds 32512 blocks; and
with two data members missing, listed blocks are not restored when they return --
they read as errors until overwritten, even those that were intact.

A full list. A crash tears only the stripes it had in flight -- hundreds of
blocks, not tens of thousands -- so the list fills only when parity was never
right, as over members that held data and were joined with `--assume-clean`
(mdadm refuses `--lost-list` with `--assume-clean` when it finds data on the
members; all-zero members and `--write-zeroes` are fine, and `--force` skips the
check for a re-create over an intact array).  The same goes for `--row-map`,
which leaves out the initial sync: rows never written are not checked
(`rows_unwritten` in `md/rk_lost`), but in a row written in part before the crash
the blocks nobody wrote cannot be told from torn ones, so over old data they are
listed too -- errors on blocks that hold nothing, never wrong data.  mdadm refuses
`--lost-list --row-map` over members (or spares) that hold data, unless
`--write-zeroes` or `--force` is given.  A rebuild skips the rows never written, so
a used replacement disk keeps its old data there: `mdadm --add` warns, zero the disk
first (`blkdiscard -z`). When the resync cannot list a torn row
because the list is full, it is given up as above (`the resync is given up` in
the log): the rows past the resync point stay checked before use, and a block
that cannot be listed reads as an error. Then:

- the member that dropped out with the crash, re-added (`mdadm --re-add`), is
  taken back: its recovery restores the listed blocks from it, which empties the
  list, and lists and restores the torn rows past the point as it gets to them;
  after it, the resync runs again with every member and the array is clean.  If
  it leaves the array during that recovery, it is taken back again, and what is
  still listed for it is restored; but the torn rows its new recovery lists past
  the point are final then (they read as errors, never as wrong data), so with
  many such rows the list can fill again and the recovery stop;
- a new disk is refused until then, also once a write has made a little room in
  the list, and also after the array is stopped and assembled again (the list
  keeps the give-up: `the list was full` when it starts; `a new member cannot be
  rebuilt until a whole resync` in the log, the
  disk stays a spare): every torn row's missing block would have to be listed
  before it is rebuilt.  So is a member that dropped out at an earlier crash: its
  blocks are not restored, they would fill the list too.  Without the old member,
  copy the data off: what can be read is right, the rest reads as errors.

After the array is stopped and assembled again, raidkm can no longer tell the
member that dropped out with the crash from one of an earlier crash: any member
re-added into its own slot is taken then. Its listed blocks from before the
restart are restored; blocks listed after the restart are final (they read as
errors, never as wrong data), so if many rows are still unchecked its recovery
can fill the list again and stop. Re-add the member before restarting the array
when you can.

One case still freezes: writes that change part of a listed block make it final
(it stays an error), and a list full of final blocks leaves the returning
member's recovery no room either, so it stops at the next torn row. Copy the
data off then.

When the missing member comes back (`mdadm --re-add`, the same disk), its own
copy of each listed block is the right data, unless a write touched the block
meanwhile: raidkm rewrites that stripe's parity from it before recovery gets
there, and the block reads again (`restored` in `md/rk_lost`). This holds only
for a member that dropped out with the crash: one that had failed earlier is
behind, and nothing is restored from it; nor from a new disk in its slot.

With `--lost-list=stash` most of those blocks never get listed. Each
partial-stripe write first puts its new data and a version record on the
members it touches (a 32 MiB ring per member, after the list), then writes
the parity, then the data. At the dirty start raidkm reads the rings, tells
the version of every block of a half-written stripe by its hash, solves the
stripe at the new version (or else the old one) and writes it back before the
array is used. The row check then finds those stripes whole. What is left on
the list are stripes the stash does not cover (full-stripe writes cut in
flight) or cannot solve.

**Releases up to md-kmec ed508b6** have two wrong-data holes in the stash
(2026-12-01): a solved record took off the list every block of its stripe,
also one an *earlier* crash had listed, which then read as whatever the
stripe decoded to; and on members with a volatile write cache, an acked but
not yet flushed write that carries no record (a full-stripe write; with
`stash-meta` also file data), followed by a stashed write in the same stripe
cut between its parities, was solved with the lost old column. Now only what
this start listed is taken back, and a stashed write over such a write waits
for a flush of the members first (`preflushes` in `md/rk_stash`). When both
missing members held data of one stripe, the first one back is restored
together with the second (until then its block stays listed); those releases
kept the first one's block listed for good.

```sh
mdadm --create /dev/md70 --level=raidkm --parity-count=2 --layout=rotating \
      --raid-devices=10 --bitmap=internal --lost-list=stash /dev/nvme{0..9}n1
cat /sys/block/md70/md/rk_stash   # stripes stashed; at a start: found, applied_new/_old, unsolved
```

`--lost-list=stash-meta` stashes only the writes a filesystem marks as
metadata (`REQ_META`: every jbd2 journal block, so ext4/ldiskfs journal replay
at mount never meets a listed block), plus any write to a 4 KiB stripe that
may still hold a live record. File data writes cost nothing; on NVMe under
ext4, metadata-heavy work pays one ordered write round per journal write.
This is the setting for arrays that must fail over to another host after a
rack loss (see the rack-loss recommendation).

stash-meta also keeps the **metadata-row map**: a persistent bit per row,
set by the first `REQ_META` write into the row (the bit is on every member
before that write goes in place), and a partial file-data write into a marked
row goes through the stash too.  Without it, a torn file-data write could
leave a directory, extent or inode-table block on the missing member
unreadable.  Few rows hold metadata (0.07-0.45% of rows on ext4, fresh and
aged), so it costs nothing measurable.  User space never sets `REQ_META`, so
mark what mkfs wrote once, right after the format:

```sh
mkfs.ext4 /dev/md70                       # or mkfs.lustre ... /dev/md70
tools/raidkm-stash-seed.sh /dev/md70      # superblocks, GDT, bitmaps, inode tables, journal, root, lost+found
grep -o 'map [a-z]* rpb [0-9]* map_bits [0-9]*' /sys/block/md70/md/rk_stash
```

XFS works the same way: the kernel marks every XFS metadata read and write
`REQ_META` (every buffer, and every log write, so log recovery at mount
never meets a listed block either).  The seed tool recognises XFS and marks
every block that is not free space (`xfs_db freesp`): right after
`mkfs.xfs` that is exactly what mkfs wrote -- the AG headers and btree
roots, the internal log and the root inode chunk.  Run it before the first
mount; run later, it also marks rows that hold file data, which costs speed
(their partial writes are stashed), never data.  As on ext4, every log
write is stashed, so fsync-heavy work pays the ordered write round.

```sh
mkfs.xfs /dev/md70
tools/raidkm-stash-seed.sh /dev/md70      # AG headers + btree roots, log, root inode chunk
```

#### All parity missing after a crash: the intent log (`--intent-log`, experimental)

With m members missing at a dirty start (two dark racks on 8+2), no parity
is left to check a row with, so the lost list refuses the start.  The intent
log makes that start possible: before any write or discard goes to the
members, a small entry (array range, length) goes to the log devices (m + 1 of them, 17 at most: any m racks may be dark and one is left), and it
dies once the write has returned (and, with volatile member caches, a member
flush has followed).  At a dirty start raidkm lists the missing members'
blocks of every stripe a live entry touches, rewrites the present parity of
those stripes from their data, and knows every other row is whole.  Nothing
is told apart by hash or by elimination: a stripe in the log is listed, the
rest is consistent.

```sh
# three small devices, one per rack (64 MiB or more each; a partition is fine)
mdadm --create /dev/md70 --level=raidkm --parity-count=2 --layout=rotating \
      --raid-devices=10 --bitmap=internal --lost-list=stash-meta \
      --intent-log=/dev/disk/by-partlabel/il-r1,/dev/disk/by-partlabel/il-r2,/dev/disk/by-partlabel/il-r3 \
      /dev/nvme{0..9}n1
# an existing array (stopped): add it at assembly
mdadm --assemble /dev/md70 --update=intent-log --intent-log=<the same list> /dev/nvme{0..9}n1
# every start names the devices (or: intent-log=<list> on the mdadm.conf ARRAY line)
mdadm --assemble --run /dev/md70 --intent-log=<the same list> <members>
```

- The devices get a header (array UUID, the log's nonce); a device that is
  not this array's log is left out, and the array starts on the others.  A
  start needs only one log device that was current: two dark racks may take
  two of the three.
- Which devices are current is kept on the members (the lost list).  A log
  device that fails a write stops being current before the write counts;
  with none left the log goes off and writes go on without it.  A start
  without the log devices records, before its first write, that the log is
  no longer current: a later dirty start with more than half of m
  missing is refused until the
  log is current again -- from the next start with its devices if the array
  is clean then, else once that start's resync has finished.  A start that
  is refused records nothing: name the devices and start again.
- Cost: one small FUA write per group of writes to every log device; on
  partitions of member drives (one per rack) rand-4K at 0.97-1.03x of stock
  with rk_batch_flush, fsync 0.92-0.99x (GCP, 2026-11-29).
- What it gives up: every block of a stripe in the log is listed, finished
  writes included: about the stripes in flight (PLP members) or the last
  il_flush_ms of writes (volatile caches) read `EIO` until a rack returns.
  Never wrong data.
- Not with a declustered layout, not during a reshape (refused), not for
  REQ_NOWAIT writes.  `md/rk_lost` shows the log's state at a start in the
  kernel log ("intent log ... live entries ... stripes settled").

> **The exposure window is the thing to shorten.** A classic rebuild funnels
> every reconstructed byte onto the one replacement disk, so rebuild time is
> capped by a single disk's write speed no matter how wide the array — and the
> array stays degraded, and exposed to the next failure, for the whole of it.
> Declustering spreads those writes over every survivor: the busiest disk's
> rebuild write shrinks by a factor that tracks N (85× at N=80, per-disk
> counters under [Measured results](#measured-results)), and a 12-disk pool
> already rebuilt 2.08× faster than tuned stock (16 KiB stripe unit; 2.05× at
> 4 KiB, 2026-12-21); no wider pool has been timed against the current
> release. If your pool is wide, that is the argument for
> `--layout=declustered`, and it must be made at create time.

---

## 5 Grow & shrink

raidkm's `--grow` is **role-tagged**: each disk you list is added in the named
role, so you never compute the new device count yourself. Reshape is mdadm-only
— the dm/LVM path is gated off in the kernel.

| Command | Effect | Mechanism |
|---|---|---|
| `--grow --add-data <disks>` | add data disk(s) — capacity grows, m fixed | online kernel reshape, no backup file; both classic layouts |
| `--grow --raid-devices=N−1` | remove one data disk — capacity shrinks, m fixed | online backward COW; `--array-size` clamp first; one disk per invocation |
| `--grow --add-parity <disks>` | m → m+1, k fixed | parity-last: offline recreate. rotating: online COW reshape, one disk per run |
| `--grow --remove-parity` | m → m−1 (≥2 remain), k and capacity fixed | online COW re-encode in place; classic only, declustered refused |
| `--grow --raid-devices=N′` | declustered: widen or shrink the pool | online COW, re-tiles each row; shrink = one group per reshape |
| `--grow --spare-columns=s′` | declustered: change spare capacity, either direction | online COW on the fixed pool |

### Add capacity

```sh
mdadm --grow /dev/md70 --add-data /dev/ram5              # k=3 → 4, m unchanged
mdadm --grow /dev/md70 --add-data /dev/ram5 /dev/ram6    # k=3 → 5

# traditional stock forms — an untagged grow with explicit --raid-devices
# means "add capacity", so raidkm treats it as --add-data
mdadm --grow /dev/md70 --raid-devices=5 --add /dev/ram5  # one-line
mdadm /dev/md70 --add /dev/ram5 /dev/ram6                # …or add spares first
mdadm --grow /dev/md70 --raid-devices=6                  # …then grow into them
```

A bare `--grow --add <disks>` with **no** `--raid-devices` keeps the raidkm
shorthand of adding **parity**. An explicit `--add-data`/`--add-parity` always
wins, so use those when you want to be unambiguous.

Adding a data disk changes the stripe width, so every block relocates — a true
restripe, inherently O(data). The array stays readable and writable throughout
and needs no backup file, because the wider new layout writes behind the old
layout's read frontier. A crash resumes from the `reshape_position` checkpoint.

Because k changes, the ISA-L matrix and tables are rebuilt for the new k while
the old-k set is kept as `prev_ec_*` and selected per stripe, so I/O to pre- and
post-frontier stripes uses the right geometry for the whole reshape. Validation
for this deliberately used *degraded-read-after-grow*, not just scrub — scrub
masks a stale-table bug that a degraded read exposes.

> **Remember the filesystem.** After a grow that changes k the stored
> stride/stripe_width are stale and every write lands off-row — `mdadm --grow`
> prints the exact `tune2fs` refresh command, which is metadata-only.

### Add parity

```sh
# rotating: online, journaled COW reshape — one parity disk per run
mdadm --grow /dev/md70 --add-parity /dev/ram5             # m=2 → 3

# parity-last: offline recreate, no data movement, several at once
mdadm --grow /dev/md70 --add-parity /dev/ram5 /dev/ram6   # m=2 → 4

# fallback for kernels without the COW engine (offline, windowed, resumable)
MDADM_RAIDKM_OFFLINE_ADDPARITY=1 \
  mdadm --grow /dev/md70 --add-parity --backup-file=/var/tmp/rk.bak /dev/ram5
```

**Parity-last** keeps data on a fixed prefix and never relocates it, so adding
parity only appends a disk and recomputes parity. There is no in-kernel online
reshape for a parity-count change — it would alter `max_degraded` — so mdadm
does it offline but data-preserving: stop, recreate at the new m with the same
device order, `data_offset`, UUID and name, then let normal resync recompute
parity while the array is online. Usable throughout, but **not fully
fault-tolerant until the resync finishes**, and the brief stop+recreate is not
crash-safe. On non-identical disks the recreate must reuse the original
`data_offset`.

**Rotating** moves every block when m changes, so there is no cheap append.
raidkm drives an online journaled COW reshape entirely in the kernel: add the
disk, then migrate one band at a time, staging each band's new-geometry stripe
out-of-place in the metadata gap below a constant `data_offset` and journaling
STAGE→COMMIT→DONE before overwriting the band's home. Because no live block is
overwritten until its new copy is durably staged, correctness is
placement-agnostic — the read/write location-aliasing race that sank an earlier
in-place attempt is structurally impossible. `k` is unchanged, so `array_size`
and `data_offset` stay constant; only m (hence `max_degraded` and the parity
placement) changes.

To add a **hot spare** (not part of the array yet), use MANAGE-mode `--add`
without `--grow`: `mdadm /dev/md70 --add /dev/ram5`.

### Shrink

```sh
# 1. shrink the filesystem first, then clamp the array
mdadm --grow /dev/md70 --array-size=<kb>      # mdadm prints the exact value on refusal
# 2. now remove the disk
mdadm --grow /dev/md70 --raid-devices=4

# the freed member becomes a spare — zero it before reuse
mdadm /dev/md70 --remove /dev/ram5
mdadm --zero-superblock /dev/ram5
```

Every shrink is the same engine walked **backwards**: the narrower geometry
packs data deeper per disk, so the walk starts at the end and every home write
lands strictly below the still-live old rows — no backup file, no `data_offset`
shift. A mid-shrink stop or power loss recovers by plain `--assemble`, which
resumes the descending walk. Native-checksum arrays are included (band
verify-src plus CRC re-key).

> **Departing members are not auto-zeroed.** They hold a readable pre-shrink
> copy, and a member failure before you remove them will legitimately pull them
> back in as hot-spare rebuild targets. `--remove` and `--zero-superblock` them
> as part of the procedure, not later.

### A band that will not read

A reshape reads each band through the old geometry. If a block there fails its
CRC and parity cannot repair it, that band fails and the reshape stops
advancing. It waits before each retry, 10 ms doubling to 1 s, and logs the
first failure of a run of retries, then at most 3 lines a minute. To heal the
block, read that region through the array: `check` and `repair` cannot run
while the reshape is pending. Once the block reads, the reshape continues by
itself; until then it costs one retry a second. Modules before md-kmec 845a2b4
retried every ~12 ms with a quiesce of the whole array each time.

---

## 6 Declustered operations

A declustered array does not rebuild onto a single replacement. It **populates**
the lost content into the distributed spare columns, and later **rebalances** it
onto a fresh disk. Two distinct steps, each independently crash-safe.

### Population — rebuild into the spare

```sh
echo <failed-index> > /sys/block/md0/md/rk_dcl_populate
cat /sys/block/md0/md/rk_dcl_populate     # populating <X> -> spare <j> mark A/B

# or arm it automatically the moment a member fails (off by default, not persisted)
echo 1 > /sys/block/md0/md/rk_dcl_auto
```

Population runs as a raidkm-owned sync action with a crash-safe journaled prefix
mark (FUA + PREFLUSH every 16 MiB), so a power loss mid-rebuild resumes from the
mark on the next assembly. Up to `s` failures can be populated **sequentially**,
one at a time. Because a spare column can rotate onto *another* failed disk, the
slot→disk map resolves through the active assignments as a chain of redirects;
the on-disk journal is adaptive v2/v3 so an older module fails *closed* rather
than silently dropping an assignment.

### Rebalance — migrate back to a fresh disk

```sh
mdadm /dev/md0 --add /dev/sdp        # copy-from-spare onto the replacement
```

The array copies the already-reconstructed content straight from the distributed
spare onto the new disk: 16 parallel workers, **no GF decode**, and the array is
*never degraded* during it — reads are served live from the replacement below
the copy mark and from the spare above it, split at a strict-journaled per-band
mark. That is both faster and safer than a decode rebuild, and it falls back to
the validated decode leg on any persistent copy fault. When it completes the
spare columns are freed and the pool is whole again.

### Pool and group-geometry reshapes

```sh
mdadm /dev/md0 --add /dev/newdisk...        # add the new pool disks as spares
mdadm --grow /dev/md0 --raid-devices=N'     # widen the pool: more k+m groups per row

mdadm --grow /dev/md0 --add-parity <disks>  # m → m+1 (g → g+1); one disk per group
mdadm --grow /dev/md0 --add-data   <disks>  # k → k+1 (g → g+1); capacity grows
mdadm --grow /dev/md0 --spare-columns=s'    # s → s', either direction
mdadm --grow /dev/md0 --raid-devices=<N-g>  # pool shrink: remove one group's disks
```

Group width g, parity m and spare count s stay fixed across a pool expansion —
only the pool size and the permutation change, so `(N′ − s) mod g == 0` must
still hold and mdadm checks it. mdadm runs the acceptance search for the new
permutation seed, then the kernel migrates one band at a time, COW-staged and
journaled.

While the migration walks the array, the not-yet-migrated region is served by
**old-geometry stripes** — each stripe carries its own geometry (old group
width, old parity count, old EC tables), so concurrent reads and writes on
either side of the frontier are correct. That is the same mechanism as pool
expansion's dual permutation maps, applied on a different axis. Native-checksum
arrays run all of these online too: CRC store/verify is keyed by the stripe's
own geometry, and the band's CRC re-key runs inside the migrating row's
claim/quiesce bracket, so concurrent I/O never sees a stale key.

---

## 7 Checksums & healing

Enable with `--checksum` at create time — the reserved region is carved then, so
it is not a later switch. It composes with every layout, declustered included.

**Where the CRCs live.** Each member's tail carries a reserved region, about
0.1% of capacity, holding a CRC-32C per 4 KiB block in self-checking pages —
per-page CRC plus a generation trailer, so a rotted region page is *detected and
dropped, never trusted*. On a declustered array both reserves stack in the tail:
the `rkdcl` metadata block first, then the CRC region one chunk past the data
area.

**How reads verify.** Inline in the bio completion — a lock-free expected-CRC
lookup plus `crc32c`, no thread handoff — including a verified chunk-aligned read
bypass that serves an in-chunk read straight from the mapped disk without
touching the stripe cache. A fast-path mismatch is *never* trusted: it is
rechecked through the stripe cache before the self-heal fires. That read-first
design is what buys 100.0% of baseline random read; before it, random read sat
at 37%.

**Keying, and why it matters on a declustered pool.** CRCs are keyed by the
*physical pool disk* a block lives on, not its logical slot, so a block served
through the distributed-spare redirect still verifies against the disk it was
actually read from. The copy-from-spare rebalance *migrates* each block's CRC
alongside the bytes rather than recomputing it — so a torn or rotted copy is
copied verbatim but its original CRC travels with it, and the first read of the
new disk detects the mismatch and heals by decode.

**Cache sizing.** The region is served through a bounded demand-paged cache,
auto-sized at array start to cover every member's whole CRC region — roughly one
page per 4 MiB of member capacity — clamped to ~1.6% of RAM with a logged hint
when a huge array is clamped below full coverage (past ~16× RAM of total member
capacity). Undersizing costs region-page faults, never correctness; override
with `raidkm_csum_cache_pages`. Below full coverage, small random writes pay
for it: a 4 KiB write touches the CRC page of every member at that offset, and
each one not resident is read in (a write stripe's pages in one parallel batch)
while cold dirty pages are written back in batches. Measured on 4+2 over
virtio NVMe, random 4K writes: full coverage ~27-31K IOPS (= no checksums),
42% coverage 10.7K, 10% coverage 7.8K (before 2026-11-07: 2.8K and 2.2K —
one synchronous read per fault and one synchronous write per evicted page).
A follow-up that also batches what each stripe's group read missed measured,
on a second, slower rig (RHEL 10.2 guest): 10% coverage 5.1K -> 7.8K, 42%
coverage 7.3K -> 10.5K. Sequential writes are unaffected. If
random-write speed matters, keep the cache at full coverage: set
`raidkm_csum_cache_pages` to the "full region coverage" figure the clamp hint
logs, RAM permitting. At a stop the stats line `native csum cache: N region
page reads, ... evicted, M epoch passes` shows whether the cache was evicting
(and how many write-back epochs closed while it did).

> **Crash semantics — know what you bought.** Native checksums recompute CRCs
> over the resync window after an unclean shutdown. That is the same class of
> guarantee as `dm-integrity` *bitmap*; dm-integrity *journal*'s crash-atomic
> tags are strictly stronger, paid for in write cost. If torn-write atomicity across power loss is a requirement, native
> checksums are not the mechanism to reach for.

**After a crash.** CRCs reach the disk lazily, in write-back passes: about
100 ms after the last write (`raidkm.csum_epoch_quiet_ms`), and at least every
5 s under steady writes (`raidkm.csum_epoch_max_ms`), the module writes back
every CRC page changed since the last pass and flushes the members' caches.
md may mark the array clean only after such a pass: an idle array shows
`clean` a little later than a plain one (writing `clean` to `array_state`
returns EBUSY until then), and a crash of an idle array needs no resync. A
write-intent bitmap keeps a chunk's bit set until the pass that wrote its CRCs
back, so a crash while the array is `active` resyncs the chunks the bitmap
marks (without a bitmap every row with data; with the row map only those),
re-deriving their CRCs; reads are not verified against stored CRCs until that
resync completes. A second crash during that resync resumes it from its last
checkpoint: md records a checkpoint only once the CRCs re-derived below it are
on disk. A stop, `--readonly` or reboot writes the CRCs back before md writes
the superblock clean. Gate: `tools/raidkm-test-csum-crashlag.sh`.

*Upgrading from the modules of 2026-11-06 and 2026-11-07:* they let bitmap
bits clear while CRCs were still in the cache, and made up for it with a full
resync after every crash. An array that crashed while running one of them
must finish its post-crash resync under that module (or be stopped cleanly)
before it is assembled with this one; a bitmap-scoped resync would miss those
chunks. If in doubt, load this module with `raidkm.csum_bitmap_resync=N` for
that first start: its post-crash resync then covers the whole array, as those
modules' did (`--update=resync` does not: md still resyncs only the chunks the
bitmap marks). Set it back to `Y` once that resync has completed. A crash
during a rebuild, reshape or declustered move resyncs the whole array in any
case.
Modules before 2026-11-06 could return EIO after a crash of an idle array, of
an array with a bitmap, or during the post-crash resync.

**Read-only arrays.** A CRC mismatch on more members of a stripe than the
parity count fails the read with EIO and records a bad block on each, as on a
read-write array. md cannot write a read-only (or read-auto) superblock, so
the bad blocks stay unacknowledged in memory (`unacknowledged_bad_blocks`)
until the array goes read-write, when they are written. The rest of the array
reads normally; a mismatch the parity can repair is repaired in the read but
not rewritten. Earlier modules hung every I/O to the array instead (including
`mdadm --assemble --readonly`'s own probe of block 0), and only a reboot
cleared it. Gate: `tools/raidkm-test-csum-readonly.sh`.

---

## 8 device-mapper & LVM

No new dm target was needed: `dm-raid` already stands up an `mddev` and runs
whatever personality `md_run()` selects by level, so level 71 rides the existing
target. Design and validation: [`notes/dm-raid-design.md`](../notes/dm-raid-design.md).

```sh
# dmsetup — 3 data + 2 parity (m=2), rotating, 512 KiB chunk, over 5 devices
dmsetup create kmtest --table \
  "0 <sectors> raid raidkm 3 1024 parity_count 2 5 - /dev/ram0 - /dev/ram1 - /dev/ram2 - /dev/ram3 - /dev/ram4"

dmsetup status  kmtest           # health string + sync_action + mismatch_cnt
dmsetup message kmtest 0 check   # scrub
```

Degrade a leg by suspend / reload-with-`- -` in the victim slot / resume;
rebuild by reloading with a fresh device plus a `rebuild <idx>` parameter.
`raidkm` is the rotating layout, `raidkm_n` parity-last.

```sh
# LVM — the managed path
lvcreate --type raidkm --paritycount 2 -i 3 -L 1G -n data vg   # 3 data + 2 parity
lvconvert --repair vg/data                                     # raidkm-aware leg replace + rebuild
lvchange --monitor y vg/data                                   # dmeventd auto-repair

# an LV is an ordinary cache origin — a fast tier over the EC capacity tier
lvconvert --type cache --cachevol fastvol vg/data
```

> **Reshape is mdadm-only.** The dm/LVM reshape path is out-of-place via
> `data_offset`, which does not fit raidkm's layout, so the kernel gate rejects
> dm reshape and **growing or shrinking a raidkm LV via LVM is unsupported**.
> Use `mdadm --grow` for every capacity or parity change. A hand-driven
> `dmsetup` grow corrupts — that is why the gate exists.

---

## 9 Convert from raid6

Stock RAID6 left-symmetric m=2 and raidkm rotating m=2 are byte-for-byte
identical on disk. Conversion therefore moves **no data** — it rewrites each
member's superblock level and layout, then reassembles.

```sh
sudo bash tools/raidkm-convert.sh /dev/md0             # raid6 → raidkm (rotating, m=2)
sudo bash tools/raidkm-convert.sh --reverse /dev/md0   # raidkm → raid6

# options: --no-assemble (rewrite SBs only) · --mdadm PATH · --yes
```

Only raid6 *left-symmetric* ↔ raidkm *rotating m=2* is convertible; anything
else is refused, because a wrong layout would silently corrupt. The array must
be stopped, and `raidkm.ko` loaded for the raidkm side to assemble. Once
converted, the array is an ordinary raidkm array — so `--add-parity` to m=3 is
then available, which is the usual reason to convert.

---

## Knob reference

### sysfs — per array, under `/sys/block/mdN/md/`

| Attribute | Purpose | Default |
|---|---|---|
| `worker_thread_cnt` | **Recommended knob.** Total worker threads for the array — the natural "I want N parallel workers" model | `nproc/2`, floor 2 |
| `group_thread_cnt` | Same state, stock-compatible view: threads *per* worker group. Either knob updates the other | auto |
| `skip_copy` | Zero-copy full-stripe writes (needs stable pages — free for O_DIRECT workloads) | `1` |
| `stripe_size` | Stripe unit: how much of each member one stripe head covers, `4096`, `8192` or `16384` (4 KiB pages). A larger unit takes fewer heads per write and less md CPU per write; a partial write still reads and writes only the 4 KiB-aligned range it covers (`rk_subio`). Off by default and opt-in: see *Limits & gotchas* for what refuses it. Kept across assembly in the superblocks: a start runs at 4 KiB and takes the kept unit when the start is done (`dmesg`: `saved stripe_size … waits` while it waits); write `4096` to go back | `4096` |
| `stripe_cache_size` | Auto-sized when the array is created, and grown in batches up to its memory budget while requests wait for a stripe head. Writing it sets the floor and turns the batch growth off (md's own one head at a time remains, as in stock md); do not pin it to stock's 256. The budget is per array | **4096** (256 MiB cache budget, floor 256) |
| `rk_row_write` | Full-row writes: a whole, aligned row goes to the members as one request each instead of through the 4 KiB stripe cache. `0` sends every write through the stripe cache, which levels off around 4–6 GiB/s per array with most CPUs idle. Like every sysfs knob it is not kept across a restart: to keep it off, load the module with `default_row_write=N` | **`1`** |
| `rk_row_write_depth` | Rows in flight on the row path, and so the queue depth of every member (a row is one request on each). A row that finds none free waits for one, in arrival order (`write_waited` in `rk_row_stats`), at most `row_write_wait_ms`, then takes the stripe cache (`write_wait_timeouts`, `write_nobuf`). Deeper queues serve unevenly: 4 MiB writes on 8+2 × 128K NVMe had p99 0.19 s at 64 rows and 1.4 s at 256, at the same bandwidth. Each context holds m chunks of parity buffer, and the pool keeps what a burst built until the value changes or the array stops. Writing N fixes it; writing `0` returns to auto, which a reshape recomputes | auto: 8 MiB queued per member, 64 to 256 rows, at most 256 MiB of parity buffers (64 at 128K and larger chunks, 128 at 64K) |
| `preread_bypass_threshold` | Irrelevant to full-row writes | stock |
| `rmw_level` | Inherited raid5 RMW policy | stock |
| `sync_action` | `check` / `repair` / `idle` — scrub control | `idle` |
| `mismatch_cnt` | Read-only scrub result | `0` |
| `healed_blocks` | Read-only count of checksum-driven parity repairs | `0` |
| `rk_dcl_populate` | Declustered: write a failed index to arm population; read for state | — |
| `rk_dcl_auto` | Declustered: arm population automatically on member failure (not persisted) | `0` |
| `rk_lost` | Lost list (`--lost-list`): read-only counters — `count`, `checking` (rows still to check), `rows_verified`, `rows_unwritten` (rows the row map had as unwritten at the start: nothing to check), `torn_blocks`, `eio_reads`, `cleared`, `saves`, `save_errors`, `restored`, `restore_skipped`; then per member the recorded event count and `returning` while it restores | — |
| `rk_lost_list` | Lost list: the listed blocks, `member member-sector` per line (a page's worth) | — |
| `rk_stash` | Stash mode (`--lost-list=stash`): read-only — `pending` (recovery not run yet: read-only start), `next_rseq`, `floor_disk`, `stripes` (writes stashed), `forced` (full writes stashed because their row still had a live record), `ios`, `no_space_waits`, `flushes`, `preflushes` (stashed writes that waited for a flush of an earlier unrecorded write: volatile caches); `copies_m` (records sent to m rings, not m + 1: `stash_copies_m`); `nodata1` (1-block records sent without the new block: `stash_rmw1_nodata`); from the last start `found`, `applied_new`, `applied_old`, `unsolved`, `ignored`; stash-meta's metadata-row map: `map on\|off`, `rpb` (rows per bit), `map_bits`, `map_writes`, `map_stashed` (writes stashed only because their row is marked); `old_pre` (old-block hashes taken at read completion), `old_skip` (old blocks of an RMW not hashed: the write goes with no record, as most stash-meta file-data writes do) | — |
| `rk_stash_seed` | stash-meta: write `<start> <sectors>` lines (array sectors) to mark rows that hold metadata (with snapshots: origin sectors, the rows are marked where they are now); `tools/raidkm-stash-seed.sh` writes what mkfs made | — |
| `rk_dcl_reshape` | Declustered: reshape control/state | — |
| `stripe_cache_active` | Read-only occupancy | — |
| `rk_stripe_cache_max` | Read-only: `<allocated> <limit>` — stripe heads allocated now (`stripe_cache_size` is the floor) and the auto-growth limit (`0` once `stripe_cache_size` was written by hand) | — |
| `rk_lane_stats` | Read-only, root only (it counts each free list under its hash lock): `lanes <group>: <stripes queued per lane>` per worker group, `free <free stripe heads per hash list>` (32), `active <n>`. One lane far longer than the others, or a free list near 0 while `active` is well under `stripe_cache_size`, means a lane falls behind | — |

Rounding caveat on `worker_thread_cnt`: the value is divided across the worker
groups (one per node ID up to the highest possible node, `nr_node_ids`) with
*ceiling* division, so the realized total can exceed what you wrote — writing 5
on a 2-NUMA box yields 3 × 2 = 6, and the read-back reflects 6. Never silently
less parallelism than requested; single-NUMA hosts are unaffected. On a
possible-node map with holes (nodes 0 and 8, say) each hole still gets a group
that never runs, and the read-back counts its workers. Debug builds add `raidkm_reshape_inject`,
`raidkm_reshape_jtest`, `raidkm_reshape_maptest` and `raidkm_reshape_start`.

### module parameters — `raidkm.ko`

| Parameter | Purpose | Default |
|---|---|---|
| `default_group_thread_cnt` | Initial `group_thread_cnt` for new arrays; `0` disables worker groups | `-1` (auto) |
| `stripe_lanes` | Lanes (locks) per worker group for arrays started and `group_thread_cnt` changes; `0` = one per worker, at most the workers per group | `0` (auto) |
| `stripe_lanes_shift` | 2^N neighbouring stripes share a lane (0..10). Read when a stripe goes onto a lane, so a change applies to the next stripes | `2` |
| `stripe_md_lanes_min` | With stripe lanes, the md thread leaves the lanes to the group workers while at least this many stripes are queued on them, and handles them too below that (a lone stripe is not kept waiting for a worker to wake). 8+2 on GCP NVMe, 4 KiB random writes: +3..13% from QD1 to QD32 with `4`; every stripe left to the workers (`1`) gains 15% at QD32 but loses 13% at QD1. `0` = as before (the md thread handles lane stripes too) | `4` |
| `stripe_lanes_min_workers` | Workers per group from which they take and release stripes through the lanes without `device_lock`; with fewer they hold `device_lock` once per batch as stock does. Read live | `8` |
| `rk_subio` | With `stripe_size` above 4 KiB, a partial write reads and writes only the 4 KiB-aligned range of each member it covers, not the whole unit. A sequential stream (the stripe it comes from had a write in the last 10 ms or still has one) goes in whole units, so its next writes join the cycle instead of waiting for it. `0` = whole units always | `1` |
| `default_row_write` | Initial `rk_row_write` for every array started | `Y` |
| `default_row_write_depth` | Initial `rk_row_write_depth`; `N` = N rows (at most 1024), `0` or below = auto | `-1` (auto) |
| `row_write_wait_ms` | How long a whole-row write with no row context free waits for one before the stripe cache takes it; `0` = never waits (every such row goes to the stripe cache at once, as before 2026-12) | `5000` |
| `raidkm_csum_cache_pages` | Soft ceiling on resident CRC-region pages; `0` auto-sizes from geometry | `0` |
| `raidkm_csum_shards` | Checksum cache/verify shards — parallel verify workers; `0` = auto per-CPU, capped | `0` |
| `native_csum` | In-core CRC-32C with *no persistence* — a bring-up/debug path, not the shipping feature | `N` |
| `devices_handle_discard_safely` | Set only if every member reliably returns zeroes from discarded regions | `N` |
| `stash_rmw1` | Stash mode: a one-block read-modify-write sends parity and data in one ordered round (m=2, not degraded, no intent log or write records); `1` only when every member has 4 KiB physical blocks, `0` never, `2` always (testing: a torn 512-byte-sector write may then not be solved) | `1` |
| `stash_copies_m` | Stash mode: a record with data goes to m stash rings, not m + 1 -- the written data columns' rings (each with its own new data), then parities until m. A dirty start without write records or an intent log may miss at most m - 1 members (2 x missing <= m), so one copy is always present. Not on a degraded array, not with write records, an intent log or stash devices, not while a member has a replacement, and not after a member's disk changed until every record sent before is retired on disk (the new disk's ring starts empty). A start forced with `md_mod.start_dirty_degraded=1` and m members missing may find no copy of a stripe's newest record; an older live record of the same stripe may then be taken as its newest, and recovery may restore that older version or misjudge the parity (that start already warns of possible corruption). `0` keeps m + 1 copies of every record, each with its data (it also turns `stash_rmw1_nodata` and `stash_rec_rotate` off). Counted in `md/rk_stash` `copies_m` | `1` |
| `stash_rmw1_nodata` | Stash mode: a 1-block write's record carries no copy of the new data, only the old and new hashes of the block and of every parity. A dirty start allowed without write records (2 x missing <= m) always finds enough of those members at one version to solve the stripe at all-old or all-new, and puts the block back to it (the write was not acknowledged). Saves a 4 KiB ring write per 1-block write. Only for an RMW whose record has every old hash, on members that write 4 KiB whole (as `stash_rmw1`) and have no volatile write cache, all in sync; not with write records, an intent log or stash devices, not on a degraded array, not during a hot replace (the conditions of `stash_copies_m`). `0` = the record carries the new block | `1` |
| `stash_rec_rotate` | Stash mode: a record without data (a 1-block write with `stash_rmw1_nodata`) goes to m rings in turn, the same ones for N records running, not to its stripe's members, so group commit packs many records into one ring write. Recovery reads every ring. Same conditions as `stash_copies_m` (else the stripe's members, m + 1 copies). `0` = the stripe's members | `64` |

---

## Deployment checklist

Ordered by impact. Most of the md side is already the default — the wins are
geometry and layout decisions made **before** the array carries data. One-line
version: get k, the journal, and the partition offset right at build time;
everything else is already default or automatic.

**Decide once, at create time — a reshape is the only later fix:**

1. **Choose k so `k × chunk` is a power of two** — 256K, 512K, 1M. Large writes
   are almost always a power of two, so a row is only ever written whole if the
   row is one too. A width like k=5 @ 64K (320K) or k=14 @ 64K (896K) leaves a
   partial row at the tail of every write, at every chunk size, with no tuning
   available.
2. **Prefer declustered parity on wide pools** — it decouples pool width from row
   width, so an 80-disk pool keeps a small, easily-filled row instead of a ~5
   MiB one, and rebuilds far faster.
3. **Keep the 64K chunk default** unless deliberately trading for a specific row
   width — or the members are flash with a large indirection unit (IU): then
   make the chunk a power-of-two multiple of the largest unit you expect to
   deploy (128K for 16–64K units).

**Storage layout:**

4. **Put the filesystem journal on a separate device** — the single largest win
   here. This is the filesystem's own journal (ext4/jbd2), not md's
   `--write-journal`.
5. **Start the partition or LV on a row boundary.** Nothing detects a violation
   at runtime; it silently phase-shifts every allocation.
6. **Keep other small, barriered write streams off the array** — same mechanism
   as the journal.

**Filesystem geometry:**

7. **Set stride/stripe_width** to match the array, or let `mkfs.ext4` derive them
   from `optimal_io_size`. Verify with `dumpe2fs -h <dev> | grep RAID`.
8. **After a grow that changes k, refresh them with `tune2fs`** — `mdadm --grow`
   prints the exact command.

**md tunables — verify, and tune only where noted:**

9. `skip_copy` and worker groups are already on by default. On many-core hosts,
   raising `worker_thread_cnt` toward `nproc` may help concurrent writes —
   measure rather than assume.
10. `stripe_cache_size` auto-sizes to **4096** at creation (fewer on very
    wide arrays: a 256 MiB budget) — leave it there, and do not pin it to
    stock's 256. While requests wait for a stripe head, raidkm grows an
    auto-sized cache in batches up to the budget (`rk_stripe_cache_max`), and
    the shrinker gives the growth back under memory pressure. A resync or
    check that waits for a head does not grow it. The budget is
    per array (~100 MiB at the start on 4+2, up to 256 MiB under load): with
    many arrays on one host, set `default_stripe_cache_size` lower. A full cache is
    expensive: each release wakes every waiting request, and with io_uring
    each request in flight waits on its own worker thread (64 KiB random
    writes, 8 × QD64, 4+2: 9.8k IOPS on 35 cores at 4096 heads, 25.9k on 11
    once grown). Writing `stripe_cache_size` by hand sets the floor and turns
    the batch growth off (md's own one head at a time remains); size it for
    the load then: a row in flight holds every
    stripe head of its chunk (32 at 128 KiB), a 16 KiB partial-row write 4, a
    64 KiB one 16. About 27 KiB per head on 4+2, 44 KiB on ten members. An early brd-ramdisk sweep lost 15–25% going 256 →
    8192; that is a memcpy-bound artifact with no device latency to hide the
    cache churn, and it does not carry over to real devices.
11. `preread_bypass_threshold` (irrelevant to full-row writes) is not worth
    sweeping.

**Flash with a large indirection unit (QLC).** A write below the drive's IU
(16, 32 or 64 KiB) makes the drive rewrite the whole unit, so check the request
size that reaches the members, not just throughput. Full-row writes at m=2
reach the members at ~123–128 KiB, and degraded reads at 128 KiB (the row
layer, `rk_row_dread`, on by default; a read spanning several chunks of a row
reads that row once, counted as `dread_wide` — a degraded sequential read
measured 1.16× tuned stock rotating and 1.27× declustered on 2026-12-21).
Full-row writes at m ≥ 3 and declustered population are large by default too
(`rk_batch_mparity` and `rk_dcl_row_rebuild`, both below; ~5 KiB and
~5.5/8 KiB with them off), and so is rebuild onto a spare:

- `rk_row_rebuild` (**on by default**) rebuilds a whole row at a time — 128 KiB
  survivor reads and a 128 KiB write to the member being rebuilt, 1284 vs
  743 MiB/s on the rig, a quarter of the CPU; on 8+2 local NVMe it completes
  a 375 GiB rebuild in 990 s vs 1,027 s on the stripe path, on 0.5 cores vs 2.8.
  Classic layouts only; anything else keeps the stripe path, and a row with
  foreground I/O in flight is skipped rather than blocked.
  `echo 0 > /sys/block/mdX/md/rk_row_rebuild` (or `default_row_rebuild=0`)
  returns an array to 4 KiB stripe rebuild. Every whole chunk of a pass is
  accounted — `rebuild_done + rebuild_stripe_chunks` in `rk_row_stats` equals
  the member's chunks, so a chunk that leaves the row path is never unseen —
  and the rebuild buffers are built once per pass, falling back to order-0
  pages when no folio is available. A chunk that does leave the row path
  under foreground I/O costs that one chunk only: the next chunk boundary
  tries the row path again (on earlier builds the first such chunk
  could keep the rest of the pass on the 4 KiB stripe path).
- `rk_row_sync` (**on by default** since 2026-12-08) does the same for the other full passes
  over a healthy array — the initial sync, a resync after an unclean stop,
  `check` and `repair`: one 128 KiB read per member and row instead of
  ~6 KiB stripe reads, and a parity chunk that differs is rewritten whole.
  On the rig a `check` runs at 2,367–2,435 MiB/s per member against 437–450
  on the stripe path, at a fifth of the CPU per GiB/s (4-vCPU guest, 100 µs
  member latency, both CPU-bound); on 8+2 GCP local NVMe, where the devices
  set the limit, 625–675 against 267–268 MiB/s per member (a 96 GiB member in
  156 s instead of 357 s) and an initial sync at 374–389 against 166–191,
  on 1.3 busy cores instead of 5.5–5.8. Under foreground load it leaves a
  4 KiB random writer 10–25% more IOPS at a lower p99 than the stripe-path
  check while checking a third faster; against a sequential write load it
  takes the larger share unless `sync_speed_max` holds it back, and then
  leaves the writer more than the stripe-path check does. `mismatch_cnt`, the bitmap, `sync_min` /
  `sync_max` and the sync speed limits behave as before.
  On PCIe 5.0 NVMe (4+2, 256 KiB chunk) an initial sync ran at 5.8 GB/s per
  member against 2.1 on the stripe path.
  `echo 0 > /sys/block/mdX/md/rk_row_sync` turns it off for one array, also
  under a running pass; `default_row_sync=0` turns it off for arrays created
  or assembled afterwards. Classic layouts
  with every member present only; a degraded or declustered array, a log or
  PPL, and any row with foreground I/O in flight, a read error or a bad block
  keep the stripe path. `sync_done + sync_stripe_chunks` in `rk_row_stats`
  accounts for a pass that ran with it on throughout.
- `rk_row_rebuild_workers` (**16**, 1..64, live; 8 until 2026-09, when 16 rebuilt
  a third faster on NVMe-oF flash at no foreground cost) is how many rows rebuild at
  once — never more than the stripe cache holds, since a row in flight takes all
  32 stripe heads of a 128 KiB chunk (`stripe_cache_size=256` allows 8 rows, and
  the log names the size that would lift the limit), and it is the dial for rebuild against foreground bandwidth: a row
  waits on its k survivor reads and its member write, so the rebuild's share
  follows the rows in flight. On 8+2 over 10 GCP local NVMe namespaces
  (128 KiB chunk, paired runs both directions): idle 196 / 272 / 364 MiB/s at
  4 / 8 / 32 rows; under a light 4 KiB random write 123 / 207 / 327 MiB/s for
  37.7k / 32.6k / 29.7k foreground IOPS — 2.7x the rebuild for 20% of the
  IOPS. **It buys nothing once the foreground alone saturates the device**: at
  ~120k IOPS (~2.9 GB/s of member I/O against a ~3.5 GB/s controller) the
  rebuild stayed at 34 MiB/s from 4 rows to 32. Raise it when the array has
  headroom and the rebuild window matters; leave it alone when the array is
  already at its limit. Raise `stripe_cache_size` with it: a worker holds its
  row's stripe heads (chunk / 4 KiB, so 32 at a 128 KiB chunk) for the whole
  round trip, so 32 rows want 1,024 against a default 256, and a row that
  cannot claim its stripes goes to the stripe cache instead (watch
  `rebuild_declined`; it was 0.5% of chunks at 32 rows with a 256-stripe cache
  on the rig). `rebuild_set_workers` in `rk_row_stats` reports what the pass
  actually got, which the 64 MiB per-pass buffer budget can trim below the
  knob on wide or large-chunk arrays; a store it cannot meet keeps the workers
  the pass already has rather than falling back to the stripe path.
- `rk_row_rebuild_window` (**64** chunks, 0..1024, live) is how far the engine
  rebuilds ahead of md's cursor. md's sync loop asks for one step and waits for
  the answer, so an engine that answers in whole chunks used to stand idle for
  every round trip; now its workers take chunks in order up to a window ahead
  and a sync step returns the contiguous finished prefix, waiting only on the
  head chunk. md's cursor still moves in whole chunks and never past one that
  is not on the member, so `recovery_offset` trails the report and an
  interrupted pass simply drains the window and rebuilds those chunks again
  (`rebuild_unclaimed`). It bounds how far past md's rate a burst can run (64
  chunks = 8 MiB at a 128 KiB chunk), not memory — what is in flight is
  `rk_row_rebuild_workers` rows whatever the window. A row that is merely
  busy is retried rather than given up on (`rebuild_retries`): by the worker
  that met it, up to eight times a quarter-millisecond apart, and once more
  when md's cursor reaches the chunk — together, what the synchronous bands
  did implicitly by ending a band at a declined row and starting the next one
  on it. Without the first, 16 rows in flight on NVMe ran 8% slower than the
  bands; without the second, a window under a degraded read served through the
  stripe cache rebuilt 26% of the member as rows against 100%. `rebuild_head_wait_ms` is the time md spent waiting on the
  head chunk, and `rebuild_head_timeouts` should stay 0 outside a quiesce or an
  interrupted pass. On 8+2 local NVMe it is not a throughput feature — idle
  388 vs 387 MiB/s, under a saturating degraded read level to ahead at 8 rows
  (256/273 vs 235/231) and level at 16 and 32 — because the member's write
  bandwidth is the ceiling; on ram disks, where the round trip is most of the
  pass, 498 vs 719 ms per rebuild. Set **0** to restore the synchronous bands — the control arm for
  measuring the window, and the setting to try if a rebuild behaves oddly under
  load; `default_row_rebuild_window` sets what new arrays start with.
- `rk_dcl_row_rebuild` (**1**, on, live) drives a DECLUSTERED population
  through the row engine instead of the 4 KiB stripe path. Filling a spare
  column has always run on the stripe path (`raidkm_row_rebuild_target()`
  disqualifies `conf->dcl`), which on real NVMe writes the members at 6.4 KiB
  against the classic row rebuild's 128.0 KiB; with this on, a band of rows
  goes to the row-rebuild workers and each writes its row's spare column whole
  — 115.7 KiB average, 18x fewer requests (128.0 KiB writes diluted by the
  journal checkpoints). The rows run through the look-ahead window
  (`rk_row_rebuild_window`; 0 = the synchronous bands), and the rate follows
  `rk_dcl_row_rebuild_workers` (**32**; the classic rebuild's
  `rk_row_rebuild_workers` stays 16), capped at `stripe_cache_size` / 32. On
  12 x 16 GiB local NVMe under 4 x 1 MiB sequential readers, against tuned
  stock at 323 MiB/s rebuild behind a 1226 MiB/s foreground: 16 workers
  250 / 3302, **32 workers 314 / 2800**, 48 workers with `stripe_cache_size`
  2048 360 / 2444 (rebuild / foreground MiB/s); the stripe path 507 / 779.
  Idle at the default: 598 MiB/s on 3.6 cores against the stripe path's 581
  on 7.3. A row the
  engine cannot take falls through to the stripe path, which still carries
  backpressure, the unreconstructable-address pause and the resume
  fast-forward. `rk_dcl_populate` gains a `row rows N declined M` line (rows
  written, rows handed to the stripe path); `default_dcl_row_rebuild` sets
  what new arrays start with (N = the stripe path).
- `rk_row_rebuild_pace` (**0**, off) is a ceiling in KB/s on the row rebuild
  while the array carries foreground I/O -- our own rate, not md's. md's
  cannot reach this path: it throttles a sync by waiting for
  `recovery_active` to drain, and a band reports its progress before
  `sync_request()` returns, so nothing is ever in flight for md to wait on.
  Back-to-back arms on 8+2 NVMe: 65,436 chunks rebuilt at a 20 MB/s
  `sync_speed_min` against 65,440 at 200 MB/s. (`sync_speed_max` still works,
  being rate-based.) The knob deliberately does NOT read `sync_speed_min`,
  which means the opposite -- a guaranteed minimum an admin may have raised to
  ask for a *faster* rebuild. Measured on that rig (8 rows, light 4 KiB random
  write): off 207 MiB/s / 30k IOPS, then 100000 -> 95 MiB/s / 35.9k,
  50000 -> 49 / 37.1k, 20000 -> 19 / 40.3k, each within 2% of the rate asked
  for, and a rate the array cannot reach costs nothing (207.0 / 208.6 off vs
  207.9 / 208.4 set). An idle array may outrun the ceiling, which the array's
  I/O counters reveal -- except with queue `iostats` off or on dm-raid, where
  md accounts no foreground bios and the ceiling always applies; the knob's
  read-back says which. Leave it off unless foreground latency matters more
  than rebuild time.
- ~~`rk_bio_sort=2` for declustered population~~ — **withdrawn**: its first
  gain was measured while a bug (now fixed) could stop declustered population
  from completing on large, fast arrays, and re-measured after the fix on real
  NVMe it lifts the stripe population path's spare-column writes only from
  ~6 to ~7 KiB at the same rate. Population runs on the row engine by default
  anyway (`rk_dcl_row_rebuild`), which mode 2 does not touch. Mode `1` costs
  ~35% of healthy sequential write on flash.
- `rk_batch_mparity` (**on by default**) batches full-row writes at m ≥ 3: on
  8+3 over 12 local NVMe, healthy writes reach the members at 127.9 KiB
  instead of 13–14 KiB at the same throughput, on 1.5 busy cores instead of
  2.6 (5.4 → 127 KiB on the rig). Needs an aligned geometry (`k × chunk` = the
  application's I/O size); at 7+3 the row is 896 KiB and 1 MiB writes straddle
  it, so the size only reaches ~10 KiB. `rk_batch_mparity=0` (or
  `default_batch_mparity=0`) returns an array to per-stripe writes.
- `rk_batch_flush` (**on by default when every active member is
  non-rotational**) sends each stripe batch's member I/O as soon as the md
  worker has handled it, instead of when the worker's plug ends: random 4 KiB
  writes 1.13× (rotating) and 1.17× (declustered) on 8+2 over local NVMe,
  OLTP 1.03–1.05×, sequential and rebuild unchanged. Resync, recovery and
  reshape batches are not flushed. Off on rotational members (a longer plug
  merges more there); decided at start, so set it by hand after replacing
  members with another kind of device. `default_batch_flush` (-1 auto, 0, 1)
  sets it for new arrays.

Native checksum does not cost you the row layer.  A `--checksum` array used to
decline both row paths (and say nothing about it), so integrity meant going
back to 5 KiB degraded reads and rebuilds.  The row engine now does the
checksum work itself: it verifies each survivor against the stored CRC before
decoding, and publishes CRCs for a chunk before a rebuild writes it.  Rows whose
CRCs disagree go to the stripe cache to be re-read, warned about and healed —
`rk_row_stats` counts them as `dread_csum_bad` / `rebuild_csum_bad`.

`rk_bio_sort` defaults off: declustered population runs on the row engine by default (`rk_dcl_row_rebuild`, 115.7 KiB average writes), which mode 2 does not touch, and on the stripe population path it falls back to, mode 2 lifts the writes only from ~6 to ~7 KiB at the same rate (re-measured on real NVMe). On such drives: chunk a power-of-two multiple of the IU
(128K), m=2 for now, no `--write-journal` or PPL (either turns off full-row
batching), the filesystem journal on a device that is not QLC, and
namespaces/partitions on an IU boundary. `tools/raidkm-bench-iosize.sh`
measures request size per I/O state; the benchmarks report it per workload.

```sh
cat /sys/block/md70/queue/optimal_io_size    # = k × chunk; mkfs.ext4 picks this up unaided

# by hand: 4 KiB fs blocks, 64 KiB chunk → stride 16
mkfs.ext4 -b 4096 -E stride=$((chunk/4096)),stripe_width=$((k*chunk/4096)) /dev/md70

# after a grow that changed k — metadata only, no data rewrite; then remount
tune2fs -E stride=16,stripe_width=80 /dev/md70
```

On a *declustered* array `optimal_io_size` is the **data row**, not the pool
width: a 14-disk pool with g=6, m=2 advertises `4 × chunk`, not `12 × chunk`.
Grows that leave k unchanged — adding parity, expanding a pool — don't affect
filesystem geometry and print nothing.

### Move the journal off the array

Alignment fixes the *large* writes. What is left is usually a small, frequent
write stream sharing the array with them — and on a parity array that is
expensive out of all proportion to its size. By default the ext4/jbd2 journal is
a hidden inode *inside* the filesystem, so its commits land on the array
interleaved with the data. Those commits are small and sub-row, and every
sub-row write is a read-modify-write.

| Journal location | Array member reads | Journal device |
|---|---:|---|
| internal (on the array) | 43–50 MB / GiB written | — |
| **external (own device)** | **0.2 MB / GiB written** | 39 MB/GiB written, 0 read |

k=8 m=2 at 64 KiB chunk under streaming 1 MiB aligned O_DIRECT writes — same
filesystem, same workload, only the journal moved. Note the symptom this
produces if you don't know to look for it: the cost is nearly constant *per
transaction*, so it scales with commit rate rather than I/O size, and is easy to
mistake for a fixed per-write overhead somewhere in the block layer.

```sh
mke2fs -O journal_dev /dev/sdX          # format a device as an external journal
tune2fs -O ^has_journal /dev/md70       # drop the internal journal
tune2fs -J device=/dev/sdX /dev/md70    # point the filesystem at the new one
```

> **The journal device becomes a correctness dependency.** The filesystem will
> not mount without it, and losing it loses the journal. Give it durability at
> least equal to the array it serves — a mirror, or an SSD with power-loss
> protection. An internal journal is parity-protected; an external one is only as
> safe as the device you put it on. The rule generalizes past journals: **any
> small, frequent write stream co-located with large aligned writes will tax
> them.**

---

## Limits & gotchas

Each of these refuses rather than running wrong — but knowing them before you
plan a maintenance window is cheaper than discovering them in it.

| Limit | Detail | |
|---|---|---|
| Reshape through dm/LVM | Rejected by the kernel gate. Use `mdadm --grow`. A hand-driven `dmsetup` grow corrupts, which is why the gate exists. | refused |
| Reshape with members lost | *Reading through* faults during a reshape is supported; *completing* one after losing members mid-flight is not — `migrate_band` is non-degraded-read only. See `notes/reshape-cow-design.md` §6/§9. | scoped |
| File-backed bitmap on declustered | Refused. The internal bitmap and online member resize are supported. | refused |
| Multi-group pool shrink | One group's worth of disks per reshape; repeat for more. Online member-size shrink is also excluded. | scoped |
| `--remove-parity` on declustered | Refused — classic layouts only. | refused |
| PPL (`--consistency-policy=ppl`) | Refused on every raidkm array (2026-11-16): the m-parity PPL lost acknowledged writes in power-cut testing. Use the bitmap (or the write journal at m=2); `mdadm --assemble --update=no-ppl` recovers an array created with PPL earlier. | refused |
| Lockless bitmap (llbitmap) | Refused (2026-11-19): raidkm starts only with the classic bitmap or none (`md/raid:mdX: raidkm supports only the classic bitmap or none, not the lockless bitmap (llbitmap)`, RUN_ARRAY `EINVAL`). llbitmap skips the resync of regions never written, and raidkm's row and declustered resync was not reviewed against it. Only Ubuntu 26.04 builds it (`md/bitmap_type`); RHEL 10.3 does not. Known gap: the check runs at array start, and on the Ubuntu 26.04 md core an array whose on-disk bitmap superblock is already llbitmap is switched to it after the start ("bitmap version mismatch"). Only a raidkm without this check could have written one. | refused |
| Lost list (`--lost-list`) | At create only, metadata 1.1/1.2, members of one size (or give `--size`). Not with a declustered layout, a write journal or PPL, and the array cannot be reshaped or resized: mdadm and the kernel refuse each. With `--snapshots` both must be given at create (`mdadm --grow --snapshots` refuses an array with a lost list). A returning member restores its listed blocks only after a bitmap re-add of the same disk that dropped out with the crash, and not on an array with `--checksum` (its parity CRCs would go stale): there they stay unreadable until rewritten. A read already in flight when a member fails on a dirty, not yet degraded array is retried through the stripe cache without the row check: the window md had before. While blocks are listed, full-row writes to their rows go through the stripe cache. | scoped |
| Lost list stash mode (`--lost-list=stash`) | As the lost list, and not with `--checksum` (refused). Two members missing at m=2 is still refused: full-stripe writes carry no record, so a dirty start could not check them. A partial-stripe write pays one more ordered write round (stash, then parity with FUA, then data); members with a volatile write cache also take a flush before ring space is reused. Recovery runs at the start (read-only: before the first write) and reads every member's 32 MiB ring. At most 167 members (one record of a full-stripe write must fit a 4 KiB ring header). Write the option as `--lost-list=stash` / `=stash-meta`: with a space, mdadm reads `stash` as a device. One host per array, as for any md array. stash-meta's metadata-row map takes 8 MiB per member after the rings; its bits are never cleared (a stale bit costs speed only); a member added while the array runs gets the marked blocks queued at once; metadata written from user space (mkfs, tune2fs, e2fsck, xfs_repair) is not marked unless seeded. Arrays made with stash-meta before the map (mdadm before 1ff8b423) must be re-created. | scoped |
| `stripe_size` above 4 KiB | The chunk must be a multiple of it. Works with the stash (`--lost-list=stash`, `stash-meta`), the lost list and the intent log: a stashed write above 4 KiB is recorded as one record per 4 KiB stripe it covers, so the on-disk stash is unchanged and the start (always at 4 KiB) recovers it as before; one write's records must fit a 4 KiB ring block, so at most 41 members at 16 KiB (83 at 8 KiB), and the stash takes no unit above 16 KiB (64 KiB-page kernels). Measured 2026-12-17 (GCP n2-standard-32, Rocky 10.2, 8+2, chunk 128K, 10 local NVMe), full stash at 16 KiB against full stash at 4 KiB: 64 KiB random writes 1.12-1.17x, an unaligned 1M/64K/4K mix 1.04-1.09x, 4 KiB random writes the same (one record per 4 KiB write either way). Works with native checksums (`--checksum`): the CRC region keeps one CRC per 4 KiB block whatever the unit, so a 16 KiB unit stores and verifies four per member block and the region reads the same at any unit. A unit is the unit of repair, as for read errors: a CRC mismatch in one 4 KiB piece fails that member's whole block of the unit, so rot in different pieces of one unit on more than m members is not repaired (EIO), where at 4 KiB each piece would be. Works with a declustered layout: the map moves whole chunks and a unit never crosses a chunk; the unit cannot change while a population or copy-back is armed (also paused, frozen or read-only), either way. Refused with write records (`+rec`), stash devices, the lost list while it lists blocks or checks rows (after a dirty start, until the resync or a re-add clears it), or a write journal (it keeps 4 KiB per member on disk); refused while a reshape or recovery runs, or while a stopped resync, check or rebuild would restart inside a unit of the new size (let it finish first), and a reshape is refused while it is above 4 KiB, now or kept for the next start (write `4096` first). Kept across assembly, in each member's superblock (the `new_level` field, which md writes and reads only while a reshape runs; the layout word is left alone, so a member that missed the change still assembles and takes it when it is re-added): a start runs at 4 KiB -- the stash's, the lost list's and the intent log's start recovery included -- and takes the kept unit as soon as it can, at once on a clean start, after the resync on a dirty start, after the first write on a read-only start with the stash; `mdadm --detail` shows `Stripe Unit : 4K (16K kept, taken when the start is done)` meanwhile, `--examine` shows the kept unit. On a read-only array a unit written is taken at once and kept when the array goes read-write, not if it is stopped read-only. A member whose superblock missed a change (a spare, a re-add) is outvoted by the members in sync and rewritten. A module older than 2026-12-18 ignores it and starts at 4 KiB; dm-raid and LVM arrays start at 4 KiB. Measured 2026-12-16/17 on GCP n2-standard-32 (Ice Lake), 4+2, chunk 64K, 16 KiB against 4 KiB: md-bound (RAM members) random writes 4 KiB 1.04-1.08x, 16 KiB 1.22-1.27x, 64 KiB 1.36-1.38x, sequential 16 KiB 1.24x; drive-bound NVMe the same IOPS at about half the md CPU for 16-64 KiB writes. One stream of sequential 4 KiB writes at QD64: 0.76x (NVMe) / 0.89x (RAM), a unit is handled before its other writes arrive; four streams 1.00x. | scoped |
| md write journal (`--write-journal`) | m=2 on a rotating or parity-last array only. Refused at m>2: the journal knows two parity slots and logs the others as data at block 0, so a replay overwrote array block 0 with mismatch_cnt 0 (measured 2026-11-16, m=3). Refused on a declustered pool: the log carries no group and replays slots onto the wrong members. An array made with a journal by an earlier module no longer assembles with it: assemble without the journal device (it starts read-only), `echo resync > /sys/block/mdX/md/consistency_policy`, then `mdadm --readwrite` (checked by hand at m=3, 2026-11-16). | refused |
| parity-last add-parity window | The brief stop+recreate is **not crash-safe**, and the array is not fully fault-tolerant until the follow-on resync completes. On non-identical disks the recreate must reuse the original `data_offset`. | window |
| Stock mdadm | Rejects level 71, and `--examine` SIGABRTs on a raidkm member. Deploy the fork as `/usr/sbin/mdadm`. | hard |

---

## Test suite

The suites double as the acceptance gates. They create their own ramdisks and
load the module; point `MDADM` at the fork — they refuse a stock mdadm.

```sh
sudo MDADM=../mdadm/mdadm bash tools/raidkm-test.sh          # core regression suite

# CI entry point: one exit status, summary.txt + JUnit results.xml, a kernel-log
# scan per suite.  smoke (~25 min, incl. rebuild/replace) for every CI run,
# quick (~40 min, adds the stripe-path rebuild), full (stops every md array on
# the host: --allow-stop-all, disposable machines only).
# It refuses a host with other active md arrays; the list per tier: --list.
# A suite named <suite>%16384 runs at that stripe unit (RK_TEST_STRIPE_SIZE:
# the suites that read it set md/stripe_size after each create and assembly).
sudo MDADM=../mdadm/mdadm bash tools/raidkm-test-ci.sh --tier=smoke

# nightly: quick + three suites built on independent tools — the kernel's own
# fault injection under fsx/fsstress, xfstests on ext4 healthy and degraded,
# and mdadm's own raid6 tests adapted to raidkm.  Needs a debug kernel
# (KASAN, lockdep, CONFIG_FAULT_INJECTION, CONFIG_FAIL_MAKE_REQUEST), a built
# xfstests (XFSTESTS_DIR), ~16 GiB of memory and a disposable machine; a suite
# whose kernel or host lacks something reports "skip" with the reason.  The
# dma-debug "cacheline tracking EEXIST" warning is a known x86 false positive
# and is counted, not failed.
sudo MDADM=../mdadm/mdadm XFSTESTS_DIR=~/xfstests-dev \
     bash tools/raidkm-test-ci.sh --tier=nightly --allow-stop-all

# individual gates
tools/raidkm-test-functional.sh        # create/write/read/scrub × both layouts × m=2/3/4
tools/raidkm-test-degraded.sh          # max-degraded reconstruction, read + write
tools/raidkm-test-grow.sh              # --add-data incl. degraded-read-after-grow, --add-parity
tools/raidkm-test-shrink.sh            # backward COW walk (+ -crash variant)
tools/raidkm-test-reshape-concurrent.sh  # I/O across a throttled reshape (dual EC tables)
tools/raidkm-test-reshape-crash.sh     # power-loss / torn-write recovery (fault-inject build; else timed power cuts)
NATIVE=1 tools/raidkm-test-selfheal.sh # checksum-driven heal (or dm-integrity by default)
NATIVE=1 tools/raidkm-test-csum-thrash.sh  # CRC-region cache eviction round-trip
tools/raidkm-test-row-dread-wide.sh    # degraded span read once per row: unaligned, two failures, races, dcl
NATIVE=1 tools/raidkm-test-row-csum.sh # checksum verified/published through the row paths
tools/raidkm-test-gtc-swap.sh          # group_thread_cnt / worker_thread_cnt under resync + I/O (a field-reported crash)
tools/raidkm-test-nowait.sh            # io_uring 1 MiB reads vs 2 MiB / libaio (fio; no REQ_NOWAIT)
tools/raidkm-test-csum-crashlag.sh     # --checksum crash images read back with no stale CRC
tools/raidkm-test-csum-unit.sh         # --checksum at a 16 KiB stripe unit: mixed writes, a restart at 4 KiB, each 4 KiB piece of a unit healed (also across two region pages), a 4 KiB write beside rot, written at 4 KiB and checked at 16 KiB, a restart at the kept 16 KiB
tools/raidkm-test-stripe-persist.sh    # md/stripe_size kept across assembly: the superblocks keep it (not the layout word), the last write wins, reshape refused while kept, a member that missed it (removed, or re-added with a bitmap), dirty start / lost list / read-only stash start at 4 KiB until done, 4096 written while waiting, declustered, a member keeping another unit outvoted, read-only arrays; RAIDKM_KO_OLD= an older module starts at 4 KiB and keeps it
tools/raidkm-test-powercut.sh          # power cut during writes, replayed from per-member write logs kept in completion order (dm-log-writes-ord); PC_CREATE_EXTRA=--lost-list: dirty degraded starts must go and serve no wrong block
tools/raidkm-test-lost.sh              # --lost-list: dirty degraded starts against the power-cut oracle, restart, overwrite, read-only, refusals, with a row map over old data
tools/raidkm-test-lost-snap.sh         # --lost-list with --snapshots: a power cut among copy-on-writes, unreadable blocks copied as such, restart, rebuild, a write put aside while a snapshot is made, freed rows used again before a cut and a new disk
tools/raidkm-test-lost-files.sh        # raidkm-lost-files.py: the files it names are the ones that cannot be read
tools/raidkm-test-snap-send.sh         # raidkm-snap-send.py: a snapshot copied to another array, whole and as changes
tools/raidkm-test-stash.sh             # --lost-list=stash: every single member missing (0 wrong, fewer read errors than the same image without applying), all present, read-only, m=3, a crash while already degraded, the metadata-row map (seed, restart, union, ext4, a large map), refusals; opt-in LT_ONLY=h3 (S27-S28: records without data / with m copies, every D/P/Q mix), repl (m copies held off during a hot replace), s2f (single-missing starts over LT_IMAGES images)
tools/raidkm-test-stash-fs.sh          # ext4 and XFS on =stash-meta and =stash, crash under a mixed file load, every member missing in turn: always mounts, e2fsck / xfs_repair -n find no wrong data
tools/raidkm-test-csum-readonly.sh     # --checksum mismatch past the parity on a read-only array: EIO, no hang
tools/raidkm-test-snap-convert.sh      # mdadm --grow --snapshots on an existing row-map array
tools/raidkm-test-declustered-discard.sh # discards on declustered pools
tools/raidkm-test-bigrows.sh           # row map / snapshots past 33.5 M rows
tools/raidkm-test-scrub-badblocks.sh   # check/repair over a live member's recorded bad blocks
tools/raidkm-test-degraded-trust-disk.sh # a readable block is read from disk, never decoded from parity
tools/raidkm-test-row-rebuild-load.sh  # row rebuild under a degraded read: every chunk accounted, data intact
tools/raidkm-test-declustered-*.sh     # ~30 declustered gates: map, io, populate, populate-window, rebalance, reshape…

# benchmark harness: 8 fio workloads (member request size and busy cores
# recorded per workload) + a rebuild/populate wall-clock item
tools/raidkm-standard-benchmark.sh --runs=3 --rebuild-victim=/dev/ram2

# A/B against stock md on the same disks; on flash keep the default warm-up pass
# and add --precondition=steady so no arm gets the fresh-drive first run
tools/raidkm-ab-benchmark.sh --devs="/dev/nvme0n1 ... /dev/nvme0n10" \
    --arms=raid6,raidkm2 --chunk=128 --rounds=4 --precondition=steady

# stock out of the box vs stock tuned by hand (raidkm's own knobs: worker
# groups, 1024-stripe cache, skip_copy) vs raidkm, healthy and degraded, with
# the rebuild idle and under a degraded sequential read
tools/raidkm-ab-benchmark.sh --devs="/dev/nvme0n1 ... /dev/nvme0n10" \
    --arms=raid6,raid6+tuned,raidkm2 --chunk=128 --rounds=4 --precondition=steady \
    --degraded --rebuild --rebuild-load=seqread --rebuild-floor=200000

# request size at the members per I/O state (healthy, degraded, rebuild,
# declustered populate/copyback) on a null_blk rig
tools/raidkm-bench-iosize.sh --arms=raid6:8+2,raidkm:8+2,dcl:8+2:12:2
```

The **reshape crash/fault suite** needs a `CONFIG_RAIDKM_FAULT_INJECT` kernel
and runs five tiers — clean reshape, crash-and-resume at each phase × band, torn
STAGE/COMMIT, hybrid fault tolerance (frozen mid-reshape: the migrated region
survives `m_new` failures and the pending region `m_old`, each probed on its own
array), and torn COMMIT concurrent with a member failure. **114 passed / 0
failed on both base and GFNI.** Without the fault-inject build it runs Tier 0
plus a power cut timed by `reshape_position`, `RX_BE_REPS` times per reshape
type (`RX_BE_ONLY=1` runs only those). The cut drops writes on every member at
one instant. On RHEL 10.2 and Rocky 10 (kernel 6.12) and Ubuntu 26.04 (kernel
7.0), **43 of 43** such crashes recovered byte-identical, with scrub clean and
degraded reads right, from journal records in every phase (STAGE, COMMIT,
DONE).

The **self-heal suite** writes data, injects *silent* corruption directly on the
raw backing store, and verifies reconstruction on both the read path and the
scrub — data-only, parity-only and mixed, up to m per stripe, confirming
`healed_blocks` advances. `NATIVE=1` additionally covers
detection-after-remount from the persisted CRC region and rotted-region-page
handling (no false heal). The default mode stacks raidkm on `dm-integrity`
members and needs `integritysetup` from the `cryptsetup` package.

> **Harness traps worth knowing.** Raw-member probes must use the member's
> logical block size (`blockdev --getss`), not a hardcoded 512-byte O_DIRECT —
> two harness bugs surfaced only on 4K-logical devices. And `scrub=0` is not
> proof of EC correctness: it can mask a stale-table bug that only a *degraded
> read* exposes. Test the decode.
>
> A power cut must hit every member at the same instant. Flipping members to
> `drop_writes` one at a time (the old reshape-crash harness, still there as
> `RX_CUT=serial`) lets md keep writing to the members not yet flipped. Their
> journals then end on different records, a state no real power loss can make,
> and the test reported DATA CORRUPT on a sound module.
>
> Ubuntu 26.04 ships uutils `dd` by default, and it fails every `iflag=direct`
> read. The harness used to hide dd's errors, so readbacks came back empty:
> tests that compare against the written data failed, and tests that compare
> two readbacks passed when they should not. The library now runs GNU dd
> (`gnudd`) in its place, refuses to start when only uutils is there
> (`RK_ALLOW_UUTILS_DD=1` overrides), and fails a test on any failed read.

---

Sources: [`README.md`](../README.md), `km/raid_km.c`, `km/raid_km.h`,
`km/raid_km_dcl.h`, `km/raid_km-reshape.c`, `tools/`, and the `raidkm-level71`
mdadm fork (`8e1199ab`). Benchmark figures are as recorded in the tree, each
with its harness and hardware named alongside. GPL-2.0-only.
