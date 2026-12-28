# Small writes without a stash: a copy-on-write prototype in ext4

**A prototype for testing. Do not put data on it that you need.** It is an `ext4.ko` that works together with a raidkm
array made with `--lost-list=stash`. raidkm itself is not changed: this branch is the released md-kmec plus this directory.

## The idea

With `--lost-list=stash` a write that covers only part of a stripe is first written to a stash, then to its place. That
closes the write hole, but a small write pays for it. A write of a **whole** stripe needs no stash and no reads.

So this ext4 gathers small direct writes that are on their way at the same time, puts them together into whole stripes in
**free** space, and then moves the file's blocks there in one journal transaction. The old blocks are untouched until that
is done. When there is no free stripe, the write goes in place and md stashes it, as without this prototype.

- Small overwrites, and small writes of new data (holes, preallocated blocks, past the end of the file).
- Nobody waits for a timer; a write waits at most for small writes that are already on their way.
- Nothing on disk is new: after an unmount the filesystem is an ordinary ext4, for any kernel.

## What you need

- Rocky Linux / RHEL **10.2 or 10.3**, x86_64, with `kernel-devel` of the running kernel.
- The raidkm release: build and install [mdraid-super](https://github.com/scopedog/mdraid-super). Nothing from this
  branch replaces it.
- An array with **8 data members** and **128 KiB chunks** (8+2 is what was tested), `--lost-list=stash`. 4 or 2 data
  members work with `hyb_nd=4` / `2`, but were not tested. Other numbers of data members do not work yet.
- **No other ext4 mounted on the machine**: the module takes the place of the running `ext4`. A root filesystem on ext4
  rules the machine out; xfs is fine.
- With Secure Boot on, an unsigned module is refused.

## Build and use

```sh
git clone -b ext4-hybrid-proto https://github.com/scopedog/md-kmec
cd md-kmec/ext4-hybrid && make                     # picks the 10.2 or the 10.3 source by the running kernel

mdadm --create /dev/md70 --level=raidkm --parity-count=2 --layout=rotating --raid-devices=10 --chunk=128 \
      --bitmap=internal --lost-list=stash /dev/nvme{0..9}n1
mkfs.ext4 -b 4096 -E stride=32,stripe_width=256 /dev/md70        # both numbers are needed; the whole array, no partition

rmmod ext4 2>/dev/null; modprobe -a jbd2 mbcache; insmod ext4-el10_*/ext4.ko      # only the built one exists
echo 1 > /sys/module/ext4/parameters/hyb_on                      # off by default
mount /dev/md70 /mnt
```

After the first small direct write the kernel log says whether it is used, and if not, why:

    ext4 hybrid (md70): in use, 8 data chunks of 32 blocks, stripe unit 1 blocks

If `/sys/block/md70/md/stripe_size` is 16384, set `hyb_unit=4` before that first write. A wrong value is only slow, not unsafe.

`echo 0 > hyb_on` at any time gives the plain full stash on the same array: the simplest way to compare. (A file keeps the
layout it was written with; for a fair comparison write it again.)

`cat /sys/module/ext4/parameters/hyb_stat` counts what happened; writing 0 clears it:

| counter | meaning |
|---|---|
| `cow`, `cow_blocks`, `new_blocks` | writes that went to free stripes, their 4K blocks, and how many of those were new data |
| `inplace_space`, `new_no_stripe` | no free stripe: in place, stashed by md |
| `inplace_sync` | small synced overwrites (`O_DSYNC`, `O_SYNC`): in place, stashed by md |
| `inplace_rows`, `not_eligible` | whole rows; cached, unaligned or larger writes: the usual ext4 way |
| `padding_blocks` | zeroes written to fill up stripes; the space is free again right after |
| `inplace_two_steps`, `inplace_waited` | overwrites in place that were kept from being a whole stripe, see "After a crash" |

## Parameters (`/sys/module/ext4/parameters`)

| name | default | |
|---|---|---|
| `hyb_on` | 0 | the switch |
| `hyb_nd`, `hyb_unit` | 8, 1 | data members; md stripe unit in 4K blocks. Read at the first write after a mount |
| `hyb_new` | Y | new data too, not only overwrites |
| `hyb_reserve_pct` | 5 | with less free space than this (%), small writes go in place |
| `hyb_pad_pct` | 100000 | allowed padding, % of the data; 0 = only writes that fill stripes. The default was the fastest |
| `hyb_sync` | N | Y: small synced overwrites move as well (4 to 7 times slower than in place) |
| `hyb_split` | Y | N: overwrites in place may be whole stripes: faster, less safe, see "After a crash" |
| `hyb_share` | N | for comparisons with `hyb_on=0`: new blocks written under the shared file lock |

The others (`hyb_test_*`, `hyb_srcu_on`, `hyb_meta_groups`, ...) are for the tests. Some of them cause errors or lost
data on purpose: leave them alone.

## Speed

MB/s of random writes with this prototype against the full stash alone (`hyb_on` 0), same array, same module. Cloud VM with
10 local NVMe drives and 32 vCPUs, kernel 6.12.0-211.66.1.el10_2, 8+2, chunk 128K, internal bitmap, `group_thread_cnt` 8,
`stripe_cache_size` 4096; the drives were run as if they had power loss protection (`queue/write_cache` = write through). Two
rounds of 8 s for each number, so take them as a first indication.

| fio, direct I/O | overwrites: stash | prototype | | new files: stash | prototype | |
|---|---|---|---|---|---|---|
| 4K, 1 writer | 9.4 | 18.5 | **2.0x** | 8.8 | 19.8 | **2.3x** |
| 4K, 16 writers | 97.7 | 198.8 | **2.0x** | 90.0 | 213.5 | **2.4x** |
| 4K, 4 writers, queue depth 8 | 176 | 364 | **2.1x** | 165 | 403 | **2.4x** |
| 64K, 16 writers | 605 | 1458 | **2.4x** | 565 | 1511 | **2.7x** |
| 48K records of 16 writers in one file | | | | 339 | 1355 | **4.0x** |
| 1M / 64K / 4K, 80 / 10 / 10 % of the writes, 8 writers, queue depth 16 | 1310 | 2761 | **2.1x** | 1318 | 2777 | **2.1x** |
| 4K, 16 writers, `O_DSYNC` | 97.4 | 96.4 | 1.0x | | | |
| no free stripe left: 4K, 16 writers | 98.4 | 101 | 1.0x | | | |
| no free stripe left: 64K, 16 writers | 567 | 522 | 0.9x | | | |

For new files the stash side had `hyb_share` = Y. Without it ext4 takes the file lock exclusively for new blocks, and a
comparison of many writers in one file mostly shows that lock.

## After a crash

The power cut tests here (all members stopped at their own moment in the middle of writes, then a start without one of
them) found no synced write lost, no block with wrong data, and every filesystem clean.

**One difference to expect in a test:** a direct write that has returned but was not synced may be gone after the crash:
the block then has its old data. With the full stash alone it was already in place when it returned. Use `O_DSYNC` or
`fsync` for what must be there, as on any filesystem; a test that checks returned, unsynced writes will report them.

What can be lost, by kind of write:

| write | after a cut in the middle, with a member missing |
|---|---|
| small direct write, still running | old or new data, readable |
| small direct write, returned, not synced | the same, until the journal commit (5 s); new data may be gone |
| small direct write, synced | there |
| overwrites of whole rows, writes over 1 MiB, cached writes (page cache) | the blocks **being written** may be unreadable (EIO), see below |

md keeps no stash record of a stripe that is overwritten **whole**: if the power fails in the middle of that and a member
is missing afterwards, neither the old nor the new blocks of that stripe may be readable. In an ordinary file that takes
writes of a whole row (1 MiB) at once, and it is the same without this prototype. But where this prototype has placed small
writes, 32 KiB in a row can be a whole stripe. So it takes care that direct writes up to 1 MiB never overwrite a stripe
whole, except as part of a whole row: a write that would is sent in two steps, or in pieces one after another if it goes the
usual ext4 way (memory that is not page aligned, registered buffers), and one that would complete a stripe together with others waits for them
(`hyb_split`). **Not** covered on such files:

- direct writes over 1 MiB, and cached overwrites;
- several writes at the same time that fill a stripe only together, if all of them lie in pieces of 128 KiB or more on the disk:
  it takes about a whole row of them, as in an ordinary file;
- new blocks that the usual ext4 way puts into the last gap of a stripe while the rest of it is being overwritten;
- everything while the prototype is not in use: a filesystem mounted with another `ext4.ko`, or with `hyb_on` 0 since the
  module was loaded. So for a crash test set `hyb_on` before the mount, also after the reboot.

Only one missing member was tested, not two.

## Limits

- **Small direct writes, 4K aligned, up to 1 MiB.** Cached I/O goes the usual way.
- **Free stripes run out.** There is no compaction yet. New data fills the disk to about 90 % before that matters. Random
  overwrites use up free stripes: on a half full filesystem they last until about half of the space has been overwritten,
  at 77 % full until about a quarter. After that small writes have about the speed of the full stash, until files are deleted.
- Files written in small pieces are read back slower in order: 0.97 to 0.74 of an ordinary file in the worst case found
  (48 KiB records of 16 writers in one file), because a batch leaves pieces of about 12 KiB.
- Synced overwrites that follow each other in a file written the same way (4K or 16K, queue depth 32) are slower than with
  the full stash alone: about 0.9 and 0.4 of its speed in a VM
  (random ones: 0.9 to 1.2).
- Overwrites of about 0.9 to 1 MiB from memory that is **not page aligned**, across two rows of the array, are sent in pieces,
  and the caller waits for each, also with libaio: in a VM 0.6 of the speed of the second version, which did not cut them, one at a
  time, and 0.3 at queue depth 32 from one thread. From page-aligned memory the speed is the same as before.
- One filesystem at a time; the log says so when a second one asks.
- No bigalloc, no encryption, no fast_commit; with a journal, `data=ordered` only.
- Freed blocks come back only when the reads and writes that were running at that time have ended. Close to full a write may
  therefore wait for a journal commit and for those.
- A program that writes from memory that never gets paged in (userfaultfd, a dead FUSE server) can hold up the unmount, and
  in rare cases other writes into the same stripes.

## Tests

As root, on a machine for tests: they unload `ext4`, make loop devices in `/dev/shm` (about 3 GB) and use `/dev/md180`-`187`.

```sh
cd tests
SUPER=/path/to/mdraid-super bash h1.sh             # SUPER: a built checkout; not needed if raidkm and mdadm are installed
bash suite.sh                                      # all of them, about 15 minutes; results in s-*.out
```

| | |
|---|---|
| `h1.sh` | random overwrites with verify while the caches are dropped, free block counts, e2fsck, a second mount |
| `h2.sh` | freed blocks used again while an older read or write of them is still running |
| `h3.sh` | the power cut test: needs `/var/tmp` on xfs with reflink and about 3 GB there. `CASES`, `NOFREE`, `SEQ`, `SPLIT`, `MEM`, `AT`: see its head |
| `h4.sh` | 1 MiB and 4 KiB overwrites of the same range, with readers |
| `h5.sh` | stripes at the ends of block groups |
| `h6.sh` | direct and mmap writes of the same blocks |
| `h7.sh` | growing the filesystem, changing parameters, swapon meanwhile |
| `h8.sh` | new data: empty files, holes, preallocation, appends, quota, a full disk |
| `h9.sh` | writes that go the usual ext4 way in pieces, also with a medium that fails in the middle |
| `h10.sh` | free blocks with old contents in the block device's cache; a block group that is found corrupt. Its ext4 error in the kernel log is made on purpose |

`h2.sh` and the `ctl` case of `h3.sh` contain controls that fail on purpose without the protection; the summary line counts
them as passed when they do. On a slow machine, or with a debug kernel, the race of `h2.sh` may not show ("without the
grace period the race does show"), and `h8.sh` may not get its disk full in time (`SEC=30` gives it more): with 0 wrong blocks
that says nothing about the prototype.

## Changes

- **2026-12-28, third version.**
  - Writes of about 0.9 to 1 MiB that go the usual ext4 way could still overwrite whole stripes in one step: where the blocks
    around them are in one piece on the disk, and when they do not begin at a multiple of 4 KiB. They are cut now too, into
    pieces as long as possible (mostly two). Whole rows are not cut, as before.
  - The checker of `h3.sh` looked at no other block of a write that had an unreadable one. It does now. The results above had no
    unreadable blocks with the prototype, so nothing was missed in them.
  - New cases for both in `h9.sh` and `suite.sh`.
- **2026-12-27, second version.** If you built the first one (srcversion `311F055C...` or `9E74B65C...`), please update.
  - Before free blocks are used, old contents of them in the block device's cache are dropped. Metadata that had been freed
    while it was being written back could otherwise land on new data. Not seen in practice; `h10.sh` shows it when made on purpose.
  - When ext4 finds a block group corrupt, small writes no longer go there, and one that is on its way is written the usual
    way instead of returning an error.

## Other kernels

`ext4-el10_2` is the ext4 of 6.12.0-211.66.1.el10_2, `ext4-el10_3` that of 6.12.0-264.21.1.el10_3; commit 16ad66c has
both unmodified, everything after it is the change. For another kernel apply that change to its `fs/ext4`:

```sh
git diff 16ad66c HEAD --relative=ext4-hybrid/ext4-el10_3 > hybrid.patch        # then: cd fs/ext4 && patch -p1 < hybrid.patch
```

## If something goes wrong

Useful to have: `uname -r`, `dmesg`, `modinfo -F srcversion ext4-el10_*/ext4.ko`, `hyb_stat`, `/sys/block/mdX/md/rk_stash`,
`/sys/block/mdX/md/rk_lost`, `mdadm --detail`, the `e2fsck -fn` output, and the fio line or program that wrote.
