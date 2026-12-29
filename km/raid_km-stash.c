// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * raidkm stash mode: the rings, the write side and recovery's scan.  See
 * raid_km_stash.h.  raid_km.c holds the hooks in the stripe path and
 * raidkm_stash_apply(), which solves one stripe.
 */
#include <linux/blkdev.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/crc32c.h>
#include <linux/highmem.h>
#include <linux/sched/mm.h>
#include <linux/delay.h>

#include "md.h"
#include "raid_km.h"
#include "raid_km-log.h"
#include "raid_km_rowmap.h"
#include "raid_km_lost.h"
#include "raid_km_snap.h"
#include "raid_km_stash.h"

#define RK_STASH_LAZY		(1 * HZ)
/* raidkm_stash_start: next_rseq this far above every record it saw */
#define RK_STASH_START_GAP	(1ULL << 32)
#define RK_STASH_FLUSH_US	10000	/* release flush rounds, at most */

/*
 * Parity before data (default): a stashed stripe writes its parity with FUA
 * and its data only after.  Off, parity and data go out together after the
 * stash: one ordered round less, and the crash model still finds no wrong
 * block, but more read errors -- a two-chunk write with one member missing,
 * and many more with two (ddmodel.py "S > P||Q||D").
 */
static bool stash_parity_first = true;
module_param(stash_parity_first, bool, 0644);
MODULE_PARM_DESC(stash_parity_first,
		 "stash mode: write a stashed stripe's parity (FUA) before its data (default Y)");

/*
 * m copies of a record with data, not m + 1: a dirty start without write
 * records or an intent log may miss at most m - 1 members (2 x missing <= m
 * at m = 2: one), so m copies leave one present.  The new data was only
 * ever on its own column's ring; the parity rings carry the record alone.
 * The written data columns count first (each holds the record with its
 * data), then parities until m.  A 1-block RMW at m = 2: data + one parity
 * ring, not both; two blocks or more: no parity ring at all.  Not on a
 * degraded array.  Not while a slot has a replacement, nor after a slot's
 * disk changed until the floor on disk passes every record sent before:
 * the new disk's ring starts empty (raidkm_stash_slot_changed), so a record
 * with a copy on the old disk would be down to m - 1, and one missing member
 * at a dirty start could take the last.  A forced start (start_dirty_degraded,
 * "data corruption possible") with m missing may find no copy of a stripe's
 * newest record; an older live record of the stripe on a present ring is
 * then taken as its newest, and its versions no longer match the stripe:
 * recovery may restore the older version or judge parity torn against the
 * wrong record.  m + 1 copies avoided that: stash_copies_m=0 keeps them,
 * and also turns off records without data and their rotation.
 */
/*
 * A 1-block write's record needs no copy of the new data.  It holds the old
 * and new hash of the block and of every parity, so a start tells the
 * version of each of those m + 1 members that is present.  A dirty start
 * without write records or an intent log misses f members, 2f <= m; say
 * f_u untouched and f_t of the m + 1.  Of the m + 1 - f_t present, at
 * least half share a version v, and with them and the k - 1 - f_u
 * untouched columns present, k columns are known at v when
 * ceil((m + 1 - f_t) / 2) >= f_u + 1 -- true for every split with 2f <= m.
 * So the stripe always solves at all-new or all-old (raidkm_stash_apply
 * tries both), and the block goes back to that version: the write was not
 * acknowledged.  The data's own ring then needs no 4 KiB copy, only the
 * record.  It needs what that rests on: every entry with its old hash (an
 * RMW, not an RCW or a skipped old block), every member in sync, a member
 * write that lands whole (atomic4k, as stash_rmw1: a torn block is of no
 * version), and no volatile cache (an acknowledged write lost from one
 * would be restored from its ring for a later record of the stripe,
 * rk_stash_expect).  Only where rk_stash_m_copies_ok() holds: with write records a
 * start may miss m members, and then it would not hold (m = 2, both
 * untouched: one of D, P, Q at a version is not enough).
 * Fixed cases: tools/raidkm-test-stash.sh LT_ONLY=h3 (S27).
 */
static bool stash_rmw1_nodata = true;
module_param(stash_rmw1_nodata, bool, 0644);
MODULE_PARM_DESC(stash_rmw1_nodata,
		 "stash mode: a 1-block write's record carries no copy of the new data (its hashes decide) (default Y)");

/*
 * A record without data goes to any m rings (rk_stash_m_copies_ok), not
 * to its stripe's members: m rings in turn, the same ones for N records
 * running.  Group commit then packs many records into one ring write
 * (4 KiB random writes, 8+2, QD32: 4.3 member writes per write instead of
 * 5.4).  Recovery reads every ring.  0: the stripe's own members.
 */
static unsigned int stash_rec_rotate = 64;
module_param(stash_rec_rotate, uint, 0644);
MODULE_PARM_DESC(stash_rec_rotate,
		 "stash mode: a record without data goes to m rings in turn, changing every N records (0 = its stripe's members) (default 64)");

static bool stash_copies_m = true;
module_param(stash_copies_m, bool, 0644);
MODULE_PARM_DESC(stash_copies_m,
		 "stash mode: a record with data goes to m rings, not m + 1 (the written data columns, then parities) (default Y)");

/*
 * One block by RMW: its record has the old hash of the block and of every
 * parity, so a start tells each one's version whatever landed, and with one
 * member missing there are at most two unknowns (the missing block, and the
 * old block where the new one is on disk) for the two parities.  Parity and
 * data then go out together, one ordered round less.  Not on a degraded
 * array, and not on members that may tear a 4 KiB write (512-byte physical
 * blocks): a torn block is of no version, one more unknown.  (Crash model: notes/md-kmec/stash-model-2026-12-01, skip1.)
 */
static int stash_rmw1 = 1;
module_param(stash_rmw1, int, 0644);
MODULE_PARM_DESC(stash_rmw1,
		 "stash mode: a one-block read-modify-write sends parity and data together: 0 never, 1 if every member has 4 KiB physical blocks (default), 2 always (TESTING: a torn block may then not be solved)");

/*
 * What the stash covers, per array (mdadm --lost-list=stash or =stash-meta,
 * RAIDKM_LAYOUT_STASH_META): every partial-stripe write, or metadata only --
 * writes a filesystem marks REQ_META (jbd2 tags every journal block so), the
 * ones a journal replay at mount must read back.  Either way a write to a
 * stripe that may still hold a live record goes through the stash, so a
 * stripe's newest record stays its last write.  stash_scope overrides the
 * array's choice for tests: -1 = the array's (default), 0 = all, 1 = meta.
 */
static int stash_scope = -1;
module_param(stash_scope, int, 0644);
MODULE_PARM_DESC(stash_scope,
		 "TESTING: -1 = the array's choice (default), 0 = every partial-stripe write, 1 = metadata (REQ_META) writes only");

static bool stash_test_no_map;
module_param(stash_test_no_map, bool, 0644);
MODULE_PARM_DESC(stash_test_no_map,
		 "TESTING ONLY: stash-meta ignores the metadata-row map when it decides (the map is still kept)");

/*
 * Write records, prototype: every stripe-cache write and every direct row
 * write leaves a record (data or not) before it goes in place.  For the cost
 * measurement only: recovery does not use them yet, and the scan skips them.
 */
static bool stash_test_rec;
module_param(stash_test_rec, bool, 0644);
MODULE_PARM_DESC(stash_test_rec,
		 "TESTING ONLY (prototype): every write leaves a stash record (data-less where the stash does not cover it), for the cost measurement");

/*
 * Records on the parity members only (prototype, cost measurement): a
 * data-less record is needed only where recovery decodes from parity, and
 * every parity it uses is present, so its member holds the record; with
 * both parities missing all k data columns are present.  m copies, not
 * m + 1.  Recovery is not yet adapted (floor and settle rules).
 */
static bool stash_test_rec_pm;
module_param(stash_test_rec_pm, bool, 0644);
MODULE_PARM_DESC(stash_test_rec_pm,
		 "TESTING ONLY (prototype): data-less write records go to the stripe's m parity members only (cost measurement)");

static bool stash_test_rec_trust;
module_param(stash_test_rec_trust, bool, 0644);
MODULE_PARM_DESC(stash_test_rec_trust,
		 "TESTING ONLY (prototype): treat stash_test_rec as the array's write-record layout: a dirty start may miss m members (only safe if stash_test_rec was on since the array was created)");

/*
 * Stash devices, prototype (cost measurement, write side only): a list of
 * block devices outside the array, read when an array starts.  Every record
 * and its stash data go to each of them (one copy per device) instead of
 * the members' rings; the members write nothing extra.
 */
static char stash_test_ext[512];
module_param_string(stash_test_ext, stash_test_ext, sizeof(stash_test_ext),
		    0644);
MODULE_PARM_DESC(stash_test_ext,
		 "TESTING ONLY (prototype): comma-separated stash devices, opened at array start; records and stash data go there instead of the members (recovery does not read them)");

/*
 * Group commit for stripe records: a ring with this many units in flight
 * keeps its open unit open, and the next completion sends everything that
 * gathered meanwhile in one unit.  0 = off: every md worker batch closes
 * and sends its units at once (as before).
 */
static int stash_gc_depth = 1;
module_param(stash_gc_depth, int, 0644);
MODULE_PARM_DESC(stash_gc_depth,
		 "stash: units in flight per ring before stripe records wait for a completion (group commit); 0 = off (default 1)");

static bool stash_test_no_mixed;
module_param(stash_test_no_mixed, bool, 0644);
MODULE_PARM_DESC(stash_test_no_mixed,
		 "TESTING ONLY: recovery does not solve a stripe whose parities are at different versions (negative control)");

/* raidkm_stash_apply's mixed version: sound only with parity first (no
 * data write starts while a parity may still be old; but see stash_rmw1) */
bool raidkm_stash_mixed_ok(void)
{
	return READ_ONCE(stash_parity_first) && !READ_ONCE(stash_test_no_mixed);
}

/*
 * Two-phase records (P2): the intent with the reads, the full record with
 * the member writes; the ack waits for both.  The write path keeps stock's
 * two serial steps (reads, then writes) when the stash ring is no slower
 * than a member read.  Write records only.
 */
static bool stash_two_phase;
module_param(stash_two_phase, bool, 0644);
MODULE_PARM_DESC(stash_two_phase,
		 "write records: an intent record with the reads, the full record with the member writes, ack after both (default N)");

/*
 * Parity first only where the record carries stash data (P1): the mixed
 * decode needs it there, and only there; a data-less record's stripe is
 * solved by positively identified versions or listed.
 */
/*
 * The full record after an intent is on the write's ack path: send its
 * units at once in the write pass (no wait for the end of the md worker's
 * batch, no group-commit hold).  More stash-ring writes, less latency.
 */
static bool stash_rec_now;
module_param(stash_rec_now, bool, 0644);
MODULE_PARM_DESC(stash_rec_now,
		 "two-phase records: the full record's units go out at once in the write pass (default N)");

/*
 * Early ack (two-phase records): a data-less write is acknowledged once its
 * member writes are done, before its full record is on disk.  A flush
 * (REQ_PREFLUSH) waits for every full record issued before it, and a FUA
 * write or a stripe whose record carries data still waits for its own --
 * so what a flush or FUA promises is as before.  The cost: an acked,
 * unflushed write whose full record did not land counts as torn after a
 * crash with m members missing (listed: a read error, never wrong data).
 */
static bool stash_ack_early;
module_param(stash_ack_early, bool, 0644);
MODULE_PARM_DESC(stash_ack_early,
		 "two-phase records: ack data-less writes before their full record is on disk; flushes and FUA writes still wait (default N)");

/*
 * Stash units go out from the md thread or the worker that filled them, not
 * from an idle group worker's empty pass (which then completes them on its
 * own CPU and hands the stripe back through a wakeup); and a group-commit
 * unit waiting for the one in flight is sent by the md thread, woken by the
 * completion, instead of by a kworker.
 */
/*
 * Late records (two-phase): the stash's CPU work comes off the stripe's
 * critical path.  A pass only marks the stripe (STRIPE_STASH_INTENT_DUE /
 * B_DUE); raidkm_stash_batch_tail(), after the md worker's batch, flushes
 * the plug -- the member reads and writes go -- and only then builds and
 * sends the intents and full records.  The intent still lands before the
 * reads complete (the write pass waits for it as before); a data-less full
 * record goes with or just after its member writes, which is what they
 * already were to each other (concurrent).
 */
static bool stash_intent_late = true;
module_param(stash_intent_late, bool, 0644);
MODULE_PARM_DESC(stash_intent_late,
		 "two-phase: the intent is built and sent after the batch's reads are submitted (default Y)");

/*
 * A late full record's hashes and units are built by an unbound kworker,
 * one work item per md worker batch, not by the md worker: the stripe stays
 * held (no pass, its pages as written) until its record is hashed.
 */
static bool stash_b_offload = true;
module_param(stash_b_offload, bool, 0644);
MODULE_PARM_DESC(stash_b_offload,
		 "two-phase: late full records hashed and placed by an unbound kworker, not the md worker (default Y)");

/* offload a batch's late full records only from this many (their hashes
 * are taken inline either way; the placement -- st->lock, units -- leaves
 * the md worker; measured: offloading one alone is still the better) */
static unsigned int stash_b_offload_min = 1;
module_param(stash_b_offload_min, uint, 0644);
MODULE_PARM_DESC(stash_b_offload_min,
		 "two-phase: offload a batch's late full records only from this many (default 1)");

static bool stash_full_late = true;
module_param(stash_full_late, bool, 0644);
MODULE_PARM_DESC(stash_full_late,
		 "two-phase: a data-less full record's hashes and units after the batch's member writes are submitted (default Y)");

static bool stash_issue_md = true;
module_param(stash_issue_md, bool, 0644);
MODULE_PARM_DESC(stash_issue_md,
		 "stash units issued by the md thread, not by idle group workers or a kworker (default Y)");

/*
 * The old hashes of an RMW (old data and parity, for recovery to tell old
 * from torn) are taken where each read completes -- on whichever CPU takes
 * the device's completion -- not in the md worker's pass that builds the
 * write (raidkm_stash_note_old).  Format unchanged.
 */
static bool stash_old_at_read_p = true;
module_param_named(stash_old_at_read, stash_old_at_read_p, bool, 0644);
MODULE_PARM_DESC(stash_old_at_read,
		 "old-block hashes of a stashed RMW taken at read completion, not in the md worker (default Y)");

bool raidkm_stash_old_at_read(void)
{
	return READ_ONCE(stash_old_at_read_p);
}

/* TEST ONLY: hash again where the old hash is used and count stale ones */
static bool stash_test_pre_verify_p;
module_param_named(stash_test_pre_verify, stash_test_pre_verify_p, bool, 0644);
MODULE_PARM_DESC(stash_test_pre_verify,
		 "TEST ONLY: check every old hash taken at read completion against the page when it is used (default N)");

bool raidkm_stash_test_pre_verify(void)
{
	return READ_ONCE(stash_test_pre_verify_p);
}

bool raidkm_stash_issue_md(void)
{
	return READ_ONCE(stash_issue_md);
}

/*
 * Two-phase records hold no stripe reference while their units are out: a
 * reference would keep the stripe from its next pass (raid5_release_stripe
 * queues it only at count 0), so a read or member-write completion would
 * wait for the stash unit too, and neither the early ack nor anything else
 * could run ahead of it.  Instead an idle stripe with a record in flight
 * parks (do_release_stripe), and the record's completion kicks it.
 */
/* TEST ONLY (UNSAFE: records carry no usable hashes, recovery is wrong):
 * the cost of hashing every written block, measured */
bool raidkm_stash_test_nohash;
module_param_named(stash_test_nohash, raidkm_stash_test_nohash, bool, 0644);
MODULE_PARM_DESC(stash_test_nohash,
		 "TEST ONLY, UNSAFE: skip all stash block hashes (default N)");

/*
 * A unit holding only data-less full records (two-phase, early ack: nothing
 * waits for them but a flush, whose barrier sends them) may wait up to this
 * long for the next write's intent to ride with it -- one stash write where
 * there were two.  0: off.  Data, FUA, a barrier, ring pressure: at once.
 */
static unsigned int stash_full_lazy_us;
module_param(stash_full_lazy_us, uint, 0644);
MODULE_PARM_DESC(stash_full_lazy_us,
		 "two-phase: hold a unit of data-less full records this long for the next intent (default 0 = off)");

static bool rk_stash_hold_full(struct rk_stash_io *io, ktime_t now)
{
	unsigned int us = READ_ONCE(stash_full_lazy_us);

	/* without early acks every data-less write's ack waits for it */
	return us && READ_ONCE(stash_ack_early) && io->only_full &&
	       ktime_us_delta(now, io->t_open) < (s64)us;
}

static bool stash_noref;
module_param(stash_noref, bool, 0644);
MODULE_PARM_DESC(stash_noref,
		 "two-phase records hold no stripe reference; idle stripes park until their record is on disk (default N)");

/* do_release_stripe, device_lock: park this idle stripe? */
bool raidkm_stash_park_busy(struct stripe_head *sh)
{
	struct rk_stash_sst *sst = sh->stash_st;

	return sst && sst->noref && (atomic_read(&sst->io_pending) ||
				     atomic_read(&sst->bpending) > 0);
}

/* do_release_stripe, device_lock: a no-reference record whose units are all
 * on disk, still attached (its stripe has not run check_done since) */
bool raidkm_stash_park_idle_done(struct stripe_head *sh)
{
	struct rk_stash_sst *sst = sh->stash_st;

	int i;

	if (!sst || !sst->noref || atomic_read(&sst->io_pending) ||
	    atomic_read(&sst->bpending) > 0)
		return false;
	if (!sst->intent || sst->b_issued)
		return true;
	/* an intent whose write has not gone out: check_done finishes it
	 * only with no write left (else the stripe's own work goes on) */
	for (i = 0; i < sh->disks; i++)
		if (sh->dev[i].towrite || sh->dev[i].written)
			return false;
	return true;
}

struct list_head *raidkm_stash_park_list(struct r5conf *conf)
{
	return &conf->stash->park;
}

/* TEST ONLY (UNSAFE, measurement): the member writes do not wait for the
 * intent -- with stash_ack_early, no stash wait is left in the write path */
static bool stash_test_intent_nowait;
module_param(stash_test_intent_nowait, bool, 0644);
MODULE_PARM_DESC(stash_test_intent_nowait,
		 "TEST ONLY, UNSAFE: member writes do not wait for the intent record (default N)");

static bool stash_pf_data_only;
module_param(stash_pf_data_only, bool, 0644);
MODULE_PARM_DESC(stash_pf_data_only,
		 "parity first only for stripes whose record carries stash data (default N)");

static int rk_stash_gcd(void)
{
	int d = READ_ONCE(stash_gc_depth);

	return d > 0 ? d : 1;
}

static bool rk_stash_rec(struct raidkm_stash *st)
{
	/* (the test switch only at 4 KiB: write records keep 4 KiB stripes,
	 * raidkm_stash_big_blocker) */
	return st->rec || (READ_ONCE(stash_test_rec) &&
			   RAID5_STRIPE_SIZE(st->conf) == RK_STASH_BLK);
}

/* rings in use: the members', or the stash devices' after them */
static int rk_stash_ring0(struct raidkm_stash *st)
{
	return st->next ? st->ext0 : 0;
}

static int rk_stash_nring(struct raidkm_stash *st)
{
	return st->next ? st->ext0 + st->next : st->conf->raid_disks;
}

static bool rk_stash_is_ext(struct raidkm_stash *st, int r)
{
	return st->next && r >= st->ext0;
}

static struct block_device *rk_stash_ext_bdev(struct raidkm_stash *st, int r)
{
	int e = r - st->ext0;

	if (READ_ONCE(st->ext_failed[e]))
		return NULL;
	return file_bdev(st->ext_file[e]);
}

bool raidkm_stash_rec_on(struct r5conf *conf)
{
	struct raidkm_stash *st = conf->stash;

	return st && !READ_ONCE(st->pending) && rk_stash_rec(st);
}

static bool rk_stash_meta_only(struct raidkm_stash *st)
{
	int s = READ_ONCE(stash_scope);

	return s < 0 ? st->meta : s == 1;
}

/* does a bio this stripe is writing carry REQ_META? */
static bool rk_stash_writes_meta(struct r5conf *conf, struct stripe_head *sh)
{
	int i;

	for (i = 0; i < sh->disks; i++) {
		struct r5dev *dev = &sh->dev[i];
		struct bio *bi;

		for (bi = dev->written;
		     bi && bi->bi_iter.bi_sector <
			   dev->sector + RAID5_STRIPE_SECTORS(conf);
		     bi = r5_next_bio(conf, bi, dev->sector))
			if (bi->bi_opf & REQ_META)
				return true;
	}
	return false;
}

/* this cycle's bios (dev->written) cover @dev's whole block */
static bool rk_stash_dev_whole(struct r5conf *conf, struct r5dev *dev)
{
	sector_t cov = dev->sector;
	sector_t end = dev->sector + RAID5_STRIPE_SECTORS(conf);
	struct bio *bi;

	for (bi = dev->written; bi && bi->bi_iter.bi_sector <= cov && cov < end;
	     bi = r5_next_bio(conf, bi, dev->sector))
		if (bio_end_sector(bi) > cov)
			cov = bio_end_sector(bi);
	return cov >= end;
}

/* testing only: find the records but put nothing right, so the suites can
 * show what the stash adds on the same crash image */
static bool stash_test_no_apply;
module_param(stash_test_no_apply, bool, 0644);
MODULE_PARM_DESC(stash_test_no_apply,
		 "TESTING ONLY: a dirty start finds the stash records but applies none");

sector_t raidkm_stash_reserve_sectors(int layout)
{
	/* stash-meta: the metadata-row map after the rings */
	if (!(layout & RAIDKM_LAYOUT_STASH))
		return 0;
	return RK_STASH_SECTORS +
	       (layout & RAIDKM_LAYOUT_STASH_META ? RK_SMAP_SECTORS : 0);
}

static u32 rk_stash_blk_crc(void *blk)
{
	struct rk_stash_hdr *h = blk;
	u32 saved = h->hcrc, c;

	h->hcrc = 0;
	c = raidkm_crc32c_buf(blk, RK_STASH_BLK);
	h->hcrc = saved;
	return c;
}

/* a block's version: xxh64 (see struct rk_stash_ent) */
static u64 rk_stash_page_hash(struct page *pg, unsigned int off)
{
	void *a = kmap_local_page(pg);
	u64 h = raidkm_stash_hash((u8 *)a + off, RK_STASH_BLK);

	kunmap_local(a);
	return h;
}

/* 4 KiB piece @p of a stripe block at @pg + @off (a unit above 4 KiB is one
 * compound page per member) */
static u64 rk_stash_piece_hash(struct page *pg, unsigned int off, int p)
{
	off += p << 12;
	return rk_stash_page_hash(rk_page_at(pg, off),
				  offset_in_page(off));
}

static struct md_rdev *rk_stash_rdev(struct raidkm_stash *st, int member)
{
	struct md_rdev *rdev = READ_ONCE(st->conf->disks[member].rdev);

	if (!rdev || test_bit(Faulty, &rdev->flags) || !rdev->bdev)
		return NULL;
	return rdev;
}

static bool rk_smap_test(struct raidkm_stash *st, u64 row);
static int rk_smap_load(struct raidkm_stash *st);

/* ring position -> member sector (data_offset relative) */
static sector_t rk_stash_pos_sector(struct raidkm_stash *st, u64 pos)
{
	return st->region + (sector_t)(pos % RK_STASH_NBLK) * (RK_STASH_BLK >> 9);
}

/* ---- release ------------------------------------------------------------ */

static void rk_stash_wake_no_space(struct raidkm_stash *st)
{
	struct stripe_head *sh;
	unsigned long flags;
	LIST_HEAD(list);

	spin_lock_irqsave(&st->slock, flags);
	list_splice_init(&st->no_space, &list);
	spin_unlock_irqrestore(&st->slock, flags);
	while (!list_empty(&list)) {
		sh = list_first_entry(&list, struct stripe_head, log_list);
		list_del_init(&sh->log_list);
		clear_bit(STRIPE_STASH_WAIT, &sh->state);
		set_bit(STRIPE_HANDLE, &sh->state);
		raid5_release_stripe(sh);
	}
	wake_up(&st->wait);	/* late full records waiting for room (process context: may sleep) */
	if (!list_empty_careful(&st->b_retry) && !READ_ONCE(st->stopping))
		queue_work(st->wq, &st->bretry_work);
}

#define RK_STASH_POOL_MAX	256

static void rk_stash_io_free(struct rk_stash_io *io)
{
	struct raidkm_stash *st = io->st;
	unsigned long flags;

	spin_lock_irqsave(&st->slock, flags);
	if (st->npool < RK_STASH_POOL_MAX) {
		list_add(&io->ring, &st->pool);
		st->npool++;
		io = NULL;
	}
	spin_unlock_irqrestore(&st->slock, flags);
	if (io) {
		__free_page(io->hdr);
		kfree(io);
	}
}

/* at least @need free units in the pool; may sleep (GFP_NOIO) */
static int rk_stash_refill(struct raidkm_stash *st, int need)
{
	while (READ_ONCE(st->npool) < need) {
		struct rk_stash_io *io = kzalloc(sizeof(*io), GFP_NOIO);
		unsigned long flags;

		if (io)
			io->hdr = alloc_page(GFP_NOIO);
		if (!io || !io->hdr) {
			kfree(io);
			return -ENOMEM;
		}
		io->st = st;
		spin_lock_irqsave(&st->slock, flags);
		list_add(&io->ring, &st->pool);
		st->npool++;
		spin_unlock_irqrestore(&st->slock, flags);
	}
	return 0;
}

static void rk_stash_pool_free(struct raidkm_stash *st)
{
	struct rk_stash_io *io, *n;

	list_for_each_entry_safe(io, n, &st->pool, ring) {
		list_del(&io->ring);
		__free_page(io->hdr);
		kfree(io);
	}
	st->npool = 0;
}

/*
 * @io's ring room goes back once it is on disk, holds no unreleased record,
 * and the floor on disk is past every record in it.  The last condition
 * keeps the rings honest: a newer record of a stripe must not be written
 * over while an older one of the same stripe -- in another member's ring
 * -- still counts as live at recovery because the floor lags behind an
 * unrelated slow stripe; recovery would take the older one for the newest
 * and solve the stripe from a stale record (found by a mixed ext4 crash
 * run: garbage inode blocks).  Called with st->slock held; true when the
 * caller frees it.
 */
static bool rk_stash_io_try_release_locked(struct rk_stash_io *io)
{
	if (io->released || !io->done || atomic_read(&io->unreleased) ||
	    io->max_rseq >= io->st->floor_disk)
		return false;
	io->released = true;
	list_del_init(&io->ring);
	return true;
}

/*
 * The floor recovery is sure to find: a dirty start may miss up to m - 1
 * members (the lost list's limit), so a floor counts only once m members
 * have it on disk -- the m-th largest of the per-member floors.  Recovery
 * reads the largest floor of the members it has, never less than this.
 */
static u64 rk_stash_floor_safe_locked(struct raidkm_stash *st)
{
	/* write records, or an intent log: a start may miss m members, so
	 * m + 1 must have it */
	int n = st->conf->raid_disks, i, j;
	int m = st->conf->m + (rk_stash_rec(st) || st->conf->il);
	int gone = 0;
	u64 top[RAIDKM_MAX_M + 2] = { 0 };

	if (st->next) {
		/* stash devices: every copy is a full copy; a floor counts
		 * once every device still working has it */
		u64 f = U64_MAX;
		bool any = false;

		for (i = 0; i < st->next; i++) {
			if (READ_ONCE(st->ext_failed[i]))
				continue;
			any = true;
			f = min(f, st->mfloor[st->ext0 + i]);
		}
		return any ? f : 0;
	}

	/* the members gone are among those the start may miss */
	if (st->conf->il && !rk_stash_rec(st)) {
		for (i = 0; i < n; i++) {
			struct md_rdev *rdev = READ_ONCE(st->conf->disks[i].rdev);

			gone += !rdev || test_bit(Faulty, &rdev->flags);
		}
		m = max(st->conf->m, m - gone);
		m = min(m, max(1, n - gone));
	}
	for (i = 0; i < n; i++) {
		struct md_rdev *rdev = READ_ONCE(st->conf->disks[i].rdev);
		u64 f = st->mfloor[i];

		/* a member already gone will be missing at the start too */
		if (!rdev || test_bit(Faulty, &rdev->flags))
			continue;
		for (j = 0; j < m; j++)
			if (f > top[j]) {
				memmove(&top[j + 1], &top[j],
					(m - 1 - j) * sizeof(top[0]));
				top[j] = f;
				break;
			}
	}
	return top[m - 1];
}

/* the floor on disk moved: units that were waiting for it go back */
static void rk_stash_reclaim_locked(struct raidkm_stash *st,
				    struct list_head *freeme)
{
	int i;

	for (i = rk_stash_ring0(st); i < rk_stash_nring(st); i++) {
		struct rk_stash_io *io, *n;

		list_for_each_entry_safe(io, n, &st->ring[i].ios, ring)
			if (rk_stash_io_try_release_locked(io))
				list_add_tail(&io->ring, freeme);
	}
}

static void rk_stash_sst_release(struct raidkm_stash *st,
				 struct rk_stash_sst *sst)
{
	struct rk_stash_io *io, *n;
	unsigned long flags;
	LIST_HEAD(freeme);
	bool empty;
	int i;

	if (sst->acked_early)
		atomic_dec(&st->n_acked_early);
	spin_lock_irqsave(&st->slock, flags);
	list_del(&sst->order);
	empty = list_empty(&st->unreleased);
	for (i = 0; i < sst->nio; i++) {
		io = sst->io[i];
		if (atomic_dec_and_test(&io->unreleased) &&
		    rk_stash_io_try_release_locked(io))
			list_add_tail(&io->ring, &freeme);
	}
	spin_unlock_irqrestore(&st->slock, flags);
	kfree(sst);
	list_for_each_entry_safe(io, n, &freeme, ring) {
		list_del(&io->ring);
		rk_stash_io_free(io);
	}
	if (!list_empty(&st->no_space))
		rk_stash_wake_no_space(st);
	else if (empty)
		wake_up(&st->wait);	/* raidkm_stash_quiesce */
	if (!READ_ONCE(st->stopping) && !delayed_work_pending(&st->lazy))
		queue_delayed_work(st->wq, &st->lazy, RK_STASH_LAZY);
}

static bool rk_stash_any_wc(struct raidkm_stash *st)
{
	struct r5conf *conf = st->conf;
	int i;

	for (i = 0; i < conf->raid_disks; i++)
		if (st->ring[i].wc)
			return true;
	return false;
}

/* stash_copies_m: is a replacement being built, or ready to take over? */
static bool rk_stash_any_replacement(struct r5conf *conf)
{
	int i;

	for (i = 0; i < conf->raid_disks; i++)
		if (READ_ONCE(conf->disks[i].replacement))
			return true;
	return false;
}

/*
 * May a record go to m rings, not m + 1 (stash_copies_m, a record without
 * data, and a data-less record on rotating rings)?  Only with stash_copies_m
 * on (0 keeps every record whole on m + 1 rings), and where a dirty start may
 * miss at most m - 1 members (no write records, no intent log, no stash
 * devices, not degraded), and where every ring the record goes to stays: no
 * replacement, and not until the floor on disk passes a slot's disk change.
 */
static bool rk_stash_m_copies_ok(struct r5conf *conf, struct raidkm_stash *st)
{
	return READ_ONCE(stash_copies_m) && !rk_stash_rec(st) &&
	       !conf->il && !st->next && !conf->mddev->degraded &&
	       READ_ONCE(st->floor_disk) >= READ_ONCE(st->cut_hold_rseq) &&
	       !rk_stash_any_replacement(conf);
}

/* which members (or their replacements) have a volatile cache; a slot with
 * no member has none (a disk that joins it is looked at before it is written:
 * raidkm_stash_slot_changed).  At the start, and when a slot's disk changes. */
static void rk_stash_wc_update(struct raidkm_stash *st)
{
	struct r5conf *conf = st->conf;
	bool a4k = true;
	int i;

	rcu_read_lock();
	for (i = 0; i < conf->raid_disks; i++) {
		struct md_rdev *rdev = READ_ONCE(conf->disks[i].rdev);
		struct md_rdev *repl = READ_ONCE(conf->disks[i].replacement);

		WRITE_ONCE(st->ring[i].wc,
			   (rdev && rdev->bdev && bdev_write_cache(rdev->bdev)) ||
			   (repl && repl->bdev && bdev_write_cache(repl->bdev)));
		if ((rdev && rdev->bdev && bdev_physical_block_size(rdev->bdev) < 4096) ||
		    (repl && repl->bdev && bdev_physical_block_size(repl->bdev) < 4096))
			a4k = false;
	}
	rcu_read_unlock();
	WRITE_ONCE(st->atomic4k, a4k);
}

/* ---- unrecorded writes a volatile cache may lose (st->uf_*) ------------- */

#define RK_STASH_UF_BITS_ROW	14
#define RK_STASH_UF_BITS_SH	18

static u64 *rk_stash_uf_row(struct raidkm_stash *st, u64 row)
{
	return &st->uf_row[hash_64(row, RK_STASH_UF_BITS_ROW)];
}

static u64 *rk_stash_uf_sh(struct raidkm_stash *st, sector_t sector)
{
	return &st->uf_sh[hash_64(sector >> 3, RK_STASH_UF_BITS_SH)];
}

/*
 * A write with no record is complete (before its ack, and before anything
 * else may write its stripe or row): a round of flushes that begins from here
 * on makes it durable.  @row: a whole row, else the 4 KiB stripe at @sector.
 */
void raidkm_stash_unrec_done(struct r5conf *conf, sector_t sector, bool row)
{
	struct raidkm_stash *st = conf->stash;
	u64 *p, old, gen;

	if (!st || !st->uf_row || !rk_stash_any_wc(st))
		return;
	p = row ? rk_stash_uf_row(st, div_u64(sector, conf->chunk_sectors)) :
		  rk_stash_uf_sh(st, sector);
	/* the members' completions before the round's number */
	smp_mb();
	gen = READ_ONCE(st->uf_gen) + 1;
	/* forward only: another stripe may share the slot */
	old = READ_ONCE(*p);
	while (old < gen && !try_cmpxchg(p, &old, gen))
		;
}

/* every 4 KiB stripe of @sh (a unit above 4 KiB is recorded per piece) */
void raidkm_stash_sh_unrec_done(struct r5conf *conf, struct stripe_head *sh)
{
	sector_t p;

	for (p = 0; p < RAID5_STRIPE_SECTORS(conf); p += 8)
		raidkm_stash_unrec_done(conf, sh->sector + p, false);
}

static bool stash_test_no_preflush;
module_param(stash_test_no_preflush, bool, 0644);
MODULE_PARM_DESC(stash_test_no_preflush,
		 "TESTING ONLY: a stashed write does not wait for the flush of an earlier unrecorded one (negative control, cost)");

/* must a stashed write of the stripe at @sector wait for a flush round?
 * Asks for it.  Every 4 KiB stripe of the unit. */
static bool rk_stash_uf_wait(struct raidkm_stash *st, sector_t sector, u64 row)
{
	unsigned long flags;
	bool queue = false;
	sector_t p;
	u64 need;

	if (!st->uf_row || !rk_stash_any_wc(st) ||
	    READ_ONCE(stash_test_no_preflush))
		return false;
	need = READ_ONCE(*rk_stash_uf_row(st, row));
	for (p = 0; p < RAID5_STRIPE_SECTORS(st->conf); p += 8)
		need = max(need, READ_ONCE(*rk_stash_uf_sh(st, sector + p)));
	if (need <= smp_load_acquire(&st->uf_done))
		return false;
	atomic64_inc(&st->preflushes);
	spin_lock_irqsave(&st->slock, flags);
	st->uf_want = max(st->uf_want, need);
	if (!st->flushing) {
		st->flushing = true;
		queue = true;
	}
	spin_unlock_irqrestore(&st->slock, flags);
	if (queue)
		queue_work(st->wq, &st->flush_work);
	else
		wake_up(&st->flush_wait);
	return true;
}

struct rk_stash_flush {
	atomic_t		pending;
	struct completion	done;
};

static void rk_stash_flush_endio(struct bio *bio)
{
	struct rk_stash_flush *f = bio->bi_private;

	if (atomic_dec_and_test(&f->pending))
		complete(&f->done);
}

/* one flush to every member with a volatile cache, all at once */
static void rk_stash_flush_members(struct raidkm_stash *st)
{
	struct r5conf *conf = st->conf;
	struct rk_stash_flush f;
	struct bio **bios;
	struct md_rdev **rdevs;
	int i, n = 2 * conf->raid_disks;	/* replacements, then members: one
					 * that takes its slot over meanwhile
					 * (raid5_remove_disk: rdev first) is
					 * seen as one or the other */

	bios = kcalloc(n, sizeof(*bios), GFP_NOIO);
	rdevs = kcalloc(n, sizeof(*rdevs), GFP_NOIO);
	atomic_set(&f.pending, 1);
	init_completion(&f.done);
	for (i = 0; i < n; i++) {
		int d = i % conf->raid_disks;
		struct md_rdev *rdev;

		if (i == conf->raid_disks)
			smp_rmb();	/* raid5_remove_disk */
		if (!READ_ONCE(st->ring[d].wc))
			continue;
		rcu_read_lock();
		rdev = i < conf->raid_disks ? READ_ONCE(conf->disks[d].replacement) :
					      READ_ONCE(conf->disks[d].rdev);
		if (rdev && !test_bit(Faulty, &rdev->flags) && rdev->bdev)
			atomic_inc(&rdev->nr_pending);
		else
			rdev = NULL;
		rcu_read_unlock();
		if (!rdev)
			continue;
		if (!bios || !rdevs) {		/* one at a time, then */
			if (blkdev_issue_flush(rdev->bdev))
				md_error(conf->mddev, rdev);
			rdev_dec_pending(rdev, conf->mddev);
			continue;
		}
		rdevs[i] = rdev;
		bios[i] = bio_alloc(rdev->bdev, 0, REQ_OP_WRITE | REQ_PREFLUSH,
				    GFP_NOIO);
		bios[i]->bi_private = &f;
		bios[i]->bi_end_io = rk_stash_flush_endio;
		atomic_inc(&f.pending);
		submit_bio(bios[i]);
	}
	if (atomic_dec_and_test(&f.pending))
		complete(&f.done);
	wait_for_completion_io(&f.done);
	for (i = 0; bios && rdevs && i < n; i++) {
		if (!bios[i])
			continue;
		if (bios[i]->bi_status)
			md_error(conf->mddev, rdevs[i]);
		bio_put(bios[i]);
		rdev_dec_pending(rdevs[i], conf->mddev);
	}
	kfree(bios);
	kfree(rdevs);
}

/*
 * TESTING: finished records are not released (as if the flush that would
 * release them never came: a volatile cache at the cut).  They stay live
 * on disk until the array stops (a stop then waits out its quiesce).
 */
static bool stash_test_hold;
module_param(stash_test_hold, bool, 0644);
MODULE_PARM_DESC(stash_test_hold,
		 "TESTING ONLY: finished stash records are not released (a flush that never came)");

/* finished stripes whose data may sit in a volatile cache: flush the
 * members, then release them */
static void rk_stash_flush_fn(struct work_struct *work)
{
	struct raidkm_stash *st = container_of(work, struct raidkm_stash,
					       flush_work);
	struct rk_stash_sst *sst, *n;
	unsigned long flags;
	LIST_HEAD(list);
	bool more;
	u64 gen = 0;

	for (;;) {
		/*
		 * At most one flush round per RK_STASH_FLUSH_US: what finishes
		 * meanwhile rides the next one.  A flush on every member per
		 * finished batch took device time from the writes themselves
		 * (2 M rounds in a 5 min run on volatile-cache SSDs).  The ring
		 * absorbs the wait; a writer short of ring room cuts it short.
		 */
		s64 left = RK_STASH_FLUSH_US -
			   ktime_us_delta(ktime_get(), st->last_flush);

		/* a stashed write waiting for a round (rk_stash_uf_wait) wakes
		 * this: its stripe may not be on no_space yet */
		if (left > 0)
			wait_event_timeout(st->flush_wait,
					   !list_empty(&st->no_space) ||
					   READ_ONCE(st->uf_want) >
					   READ_ONCE(st->uf_done),
					   usecs_to_jiffies(left));
		spin_lock_irqsave(&st->slock, flags);
		if (!READ_ONCE(stash_test_hold)) {
			list_splice_init(&st->to_flush, &list);
			st->nflush = 0;
		}
		more = !list_empty(&list) || st->uf_want > st->uf_done;
		if (more)
			gen = ++st->uf_gen;
		else
			st->flushing = false;
		spin_unlock_irqrestore(&st->slock, flags);
		if (!more)
			return;
		rk_stash_flush_members(st);
		smp_store_release(&st->uf_done, gen);
		st->last_flush = ktime_get();
		atomic64_inc(&st->flushes);
		if (!list_empty(&st->no_space))
			rk_stash_wake_no_space(st);
		list_for_each_entry_safe(sst, n, &list, flush) {
			list_del(&sst->flush);
			rk_stash_sst_release(st, sst);
		}
	}
}

static void rk_stash_sst_finish(struct raidkm_stash *st,
				struct rk_stash_sst *sst)
{
	unsigned long flags;
	bool queue = false;

	if (READ_ONCE(stash_test_hold)) {
		spin_lock_irqsave(&st->slock, flags);
		list_add_tail(&sst->flush, &st->to_flush);
		st->nflush++;
		spin_unlock_irqrestore(&st->slock, flags);
		return;
	}
	if (!rk_stash_any_wc(st)) {
		rk_stash_sst_release(st, sst);
		return;
	}
	spin_lock_irqsave(&st->slock, flags);
	list_add_tail(&sst->flush, &st->to_flush);
	st->nflush++;
	if (!st->flushing) {
		st->flushing = true;
		queue = true;
	}
	spin_unlock_irqrestore(&st->slock, flags);
	if (queue)
		queue_work(st->wq, &st->flush_work);
}

/*
 * The stripe's writes are all done (called from handle_stripe every pass):
 * nothing locked, nothing still to write, every written bio returned.
 */
void raidkm_stash_stripe_check_done(struct stripe_head *sh)
{
	struct rk_stash_sst *sst = sh->stash_st;
	int i;

	if (!sst || test_bit(STRIPE_STASHING, &sh->state))
		return;
	/* units still in flight; or an intent whose write has not gone out */
	if (atomic_read(&sst->io_pending) || atomic_read(&sst->bpending))
		return;
	if (sst->intent && !sst->b_issued)
		for (i = 0; i < sh->disks; i++) {
			struct r5dev *dev = &sh->dev[i];

			if (dev->towrite || dev->written ||
			    test_bit(R5_Wantwrite, &dev->flags) ||
			    test_bit(R5_LOCKED, &dev->flags))
				return;
		}
	/* every block of the record written; or, a write that never went
	 * out (a failed stripe), nothing left in flight at all */
	if (atomic_read(&sst->wpending)) {
		for (i = 0; i < sh->disks; i++) {
			struct r5dev *dev = &sh->dev[i];

			if (test_bit(R5_LOCKED, &dev->flags) ||
			    test_bit(R5_Wantwrite, &dev->flags) ||
			    dev->written)
				return;
		}
	}
	for (i = 0; i < sh->disks; i++)
		clear_bit(R5_StashRec, &sh->dev[i].flags);
	sh->stash_st = NULL;
	clear_bit(STRIPE_STASHED, &sh->state);
	rk_stash_sst_finish(sh->raid_conf->stash, sst);
}

/* handle_stripe: the write's bios go back only once its full record (after
 * an intent) is on disk too */
bool raidkm_stash_ack_wait(struct stripe_head *sh)
{
	struct rk_stash_sst *sst = sh->stash_st;

	if (!sst)
		return false;
	/* (a late record still being hashed holds the stripe: no pass) */
	if (sst->brec && !smp_load_acquire(&sst->bhashed))
		return true;
	if (atomic_read(&sst->bpending) <= 0)
		return false;
	if (READ_ONCE(stash_ack_early) && !sst->with_data && !sst->fua) {
		/* a flush waits for it (counted until released) */
		if (!READ_ONCE(sst->acked_early)) {
			atomic_inc(&sh->raid_conf->stash->n_acked_early);
			WRITE_ONCE(sst->acked_early, true);
		}
		return false;
	}
	set_bit(STRIPE_STASH_GATED, &sh->state);	/* parks (noref) */
	return true;
}

static void rk_stash_run(struct r5conf *conf, bool force);
static bool rk_stash_oldest(struct raidkm_stash *st, struct rk_stash_sst *sst);

/* no full record issued before @target still in flight */
static bool rk_stash_b_clear(struct raidkm_stash *st, u64 target)
{
	struct rk_stash_sst *sst;
	unsigned long flags;
	bool clear = true;

	spin_lock_irqsave(&st->slock, flags);
	list_for_each_entry(sst, &st->unreleased, order) {
		if (sst->rseq >= target)
			break;
		if (READ_ONCE(sst->acked_early) &&
		    atomic_read(&sst->bpending) > 0) {
			clear = false;
			break;
		}
	}
	spin_unlock_irqrestore(&st->slock, flags);
	return clear;
}

/*
 * raid5_make_request, a REQ_PREFLUSH bio: with early acks, the writes acked
 * before it must have their full records on disk before it completes.
 * 0, or -EAGAIN for a REQ_NOWAIT bio that would have to wait.
 */
int raidkm_stash_flush_barrier(struct r5conf *conf, struct bio *bi)
{
	struct raidkm_stash *st = conf->stash;
	unsigned long flags;
	u64 target;

	/* (whatever stash_ack_early reads now: writes acked early while it
	 * was on count -- sst->acked_early) */
	if (!st)
		return 0;
	/* nothing acked early still unreleased: nothing to wait for, and
	 * no walk of the unreleased list (irqs off, every flush) */
	if (!atomic_read(&st->n_acked_early))
		return 0;
	spin_lock_irqsave(&st->slock, flags);
	target = st->next_rseq;
	spin_unlock_irqrestore(&st->slock, flags);
	if (rk_stash_b_clear(st, target))
		return 0;
	if (bi->bi_opf & REQ_NOWAIT)
		return -EAGAIN;
	/* nothing waits in an open unit.  Not from here: inside the md
	 * device's submit_bio, its bios would only be queued on
	 * current->bio_list, and go out once this returns */
	queue_work(st->wq, &st->run_work);
	wait_event(st->wait, rk_stash_b_clear(st, target));
	return 0;
}

/* ---- io units ----------------------------------------------------------- */

static void rk_stash_io_done(struct rk_stash_io *io)
{
	struct raidkm_stash *st = io->st;
	struct rk_stash_io *f, *fn;
	unsigned long flags;
	LIST_HEAD(freeme);
	int i;

	/* io->done only at the end: once it is set and the last stripe
	 * releases its record, another CPU frees the unit */
	spin_lock_irqsave(&st->slock, flags);
	if ((io->rdev || io->ext) && !io->failed &&
	    io->floor > st->mfloor[io->member]) {
		u64 safe;

		st->mfloor[io->member] = io->floor;
		safe = rk_stash_floor_safe_locked(st);
		if (safe > st->floor_disk) {
			st->floor_disk = safe;
			rk_stash_reclaim_locked(st, &freeme);
		}
	}
	spin_unlock_irqrestore(&st->slock, flags);

	for (i = 0; i < io->nsh; i++) {
		struct rk_stash_sst *sst = io->sst[i];

		if (sst->noref) {
			/* no stripe reference: the count drops with the kick
			 * (the stripe may finish @sst once it is 0) */
			bool last = raidkm_stash_kick_dec(sst->sh,
					io->sphase[i] ? &sst->bpending :
							&sst->io_pending,
					!io->sphase[i]);

			if (last && io->sphase[i] && wq_has_sleeper(&st->wait))
				wake_up(&st->wait);	/* a flush barrier */
			continue;
		}
		if (io->sphase[i]) {
			/* a full record after an intent: the ack may go */
			if (atomic_dec_and_test(&sst->bpending)) {
				set_bit(STRIPE_HANDLE, &sst->sh->state);
				raid5_release_stripe(sst->sh);
				if (wq_has_sleeper(&st->wait))
					wake_up(&st->wait);	/* a flush barrier */
			}
			continue;
		}
		if (atomic_dec_and_test(&sst->io_pending)) {
			struct stripe_head *sh = sst->sh;

			if (!sh) {	/* a row record: its writer waits */
				complete(sst->done);
				continue;
			}
			clear_bit(STRIPE_STASHING, &sh->state);
			set_bit(STRIPE_STASHED, &sh->state);
			set_bit(STRIPE_HANDLE, &sh->state);
			raid5_release_stripe(sh);
		}
	}
	/* row records that waited for this unit go out now (group commit):
	 * the barrier in the dec pairs with raidkm_stash_row_record's */
	if (atomic_dec_return(&st->ring[io->member].busy) < rk_stash_gcd() &&
	    READ_ONCE(st->ring[io->member].rec_waiting) &&
	    !READ_ONCE(st->stopping)) {
		/* raid5d's empty pass sends it (handle_active_stripes) */
		if (READ_ONCE(stash_issue_md))
			md_wakeup_thread(st->conf->mddev->thread);
		else
			queue_work(st->wq, &st->rec_work);
	}
	spin_lock_irqsave(&st->slock, flags);
	io->done = true;
	if (rk_stash_io_try_release_locked(io))
		list_add_tail(&io->ring, &freeme);
	spin_unlock_irqrestore(&st->slock, flags);
	/* io is not ours any more unless it is on freeme */
	if (!list_empty(&freeme)) {
		list_for_each_entry_safe(f, fn, &freeme, ring) {
			list_del(&f->ring);
			rk_stash_io_free(f);
		}
		rk_stash_wake_no_space(st);
	}
}

static void rk_stash_endio(struct bio *bio)
{
	struct rk_stash_io *io = bio->bi_private;
	struct raidkm_stash *st = io->st;
	struct md_rdev *rdev = io->rdev;
	unsigned long flags;

	if (io->ext) {
		if (bio->bi_status) {
			io->failed = true;
			WRITE_ONCE(st->ext_failed[io->member - st->ext0], true);
			pr_err_ratelimited("md/raid:%s: stash device %d failed\n",
					   mdname(st->conf->mddev),
					   io->member - st->ext0);
		}
		bio_uninit(bio);
	} else {
		if (bio->bi_status) {
			io->failed = true;
			md_error(st->conf->mddev, rdev);
		}
		bio_uninit(bio);
		rdev_dec_pending(rdev, st->conf->mddev);
	}
	rk_stash_io_done(io);
	/* the last use of st: under the lock raidkm_stash_free takes after
	 * it sees no write in flight */
	spin_lock_irqsave(&st->wait.lock, flags);
	if (atomic_dec_and_test(&st->inflight))
		wake_up_locked(&st->wait);
	spin_unlock_irqrestore(&st->wait.lock, flags);
}

/* the oldest record not yet released, or the next rseq: the floor a header
 * written now may carry */
static u64 rk_stash_floor_now(struct raidkm_stash *st)
{
	struct rk_stash_sst *sst;
	unsigned long flags;
	u64 f;

	spin_lock_irqsave(&st->slock, flags);
	sst = list_first_entry_or_null(&st->unreleased, struct rk_stash_sst,
				       order);
	f = sst ? sst->rseq : st->next_rseq;
	spin_unlock_irqrestore(&st->slock, flags);
	return f;
}

/* under st->lock: the unit takes no more records; its room is final */
static void rk_stash_close(struct raidkm_stash *st, struct rk_stash_io *io,
			   struct list_head *issue)
{
	struct rk_stash_ring *r = &st->ring[io->member];

	if (r->cur == io) {
		r->cur = NULL;
		atomic_dec(&st->nopen);
		r->rec_waiting = false;
	}
	atomic_inc(&r->busy);
	io->submitted = true;
	io->nblk = 1 + io->ndata;
	/* the last unit opened on this ring: give back what it did not use */
	if (r->head == io->pos + io->resv)
		r->head = io->pos + io->nblk;
	list_add_tail(&io->sub, issue);
}

/* a closed unit to its member: header, bio, FUA.  No st->lock. */
static void rk_stash_issue(struct raidkm_stash *st, struct rk_stash_io *io)
{
	struct rk_stash_hdr *h = page_address(io->hdr);
	struct md_rdev *rdev;
	struct bio *bio = &io->bio;
	int i;

	io->floor = rk_stash_floor_now(st);
	h->magic = cpu_to_le32(RK_STASH_MAGIC);
	h->id = cpu_to_le32(st->id);
	h->floor = cpu_to_le64(io->floor);
	h->max_rseq = cpu_to_le64(io->max_rseq);
	h->member = cpu_to_le32(io->member);
	h->nrec = cpu_to_le16(io->nrec);
	h->ndata = cpu_to_le16(io->ndata);
	h->bytes = cpu_to_le32(io->bytes);
	h->hcrc = 0;
	h->hcrc = cpu_to_le32(rk_stash_blk_crc(h));
	atomic64_inc(&st->ios);

	if (rk_stash_is_ext(st, io->member)) {
		struct block_device *bdev = rk_stash_ext_bdev(st, io->member);

		if (!bdev) {
			rk_stash_io_done(io);	/* this copy is missing */
			return;
		}
		io->ext = true;
		atomic_inc(&st->inflight);
		bio_init(bio, bdev, io->bvec, RK_STASH_IO_BLKS,
			 REQ_OP_WRITE | REQ_FUA | REQ_SYNC);
		/* the device is all ring, from its start */
		bio->bi_iter.bi_sector = (sector_t)(io->pos % RK_STASH_NBLK) *
					 (RK_STASH_BLK >> 9);
		goto add;
	}
	rcu_read_lock();
	rdev = rk_stash_rdev(st, io->member);
	if (rdev)
		atomic_inc(&rdev->nr_pending);
	rcu_read_unlock();
	if (!rdev) {
		/* the member is gone: its copy is simply missing */
		rk_stash_io_done(io);
		return;
	}
	io->rdev = rdev;
	atomic_inc(&st->inflight);
	bio_init(bio, rdev->bdev, io->bvec, RK_STASH_IO_BLKS,
		 REQ_OP_WRITE | REQ_FUA | REQ_SYNC);
	bio->bi_iter.bi_sector = rdev->data_offset +
				 rk_stash_pos_sector(st, io->pos);
add:
	bio->bi_private = io;
	bio->bi_end_io = rk_stash_endio;
	__bio_add_page(bio, io->hdr, RK_STASH_BLK, 0);
	for (i = 0; i < io->ndata; i++)
		__bio_add_page(bio, io->dpage[i], RK_STASH_BLK, io->doff[i]);
	submit_bio_noacct(bio);
}

static void rk_stash_issue_list(struct raidkm_stash *st, struct list_head *l)
{
	struct rk_stash_io *io, *n;

	struct blk_plug *plug = NULL;

	/*
	 * Other writes wait for these: not held in the caller's plug until
	 * its owner (say raid5d, whose loop may not end soon) finishes it.
	 * But the caller's plug goes out first, not just aside: its writes
	 * are already counted by the members' write throttling (wbt), and a
	 * ring bio that sleeps there waits for them.  Sleeping flushes only
	 * current->plug -- with the plug set aside, nothing would ever send
	 * them (found by stash-fs: raid5d in wbt_wait, every writer behind
	 * it).  __blk_flush_plug is not exported: end the plug, start it
	 * again after (as rk_batch_flush does).
	 */
	if (!list_empty(l) && !in_interrupt()) {
		plug = current->plug;
		if (plug)
			blk_finish_plug(plug);
	}
	list_for_each_entry_safe(io, n, l, sub) {
		list_del_init(&io->sub);
		rk_stash_issue(st, io);
	}
	if (plug)
		blk_start_plug(plug);
}

static u64 rk_stash_ring_tail(struct raidkm_stash *st, struct rk_stash_ring *r)
{
	struct rk_stash_io *io;
	unsigned long flags;
	u64 t;

	spin_lock_irqsave(&st->slock, flags);
	io = list_first_entry_or_null(&r->ios, struct rk_stash_io, ring);
	t = io ? io->pos : r->head;
	spin_unlock_irqrestore(&st->slock, flags);
	return t;
}

/*
 * Is there room for a unit of @blks blocks, once the open one is closed?
 * A unit for records keeps RK_STASH_FLOOR_RESERVE blocks back: a ring full
 * of units that wait for the floor must still take the header that moves it
 * (rk_stash_lazy_fn, @blks 1), and the record that pins the floor -- the
 * oldest unreleased, whose full record may carry data -- its unit
 * (rk_stash_room_oldest: only RK_STASH_HDR_RESERVE kept back).
 */
#define RK_STASH_HDR_RESERVE	2
#define RK_STASH_FLOOR_RESERVE	(RK_STASH_HDR_RESERVE + RK_STASH_IO_BLKS)
static bool rk_stash_room_keep(struct raidkm_stash *st,
			       struct rk_stash_ring *r, int blks, int keep)
{
	u64 head = r->head, tail, p, skip;

	if (r->cur && head == r->cur->pos + r->cur->resv)
		head = r->cur->pos + 1 + r->cur->ndata;
	tail = rk_stash_ring_tail(st, r);
	p = head % RK_STASH_NBLK;
	skip = p + blks > RK_STASH_NBLK ? RK_STASH_NBLK - p : 0;
	return RK_STASH_NBLK - (head - tail) >= skip + blks + keep;
}

static bool rk_stash_room(struct raidkm_stash *st, struct rk_stash_ring *r,
			  int blks)
{
	return rk_stash_room_keep(st, r, blks,
				  blks > 1 ? RK_STASH_FLOOR_RESERVE : 0);
}

/* the oldest unreleased record: it may open a unit in the floor reserve */
static bool rk_stash_room_oldest(struct raidkm_stash *st,
				 struct rk_stash_ring *r, int blks)
{
	return rk_stash_room_keep(st, r, blks,
				  blks > 1 ? RK_STASH_HDR_RESERVE : 0);
}

/* under st->lock: a unit from the pool opens at the ring head */
static struct rk_stash_io *rk_stash_open(struct raidkm_stash *st, int member,
					 int blks)
{
	struct rk_stash_ring *r = &st->ring[member];
	struct rk_stash_io *io;
	struct page *hdr;
	unsigned long flags;
	u64 p;

	spin_lock_irqsave(&st->slock, flags);
	io = list_first_entry_or_null(&st->pool, struct rk_stash_io, ring);
	if (io) {
		list_del(&io->ring);
		st->npool--;
	}
	spin_unlock_irqrestore(&st->slock, flags);
	if (!io)
		return NULL;
	hdr = io->hdr;
	memset(io, 0, offsetof(struct rk_stash_io, bio));
	io->hdr = hdr;
	clear_page(page_address(hdr));
	io->st = st;
	io->member = member;
	io->only_full = true;
	io->t_open = ktime_get();
	io->bytes = sizeof(struct rk_stash_hdr);
	atomic_set(&io->unreleased, 0);
	INIT_LIST_HEAD(&io->sub);
	p = r->head % RK_STASH_NBLK;
	if (p + blks > RK_STASH_NBLK)
		r->head += RK_STASH_NBLK - p;
	io->pos = r->head;
	io->resv = blks;
	r->head += blks;
	spin_lock_irqsave(&st->slock, flags);
	list_add_tail(&io->ring, &r->ios);
	spin_unlock_irqrestore(&st->slock, flags);
	r->cur = io;
	atomic_inc(&st->nopen);
	return io;
}

static bool rk_stash_fits(struct rk_stash_io *io, unsigned int bytes,
			  int ndata)
{
	/* (a unit opened smaller -- a late full record's, 1 block -- takes
	 * no more data than it reserved) */
	return io->bytes + bytes <= RK_STASH_BLK && io->nsh < RK_STASH_IO_REC &&
	       io->ndata + ndata <= RK_STASH_IO_DATA &&
	       1 + io->ndata + ndata <= io->resv;
}

/*
 * Close and send every open unit.  Not @force (after an md worker batch):
 * with group commit, a ring with stash_gc_depth units in flight keeps its
 * unit open; the completion that brings it under sends it (rk_stash_rec_fn).
 * The flag before the second look at busy, the dec before the look at the
 * flag (rk_stash_io_done): one of the two sees the other.
 */
static void rk_stash_run(struct r5conf *conf, bool force)
{
	struct raidkm_stash *st = conf->stash;
	int i, gc = READ_ONCE(stash_gc_depth);
	LIST_HEAD(issue);

	bool any = false, held = false;
	ktime_t now;

	if (!st || !atomic_read(&st->nopen))
		return;
	/*
	 * Called after every batch of every worker: under group commit the
	 * open units mostly wait for the unit in flight, and the global lock
	 * would be taken for nothing (it was the most contended caller).
	 * Look first, lockless; the flag before the second look at busy, as
	 * below.  A stale look only defers to the next call or completion.
	 * Only the pointer is looked at here: the unit itself may be closed,
	 * completed and freed under us (its fields only under st->lock).
	 */
	for (i = rk_stash_ring0(st); i < rk_stash_nring(st) && !any; i++) {
		struct rk_stash_ring *r = &st->ring[i];

		if (!READ_ONCE(r->cur))
			continue;
		if (!force && gc > 0 && atomic_read(&r->busy) >= gc) {
			WRITE_ONCE(r->rec_waiting, true);
			smp_mb();
			if (atomic_read(&r->busy) >= gc)
				continue;
		}
		any = true;
	}
	if (!any)
		return;
	now = ktime_get();
	spin_lock(&st->lock);
	for (i = rk_stash_ring0(st); i < rk_stash_nring(st); i++) {
		struct rk_stash_ring *r = &st->ring[i];

		if (!r->cur)
			continue;
		if (!force && rk_stash_hold_full(r->cur, now)) {
			held = true;
			continue;
		}
		if (!force && gc > 0 && atomic_read(&r->busy) >= gc) {
			r->rec_waiting = true;
			smp_mb();
			if (atomic_read(&r->busy) >= gc)
				continue;
		}
		rk_stash_close(st, r->cur, &issue);
	}
	spin_unlock(&st->lock);
	if (held && !READ_ONCE(st->stopping))
		queue_delayed_work(st->wq, &st->full_dw,
			max_t(unsigned long, 1,
			      usecs_to_jiffies(READ_ONCE(stash_full_lazy_us))));
	rk_stash_issue_list(st, &issue);
}

void raidkm_stash_run(struct r5conf *conf)
{
	/* called after every batch of every md worker: nothing open, no lock */
	rk_stash_run(conf, false);
}

/*
 * The live-row map only grows a row's value: two writers storing out of
 * order must not leave the smaller.  The store must not fail: a stripe whose
 * record is on disk but not in the map would take its next writes without
 * the stash, and recovery would solve it from the older record.  An xarray
 * node is a small slab object, so __GFP_NOFAIL only waits.
 */
static void rk_stash_live_note1(struct xarray *xa, unsigned long idx,
				u64 rseq)
{
	void *old = xa_load(xa, idx), *cur;

	for (;;) {
		if (old && xa_to_value(old) >= rseq)
			return;
		cur = xa_cmpxchg(xa, idx, old, xa_mk_value(rseq),
				 GFP_NOIO | __GFP_NOFAIL);
		if (cur == old || WARN_ON_ONCE(xa_is_err(cur)))
			return;
		old = cur;
	}
}

/*
 * Two maps of what may still hold a live record on disk: per 4 KiB stripe
 * (member sector >> 3), which decides whether a stripe-cache write must go
 * through the stash -- the rule is per stripe, and a whole row (4 MiB of
 * array at a 512 KiB chunk) sent every write of a busy metadata row through
 * the stash -- and per member row, for the direct full-row writes.
 */
static void rk_stash_live_note(struct raidkm_stash *st, sector_t sector,
			       u64 row, u64 rseq)
{
	rk_stash_live_note1(&st->live_sh, sector >> 3, rseq);
	rk_stash_live_note1(&st->live, row, rseq);
}

bool raidkm_stash_stripe_live(struct r5conf *conf, sector_t sector)
{
	struct raidkm_stash *st = conf->stash;
	void *v;

	if (!st)
		return false;
	v = xa_load(&st->live_sh, sector >> 3);
	return v && xa_to_value(v) >= READ_ONCE(st->floor_disk);
}

/* any 4 KiB stripe of @sh may still hold a live record (the whole unit,
 * not only the cycle's range: a write's range is decided later) */
bool raidkm_stash_sh_live(struct r5conf *conf, struct stripe_head *sh)
{
	sector_t p;

	for (p = 0; p < RAID5_STRIPE_SECTORS(conf); p += 8)
		if (raidkm_stash_stripe_live(conf, sh->sector + p))
			return true;
	return false;
}

/*
 * May the stripe unit go above 4 KiB (raid5_store_stripe_size)?  NULL = yes.
 * A unit above 4 KiB is recorded as the 4 KiB stripes it covers: every
 * record of a write goes to a ring in one unit, so one write's records must
 * fit a ring block.  Write records (intents, late and row records) and
 * stash devices keep 4 KiB stripes.  Recovery has run (pending): it reads at
 * 4 KiB, through the stripe cache -- the one reason that passes by itself
 * (*transient: the first write runs it).
 */
const char *raidkm_stash_big_blocker(struct r5conf *conf, unsigned long size,
				     bool *transient)
{
	struct raidkm_stash *st = conf->stash;
	size_t rec = sizeof(struct rk_stash_rec) +
		     conf->raid_disks * sizeof(struct rk_stash_ent);

	if (st->rec || READ_ONCE(stash_test_rec))
		return "write records (stash+rec)";
	if (st->next)
		return "stash devices";
	if (READ_ONCE(st->pending)) {
		*transient = true;
		return "the stash before its start recovery";
	}
	/* per-piece old hashes (r5dev.stash_old): a 64 KiB-page kernel takes
	 * units up to PAGE_SIZE */
	BUILD_BUG_ON(RK_STRIPE_SIZE_MAX / RK_STASH_BLK > RK_SH_PIECES_MAX);
	if (size / RK_STASH_BLK > RK_SH_PIECES_MAX)
		return "the stash above 16 KiB";
	if (sizeof(struct rk_stash_hdr) + (size / RK_STASH_BLK) * rec >
	    RK_STASH_BLK)
		return "the stash at this many members (one write's records must fit a 4 KiB ring block)";
	return NULL;
}

/* TEST/A-B: hash the old blocks of every RMW, recorded or not (the old cost) */
static bool stash_old_always;
module_param(stash_old_always, bool, 0644);
MODULE_PARM_DESC(stash_old_always,
		 "TESTING: hash the old blocks of every RMW, also of writes that go with no record (default N)");

static bool rk_bios_meta(struct r5conf *conf, struct r5dev *dev,
			 struct bio *bi)
{
	for (; bi && bi->bi_iter.bi_sector <
		     dev->sector + RAID5_STRIPE_SECTORS(conf);
	     bi = r5_next_bio(conf, bi, dev->sector))
		if (bi->bi_opf & REQ_META)
			return true;
	return false;
}

/*
 * Does an RMW of this stripe need the old hashes (raidkm_stash_note_old)?
 * Only its record carries them, and with stash-meta most small writes go
 * with no record (raidkm_stash_write_stripe: not metadata, a row the map
 * does not mark, no live record): hashing their old blocks was most of
 * the stash-meta small-write cost.  True whenever a record may follow.
 * The answer can turn after it is taken -- the row is marked, a metadata
 * bio joins the pass -- and the record then goes without old hashes:
 * recovery reads such entries as it reads an RCW's ("old because not new",
 * a column to spare for the check), less often solved, never wrong.
 *
 * !bios: at read completion, which may run in an interrupt and so cannot
 * take stripe_lock (handle_stripe takes it with interrupts on) to walk the
 * bios: a metadata write is not seen there, and raidkm_stash_note_old
 * (bios, in the md worker) hashes its blocks itself.
 */
bool raidkm_stash_wants_old(struct r5conf *conf, struct stripe_head *sh,
			    bool bios)
{
	struct raidkm_stash *st = conf->stash;
	unsigned long flags;
	bool meta = false;
	int i;

	if (!st || READ_ONCE(stash_old_always) || rk_stash_rec(st) ||
	    sh->stash_st || !rk_stash_meta_only(st) ||
	    rk_smap_test(st, div_u64(sh->sector, conf->chunk_sectors)) ||
	    raidkm_stash_sh_live(conf, sh))
		return true;
	if (!bios)
		return false;
	spin_lock_irqsave(&sh->stripe_lock, flags);
	for (i = 0; i < sh->disks && !meta; i++)
		meta = rk_bios_meta(conf, &sh->dev[i], sh->dev[i].towrite) ||
		       rk_bios_meta(conf, &sh->dev[i], sh->dev[i].written);
	spin_unlock_irqrestore(&sh->stripe_lock, flags);
	return meta;
}

/* ---- the write side ----------------------------------------------------- */

bool raidkm_stash_row_live(struct r5conf *conf, u64 row)
{
	struct raidkm_stash *st = conf->stash;
	void *v;

	if (!st)
		return false;
	v = xa_load(&st->live, row);
	return v && xa_to_value(v) >= READ_ONCE(st->floor_disk);
}

/* ops_run_io: a stashed stripe writes its parity first (FUA), its data
 * only once every parity write is done */
bool raidkm_stash_hold_data(struct stripe_head *sh)
{
	int j, m = raidkm_sh_m(sh);
	bool hold = false;

	if (!sh->stash_st || test_bit(STRIPE_STASHING, &sh->state) ||
	    !READ_ONCE(stash_parity_first))
		return false;
	if (READ_ONCE(stash_pf_data_only) && !sh->stash_st->with_data)
		return false;
	if (sh->stash_st->par_now && READ_ONCE(stash_rmw1)) {
		/* the parity FUA all the same: the next record of the stripe
		 * builds on it */
		for (j = 0; j < m; j++)
			if (test_bit(R5_Wantwrite,
				     &sh->dev[raidkm_parity_slot(sh, j)].flags))
				set_bit(R5_WantFUA,
					&sh->dev[raidkm_parity_slot(sh, j)].flags);
		return false;
	}
	for (j = 0; j < m; j++) {
		struct r5dev *dev = &sh->dev[raidkm_parity_slot(sh, j)];

		if (test_bit(R5_Wantwrite, &dev->flags)) {
			set_bit(R5_WantFUA, &dev->flags);
			hold = true;
		} else if (test_bit(R5_LOCKED, &dev->flags)) {
			hold = true;
		}
	}
	return hold;
}

struct rk_stash_member {
	int	member;
	bool	data;		/* carries the new data of its column */
	bool	copy;		/* a copy of the record goes to its ring */
	struct page *page;
	unsigned int off;
};

/*
 * Two-phase records: the read pass of a write (reads flagged, nothing to
 * write yet) sends the stripe's intent -- no entries, the stripe only --
 * to the same copies a data-less record takes.  Nothing waits for it here:
 * the reads go at once, the member writes wait for it in the write pass.
 * No room or memory: no intent, the write pass records as before.
 *
 * rk_stash_intent_due() decides, in the read pass before its reads are
 * submitted (it looks at R5_Wantread); rk_stash_intent_send() builds and
 * sends it, at once or after the batch's bios (stash_intent_late).
 */
static bool rk_stash_intent_due(struct r5conf *conf, struct stripe_head *sh)
{
	struct raidkm_stash *st = conf->stash;
	int disks = sh->disks, i;
	bool towrite = false, reads = false;

	if (!READ_ONCE(stash_two_phase) || !rk_stash_rec(st) || sh->stash_st ||
	    test_bit(STRIPE_SYNCING, &sh->state))
		return false;
	for (i = 0; i < disks; i++) {
		struct r5dev *dev = &sh->dev[i];

		if (test_bit(R5_Wantwrite, &dev->flags))
			return false;
		if (test_bit(R5_Wantread, &dev->flags))
			reads = true;
		if (!is_parity_disk(sh, i) && dev->towrite)
			towrite = true;
	}
	if (!towrite || !reads)
		return false;
	/*
	 * Only a record that will carry no data goes in two phases.  The
	 * intent reserves no ring room for its full record: one with data
	 * blocks could find the ring full of newer records that wait for the
	 * floor -- which waits for it (found on the VM: full stash, ring
	 * space deadlock).  A data-less full record is one header block.
	 * TODO: reserve the full record's room at the intent instead.
	 */
	return rk_stash_meta_only(st) && !rk_stash_writes_meta(conf, sh) &&
	       !rk_smap_test(st, div_u64(sh->sector, conf->chunk_sectors));
}

/*
 * The intents of a batch of stripes under one st->lock (and their rseqs):
 * with eight md workers each taking the global lock once per stripe, the
 * lock was the top cost at high depth.  Each stripe is all-or-nothing on
 * its rings, in order; one that does not fit gets no intent (its write
 * pass records as before).
 */
#define RK_STASH_IT	(RAIDKM_MAX_M + 2)	/* >= m + 1, >= RK_STASH_MAXEXT */
static void rk_stash_intent_batch(struct r5conf *conf,
				  struct stripe_head **v, int n)
{
	struct raidkm_stash *st = conf->stash;
	struct rk_stash_sst *sst[MAX_STRIPE_BATCH];
	int tgt[MAX_STRIPE_BATCH][RK_STASH_IT], nt[MAX_STRIPE_BATCH];
	struct rk_stash_rec rec = { 0 };
	int i, j, b, total = 0, cnt = 0;
	unsigned long flags;
	LIST_HEAD(issue);

	BUILD_BUG_ON(RK_STASH_MAXEXT > RK_STASH_IT);
	if (WARN_ON_ONCE(n > MAX_STRIPE_BATCH))
		n = MAX_STRIPE_BATCH;
	for (b = 0; b < n; b++) {
		struct stripe_head *sh = v[b];
		int disks = sh->disks, m = raidkm_sh_m(sh);
		int cap = max(disks, RK_STASH_MAXEXT);
		bool dcopy = false;

		sst[b] = NULL;
		nt[b] = 0;
		if (sh->stash_st)
			continue;
		/* copies: every stash device; or the parities and one data
		 * column the write touches (m + 1: any m may be missing) */
		if (st->next) {
			for (i = 0; i < st->next; i++)
				if (!READ_ONCE(st->ext_failed[i]))
					tgt[b][nt[b]++] = st->ext0 + i;
		} else {
			for (j = 0; j < m; j++)
				tgt[b][nt[b]++] = raidkm_parity_slot(sh, j);
			for (i = 0; i < disks && !READ_ONCE(stash_test_rec_pm);
			     i++)
				if (!is_parity_disk(sh, i) &&
				    sh->dev[i].towrite && !dcopy) {
					tgt[b][nt[b]++] = i;
					dcopy = true;
				}
		}
		if (!nt[b])
			continue;
		sst[b] = kzalloc(struct_size(sst[b], io, 2 * cap), GFP_NOIO);
		if (sst[b])
			total += nt[b];
	}
	if (!total)
		return;
	/* units for the worst case before the lock (may sleep); short of
	 * them, the room check below skips what does not fit */
	rk_stash_refill(st, total);
	spin_lock(&st->lock);
	for (b = 0; b < n; b++) {
		struct stripe_head *sh = v[b];
		struct rk_stash_sst *ss = sst[b];
		int opens = 0;

		if (!ss)
			continue;
		for (i = 0; i < nt[b]; i++) {
			struct rk_stash_ring *r = &st->ring[tgt[b][i]];

			if (r->cur && rk_stash_fits(r->cur, sizeof(rec), 0))
				continue;
			opens++;
			if (!rk_stash_room(st, r, RK_STASH_IO_BLKS)) {
				opens = INT_MAX;
				break;
			}
		}
		if (opens == INT_MAX || READ_ONCE(st->npool) < opens) {
			kfree(ss);
			sst[b] = NULL;
			continue;
		}
		ss->sh = sh;
		ss->intent = true;
		INIT_LIST_HEAD(&ss->flush);
		atomic_set(&ss->io_pending, 1);	/* held until all are added */
		spin_lock_irqsave(&st->slock, flags);
		ss->rseq = st->next_rseq++;
		list_add_tail(&ss->order, &st->unreleased);
		spin_unlock_irqrestore(&st->slock, flags);
		memset(&rec, 0, sizeof(rec));
		rec.sector = cpu_to_le64(sh->sector);
		rec.pd_idx = cpu_to_le16(sh->pd_idx);
		rec.k = sh->disks - raidkm_sh_m(sh);
		rec.rseq = cpu_to_le64(ss->rseq);
		rec.rflags = cpu_to_le32(RK_STASH_R_INTENT);
		sh->stash_st = ss;
		ss->noref = READ_ONCE(stash_noref);
		if (!ss->noref)
			atomic_inc(&sh->count);
		for (i = 0; i < nt[b]; i++) {
			struct rk_stash_ring *r = &st->ring[tgt[b][i]];
			struct rk_stash_io *io = r->cur;

			if (io && !rk_stash_fits(io, sizeof(rec), 0)) {
				rk_stash_close(st, io, &issue);
				io = NULL;
			}
			if (!io)
				io = rk_stash_open(st, tgt[b][i],
						   RK_STASH_IO_BLKS);
			if (WARN_ON_ONCE(!io))
				continue;
			memcpy((u8 *)page_address(io->hdr) + io->bytes, &rec,
			       sizeof(rec));
			io->bytes += sizeof(rec);
			io->nrec++;
			if (ss->rseq > io->max_rseq)
				io->max_rseq = ss->rseq;
			io->sphase[io->nsh] = 0;
			io->only_full = false;
			io->sst[io->nsh++] = ss;
			atomic_inc(&io->unreleased);
			ss->io[ss->nio++] = io;
			atomic_inc(&ss->io_pending);
			if (io->nsh == RK_STASH_IO_REC)
				rk_stash_close(st, io, &issue);
		}
		cnt++;
	}
	spin_unlock(&st->lock);
	atomic64_add(cnt, &st->intents);
	rk_stash_issue_list(st, &issue);
	for (b = 0; b < n; b++) {
		struct rk_stash_sst *ss = sst[b];

		if (ss && atomic_dec_and_test(&ss->io_pending) && !ss->noref) {
			/* nothing could be written (or all already done) */
			set_bit(STRIPE_HANDLE, &v[b]->state);
			raid5_release_stripe(v[b]);
		}
	}
}

static void rk_stash_intent_send(struct r5conf *conf, struct stripe_head *sh)
{
	rk_stash_intent_batch(conf, &sh, 1);
}

/*
 * ops_run_io's log hook.  0: the stripe waits (its stash is being written,
 * or there is no ring room yet); -EAGAIN: go on with the writes.
 */
static int rk_stash_write_stripe(struct r5conf *conf, struct stripe_head *sh)
{
	struct raidkm_stash *st = conf->stash;
	int disks = sh->disks, m = raidkm_sh_m(sh), k = disks - m;
	struct rk_stash_member *mem = NULL;
	struct rk_stash_rec *rec;
	struct rk_stash_sst *sst, *sst0 = sh->stash_st;
	struct rk_stash_tgt {
		int	ring;
		int	nd;	/* data blocks this copy carries */
		int	mi;	/* mem[] index; -1: a stash device */
		int	blks;	/* a unit to open: its size; 0 the usual */
	} *tg = NULL;
	unsigned int rbytes, rb;
	int i, j, w = 0, nmem = 0, ne = 0, tries, ndcopy = 0, ntg = 0, nd = 0;
	int p, p0, np;
	u8 *recs = NULL;
	bool full, rec_on, with_data = true, phase = false, late = false;
	bool nodata1 = false;
	/* read once: 0 (the stripe's members) is writable at any time */
	unsigned int every = READ_ONCE(stash_rec_rotate);
	u64 row;
	unsigned long flags;
	LIST_HEAD(issue);

	if (test_bit(STRIPE_STASHING, &sh->state) ||
	    test_bit(STRIPE_STASH_WAIT, &sh->state))
		return 0;
	if (sst0) {
		if (!sst0->intent || sst0->b_issued)
			return -EAGAIN;	/* on disk: the writes may go */
		/* an intent: the member writes wait for it, then its full
		 * record goes out with them (phase 2) */
		if (atomic_read(&sst0->io_pending) &&
		    !READ_ONCE(stash_test_intent_nowait)) {
			set_bit(STRIPE_STASH_GATED, &sh->state);
			return 0;	/* its completion handles the stripe */
		}
		phase = true;
	}
	bool odd = test_bit(STRIPE_SYNCING, &sh->state), disc = false;
	int uw = 0, wall = 0;

	if (sh->batch_head || READ_ONCE(st->pending))
		return -EAGAIN;
	for (i = 0; i < disks; i++) {
		struct r5dev *dev = &sh->dev[i];

		if (is_parity_disk(sh, i) || !test_bit(R5_Wantwrite, &dev->flags))
			continue;
		if (dev->written)
			uw++;
		if (test_bit(R5_Discard, &dev->flags))
			disc = true;
		else
			wall++;
		if (!dev->written || test_bit(R5_Discard, &dev->flags))
			odd = true;	/* not a normal write */
		else
			w++;
	}
	/*
	 * Write records: no user write goes out unrecorded.  One in the same
	 * pass as a sync or a rebuild write is recorded with every column the
	 * pass writes (each new block is what it is).  Discards: none with
	 * write records (raid5_set_limits).
	 */
	if (odd && uw && !disc && rk_stash_rec(st)) {
		odd = false;
		w = wall;
	}
	if (odd) {
		/*
		 * A sync, a rebuild write or a discard in the same pass: no
		 * record for it.  Alone it writes what the stripe already
		 * holds; but a user write with it, to a stripe whose last
		 * record is still live, would go out unrecorded and recovery
		 * would put the older record back over it.  Wait for the floor
		 * to pass that record (the lazy worker writes it).
		 */
		if (!phase && uw && raidkm_stash_sh_live(conf, sh))
			goto wait;
		return -EAGAIN;
	}
	if (!w) {
		/* the read pass of a write: its intent goes out with the reads
		 * (late: after them, raidkm_stash_batch_tail) */
		if (!phase && rk_stash_intent_due(conf, sh)) {
			if (READ_ONCE(stash_intent_late))
				set_bit(STRIPE_STASH_INTENT_DUE, &sh->state);
			else
				rk_stash_intent_send(conf, sh);
		}
		return -EAGAIN;
	}
	for (j = 0; j < m; j++)
		if (!test_bit(R5_Wantwrite,
			      &sh->dev[raidkm_parity_slot(sh, j)].flags) &&
		    test_bit(R5_Insync,
			     &sh->dev[raidkm_parity_slot(sh, j)].flags))
			return -EAGAIN;	/* not a stripe update */
	row = div_u64(sh->sector, conf->chunk_sectors);
	/*
	 * A unit above 4 KiB is recorded as the 4 KiB stripes it covers: one
	 * record per piece the cycle writes, each as a 4 KiB stripe write of
	 * the same columns would make, all with this write's rseq (recovery
	 * always runs at 4 KiB, before a start takes the unit kept).  A piece the
	 * cycle rewrites unchanged gets a record too (old == new): harmless.
	 *
	 * "Full" (no record) means every data column overwritten whole by
	 * this cycle's bios, at any unit.  A bio in every column is not
	 * enough: on 512-byte sectors a write from byte 512 reaches every
	 * column of a 4 KiB stripe but leaves column 0's first sector old
	 * data at rest; above 4 KiB, four 4 KiB writes to four columns fill
	 * the unit's columns but each 4 KiB stripe only in part.  Not
	 * R5_OVERWRITE: it stays set on a cached page after the write that
	 * set it (rk_dev_invalidate), and above 4 KiB no skip_copy clears it.
	 */
	raidkm_sh_pieces(conf, sh, &p0, &np);
	full = w == k && !test_bit(STRIPE_SUBIO, &sh->state);
	for (i = 0; i < disks && full; i++)
		if (!is_parity_disk(sh, i) &&
		    !rk_stash_dev_whole(conf, &sh->dev[i]))
			full = false;
	rec_on = rk_stash_rec(st);
	if (WARN_ON_ONCE(np > 1 && (rec_on || phase)))
		goto wait;	/* write records keep 4 KiB stripes */
	if (rec_on) {
		void *v = xa_load(&st->live_rrow, row);

		/* a direct row write in the row not yet durable: wait for the
		 * floor (the lazy worker writes it) */
		if (v && xa_to_value(v) >= READ_ONCE(st->floor_disk)) {
			atomic64_inc(&st->rrow_waits);
			goto wait;
		}
	}
	{
		/* stash-meta: metadata writes, and partial writes into a
		 * row the map marks (metadata at rest beside them) */
		bool mo = rk_stash_meta_only(st);
		bool other = mo && !rk_stash_writes_meta(conf, sh);
		bool byrow = !full && other && rk_smap_test(st, row);

		/*
		 * Write records: every write has a record, so a stripe's
		 * newest record is its last write without the live-row rule;
		 * the data goes in the stash only where the mode covers it.
		 */
		if (rec_on)
			with_data = !full && !(other && !byrow);
		else if ((full || (other && !byrow)) &&
			 !raidkm_stash_sh_live(conf, sh))
			return -EAGAIN;
		if (byrow && (rec_on || !raidkm_stash_sh_live(conf, sh)))
			atomic64_inc(&st->map_stashed);
	}

	/* over an unrecorded write that a volatile cache may lose: durable
	 * first (recovery takes what this record does not name as it is) */
	if (!phase && rk_stash_uf_wait(st, sh->sector, row))
		goto wait;

	/* a data-less full record after an intent: its hashes and units
	 * after the batch's bios (raidkm_stash_batch_tail) */
	late = phase && !with_data && READ_ONCE(stash_full_late);
	/* a 1-block write: the record alone (stash_rmw1_nodata); checked
	 * again once its entries are built (old hashes) */
	nodata1 = w == 1 && with_data && !phase && !rec_on &&
		  READ_ONCE(stash_rmw1_nodata) &&
		  (st->atomic4k || READ_ONCE(stash_rmw1) > 1) &&
		  !rk_stash_any_wc(st) && rk_stash_m_copies_ok(conf, st);
	rbytes = sizeof(*rec) + (w + m) * sizeof(struct rk_stash_ent);
	rb = np * rbytes;		/* every piece's record */
	rec = kzalloc(rbytes, GFP_NOIO);
	if (np > 1)
		recs = kmalloc(rb, GFP_NOIO);
	sst = phase ? sst0 :
		      kzalloc(struct_size(sst, io, max(w + m, RK_STASH_MAXEXT)),
			      GFP_NOIO);
	/* (a late record needs neither: its units come later) */
	if (!late) {
		mem = kmalloc_array(w + m, sizeof(*mem), GFP_NOIO);
		tg = kmalloc_array(max(w + m, RK_STASH_MAXEXT), sizeof(*tg),
				   GFP_NOIO);
	}
	if (!rec || !sst || (!late && (!mem || !tg)) || (np > 1 && !recs)) {
		kfree(rec);
		kfree(recs);
		if (!phase)
			kfree(sst);
		kfree(mem);
		kfree(tg);
		goto wait;
	}
	rec->sector = cpu_to_le64(sh->sector + ((sector_t)p0 << 3));
	rec->pd_idx = cpu_to_le16(sh->pd_idx);
	rec->nent = w + m;
	rec->k = k;
	for (i = 0; i < disks; i++) {
		struct r5dev *dev = &sh->dev[i];
		struct rk_stash_ent *e;
		bool parity = is_parity_disk(sh, i);

		if (!parity && !test_bit(R5_Wantwrite, &dev->flags))
			continue;
		e = &rec->e[ne++];
		e->gidx = parity ? k + ((i - sh->pd_idx + disks) % disks) :
				   raidkm_data_index(sh, i);
		e->member = i;
		if (test_bit(R5_StashOld, &dev->flags)) {
			e->flags |= RK_STASH_E_OLD;
			e->old_h = cpu_to_le64(dev->stash_old[p0]);
		}
		if (late) {
			/* counted now (wpending), before its write goes */
			set_bit(R5_StashRec, &dev->flags);
			nmem++;
			continue;
		}
		e->new_h = cpu_to_le64(rk_stash_piece_hash(dev->page,
							    dev->offset, p0));
		mem[nmem].member = i;
		mem[nmem].data = !parity && with_data;
		/* a data-less record needs m + 1 copies (any m members may be
		 * missing at the start): the parities and one data column.
		 * Every written member stays in mem: its in-place write is
		 * counted (wpending) before the record may be released */
		mem[nmem].copy = with_data || parity ||
				 (!READ_ONCE(stash_test_rec_pm) && !ndcopy++);
		mem[nmem].page = dev->page;
		mem[nmem].off = dev->offset;
		nmem++;
	}

	/* the record alone: only if every entry has its old hash, and every
	 * member is in sync (stash_rmw1_nodata) */
	for (i = 0; i < disks && nodata1; i++)
		if (!test_bit(R5_Insync, &sh->dev[i].flags))
			nodata1 = false;
	for (j = 0; j < ne && nodata1; j++)
		if (!(rec->e[j].flags & RK_STASH_E_OLD))
			nodata1 = false;
	if (nodata1) {
		for (i = 0; i < nmem; i++)
			mem[i].data = false;
		atomic64_inc(&st->nodata1);
	}

	/* m copies, not m + 1 (stash_copies_m) */
	if (with_data && !phase && !rec_on && rk_stash_m_copies_ok(conf, st)) {
		int have = 0;
		bool cut = false;

		for (i = 0; i < nmem; i++)
			have += mem[i].data;
		for (i = 0; i < nmem; i++) {
			if (mem[i].data)
				continue;
			if (have >= m) {
				mem[i].copy = false;
				cut = true;
			} else {
				have++;
			}
		}
		if (cut)
			atomic64_inc(&st->copies_m);
	}

	sst->sh = sh;
	if (!phase)
		INIT_LIST_HEAD(&sst->flush);
	sst->with_data = with_data;
	sst->par_now = with_data && w == 1 && !phase && m == 2 && !rec_on &&
		       !conf->il && !conf->mddev->degraded &&
		       (st->atomic4k || READ_ONCE(stash_rmw1) > 1);
	for (i = 0; i < disks && sst->par_now; i++)
		if (!test_bit(R5_Insync, &sh->dev[i].flags))
			sst->par_now = false;
	for (j = 0; j < ne && sst->par_now; j++)
		if (!(rec->e[j].flags & RK_STASH_E_OLD))
			sst->par_now = false;
	if (late) {
		/*
		 * Late full record: what the write path must see is set now,
		 * before the member writes are submitted -- the write counts,
		 * the full record "issued" and held (the ack, a flush barrier,
		 * check_done and the dirtying gate wait for bpending).  The new
		 * hashes and the units come after the batch's bios
		 * (rk_stash_b_late); the record is the same.
		 */
		atomic_set(&sst->wpending, nmem);
		atomic_set(&sst->bpending, 1);	/* held until placed */
		sst->b_issued = true;
		for (i = 0; i < disks; i++)
			if (test_bit(R5_WantFUA, &sh->dev[i].flags))
				sst->fua = true;
		rec->rseq = cpu_to_le64(sst->rseq);
		if (!sst->noref)
			atomic_inc(&sh->count);
		sst->brec = rec;
		sst->brbytes = rbytes;
		set_bit(STRIPE_STASH_B_DUE, &sh->state);
		atomic64_inc(&st->rec_only);
		return -EAGAIN;			/* the writes go now */
	}
	/*
	 * Where the copies go: the members' rings (the written data members
	 * with their data, the record to the parities and as above), or,
	 * with stash devices, one full copy -- the record and every data
	 * block -- to each working device.
	 */
	/* the other pieces' records: the same columns, each its own 4 KiB
	 * stripe and hashes (rec is the first piece's); rseq comes later */
	for (p = 0; np > 1 && p < np; p++) {
		struct rk_stash_rec *r = (void *)(recs + p * rbytes);

		memcpy(r, rec, rbytes);
		if (!p)
			continue;
		r->sector = cpu_to_le64(sh->sector + ((sector_t)(p0 + p) << 3));
		for (j = 0; j < r->nent; j++) {
			struct r5dev *dev = &sh->dev[mem[j].member];

			if (r->e[j].flags & RK_STASH_E_OLD)
				r->e[j].old_h =
					cpu_to_le64(dev->stash_old[p0 + p]);
			r->e[j].new_h = cpu_to_le64(
				rk_stash_piece_hash(mem[j].page, mem[j].off,
						    p0 + p));
		}
	}
	for (i = 0; i < nmem; i++)
		nd += mem[i].data;
	if (st->next) {
		for (i = 0; i < st->next; i++) {
			if (READ_ONCE(st->ext_failed[i]))
				continue;
			tg[ntg].ring = st->ext0 + i;
			tg[ntg].nd = nd;
			tg[ntg].mi = -1;
			tg[ntg].blks = 0;
			ntg++;
		}
	} else if (!nd && with_data && !phase && !rec_on &&
		   every && rk_stash_m_copies_ok(conf, st)) {
		/* m rings in turn (stash_rec_rotate) */
		unsigned int base =
			((unsigned int)atomic_inc_return(&st->rec_turn) / every) %
			disks;

		for (i = 0; i < m && i < disks; i++) {
			tg[ntg].ring = (base + i) % disks;
			tg[ntg].nd = 0;
			tg[ntg].mi = -1;
			tg[ntg].blks = 0;
			ntg++;
		}
	} else {
		for (i = 0; i < nmem; i++) {
			if (!mem[i].copy)
				continue;
			tg[ntg].ring = mem[i].member;
			tg[ntg].nd = mem[i].data;
			tg[ntg].mi = i;
			tg[ntg].blks = 0;
			ntg++;
		}
	}
	/* units for every ring it may have to open, before the lock */
	for (tries = 0; ; tries++) {
		int opens = 0;
		bool oldest;

		if (rk_stash_refill(st, ntg) || tries > 4) {
			kfree(rec);
			kfree(recs);
			if (!phase)
				kfree(sst);
			kfree(mem);
			kfree(tg);
			goto wait;
		}
		spin_lock(&st->lock);
		/*
		 * A full record after its intent: the intent pins the floor,
		 * and a ring full of newer records that wait for the floor
		 * never has room.  The oldest unreleased may open a unit of
		 * its own in the floor reserve (as rk_stash_b_place_locked).
		 */
		oldest = phase && rk_stash_oldest(st, sst);
		/* all or nothing: room on every ring it goes to */
		for (i = 0; i < ntg; i++) {
			struct rk_stash_ring *r = &st->ring[tg[i].ring];

			tg[i].blks = 0;
			if (r->cur && rk_stash_fits(r->cur, rb, np * tg[i].nd))
				continue;
			opens++;
			if (oldest && !rk_stash_room(st, r, RK_STASH_IO_BLKS) &&
			    rk_stash_room_oldest(st, r, 1 + tg[i].nd)) {
				tg[i].blks = 1 + tg[i].nd;
				continue;
			}
			if (!rk_stash_room(st, r, RK_STASH_IO_BLKS)) {
				spin_unlock(&st->lock);
				kfree(rec);
				kfree(recs);
				if (!phase)
					kfree(sst);
				kfree(mem);
				kfree(tg);
				rk_stash_run(conf, true);
				goto wait;
			}
		}
		if (READ_ONCE(st->npool) >= opens)
			break;
		spin_unlock(&st->lock);
	}
	atomic_set(&sst->wpending, nmem);
	if (phase) {
		/* same rseq as its intent; the writes go now, the ack waits */
		atomic_set(&sst->bpending, 1);	/* held until all are added */
		sst->b_issued = true;
		for (i = 0; i < disks; i++)
			if (test_bit(R5_WantFUA, &sh->dev[i].flags))
				sst->fua = true;
	} else {
		atomic_set(&sst->io_pending, 1);	/* held until all are added */
		spin_lock_irqsave(&st->slock, flags);
		sst->rseq = st->next_rseq++;
		list_add_tail(&sst->order, &st->unreleased);
		spin_unlock_irqrestore(&st->slock, flags);
		sh->stash_st = sst;
		set_bit(STRIPE_STASHING, &sh->state);
	}
	rec->rseq = cpu_to_le64(sst->rseq);
	for (p = 0; np > 1 && p < np; p++)
		((struct rk_stash_rec *)(recs + p * rbytes))->rseq = rec->rseq;
	for (i = 0; i < nmem; i++)
		set_bit(R5_StashRec, &sh->dev[mem[i].member].flags);
	if (!sst->noref)
		atomic_inc(&sh->count);

	for (i = 0; i < ntg; i++) {
		struct rk_stash_ring *r = &st->ring[tg[i].ring];
		struct rk_stash_io *io = r->cur;
		int mi = tg[i].mi;
		u8 *dst;

		if (io && !rk_stash_fits(io, rb, np * tg[i].nd)) {
			rk_stash_close(st, io, &issue);
			io = NULL;
		}
		if (!io)
			io = rk_stash_open(st, tg[i].ring,
					   tg[i].blks ?: RK_STASH_IO_BLKS);
		if (WARN_ON_ONCE(!io)) {
			/* the pool ran dry under us: this copy is missing, the
			 * others carry the record */
			continue;
		}
		/* every piece's record, each followed (in the unit's data
		 * order) by the data blocks it carries */
		for (p = 0; p < np; p++) {
			dst = (u8 *)page_address(io->hdr) + io->bytes;
			memcpy(dst, np > 1 ? recs + p * rbytes : (u8 *)rec,
			       rbytes);
			/* mark which entries' data this unit carries, in
			 * entry order (rec->e[j] and mem[j] were built
			 * together) */
			for (j = 0; j < rec->nent; j++) {
				struct rk_stash_ent *e =
					&((struct rk_stash_rec *)dst)->e[j];
				bool here = mi >= 0 ?
					    (j == mi && mem[j].data) :
					    mem[j].data;
				unsigned int off;

				e->flags &= ~RK_STASH_E_DATA;
				if (!here)
					continue;
				e->flags |= RK_STASH_E_DATA;
				off = mem[j].off + ((p0 + p) << 12);
				io->dpage[io->ndata] =
					rk_page_at(mem[j].page, off);
				io->doff[io->ndata] = offset_in_page(off);
				io->ndata++;
			}
			io->bytes += rbytes;
			io->nrec++;
		}
		if (sst->rseq > io->max_rseq)
			io->max_rseq = sst->rseq;
		io->sphase[io->nsh] = phase;
		if (!phase || with_data || sst->fua)
			io->only_full = false;
		io->sst[io->nsh++] = sst;
		atomic_inc(&io->unreleased);
		sst->io[sst->nio++] = io;
		atomic_inc(phase ? &sst->bpending : &sst->io_pending);
		/* (a unit in the floor reserve carries this record only) */
		if (io->ndata == RK_STASH_IO_DATA || io->nsh == RK_STASH_IO_REC ||
		    tg[i].blks || (phase && READ_ONCE(stash_rec_now)))
			rk_stash_close(st, io, &issue);
	}
	spin_unlock(&st->lock);
	/* in the map before any write of this stripe can complete: a later
	 * write to the row sees it (write records: not needed) */
	if (!rec_on)
		for (p = 0; p < np; p++)
			rk_stash_live_note(st,
					   sh->sector + ((sector_t)(p0 + p) << 3),
					   row, sst->rseq);
	if (!with_data)
		atomic64_inc(&st->rec_only);
	else if (full)
		atomic64_inc(&st->forced);
	if (with_data)
		atomic64_inc(&st->stripes);
	kfree(rec);
	kfree(recs);
	kfree(mem);
	kfree(tg);
	rk_stash_issue_list(st, &issue);
	if (phase) {
		if (atomic_dec_and_test(&sst->bpending)) {
			if (!sst->noref)
				raid5_release_stripe(sh); /* already on disk */
			/* a flush barrier that saw the hold: rk_stash_io_done
			 * found it still held and did not wake */
			if (wq_has_sleeper(&st->wait))
				wake_up(&st->wait);
		}
		return -EAGAIN;			/* the writes go now */
	}
	if (atomic_dec_and_test(&sst->io_pending)) {
		/* every unit already on disk (or none could be written) */
		clear_bit(STRIPE_STASHING, &sh->state);
		set_bit(STRIPE_STASHED, &sh->state);
		set_bit(STRIPE_HANDLE, &sh->state);
		raid5_release_stripe(sh);
	}
	return 0;

wait:
	atomic64_inc(&st->no_space_waits);
	spin_lock_irqsave(&st->slock, flags);
	set_bit(STRIPE_STASH_WAIT, &sh->state);
	atomic_inc(&sh->count);
	list_add_tail(&sh->log_list, &st->no_space);
	wake_up(&st->flush_wait);
	spin_unlock_irqrestore(&st->slock, flags);
	/* nothing in flight may wake it: try again soon */
	if (!READ_ONCE(st->stopping))
		mod_delayed_work(st->wq, &st->lazy, 1);
	return 0;
}

int raidkm_stash_write_stripe(struct r5conf *conf, struct stripe_head *sh)
{
	int i, ret = rk_stash_write_stripe(conf, sh);

	/* its writes go out with no record */
	if (ret == -EAGAIN && !sh->stash_st && conf->stash->uf_row)
		for (i = sh->disks; i--; )
			if (sh->dev[i].written &&
			    test_bit(R5_Wantwrite, &sh->dev[i].flags)) {
				set_bit(STRIPE_STASH_UNREC, &sh->state);
				break;
			}
	return ret;
}

/*
 * A late full record's units: the same copies write_stripe gives a
 * data-less record -- every working stash device, or the parities and the
 * first data column in the record.  All or nothing; false: no room (or no
 * memory) yet.
 *
 * Progress: its intent pins the floor, and the ring may be full of newer
 * records that wait for the floor.  The full record is data-less: one
 * header block.  The record that pins the floor (the oldest unreleased)
 * may open a one-block unit in the floor reserve (rk_stash_room, blks 1);
 * once it is on disk its stripe finishes and the floor moves on.
 */
/* the copies a late full record goes to (as write_stripe's data-less) */
static int rk_stash_b_targets(struct raidkm_stash *st, struct rk_stash_sst *sst,
			      int *tgt)
{
	struct rk_stash_rec *rec = sst->brec;
	bool dcopy = READ_ONCE(stash_test_rec_pm);
	int i, j, nt = 0;

	if (st->next) {
		for (i = 0; i < st->next; i++)
			if (!READ_ONCE(st->ext_failed[i]))
				tgt[nt++] = st->ext0 + i;
	} else {
		for (j = 0; j < rec->nent; j++) {
			if (rec->e[j].gidx < rec->k) {
				if (dcopy)
					continue;
				dcopy = true;
			}
			tgt[nt++] = rec->e[j].member;
		}
	}
	return nt;
}

/* the record that pins the floor (slock nests inside st->lock) */
static bool rk_stash_oldest(struct raidkm_stash *st, struct rk_stash_sst *sst)
{
	unsigned long flags;
	bool oldest;

	spin_lock_irqsave(&st->slock, flags);
	oldest = list_first_entry_or_null(&st->unreleased, struct rk_stash_sst,
					  order) == sst;
	spin_unlock_irqrestore(&st->slock, flags);
	return oldest;
}

/*
 * Under st->lock: a late full record's units.  All or nothing; 1 placed,
 * 0 no room yet, -1 short of pool units (refill and try again).
 *
 * Progress: its intent pins the floor, and the ring may be full of newer
 * records that wait for the floor.  The full record is data-less: one
 * header block.  The record that pins the floor (the oldest unreleased)
 * may open a one-block unit in the floor reserve (rk_stash_room, blks 1);
 * once it is on disk its stripe finishes and the floor moves on.
 */
static int rk_stash_b_place_locked(struct raidkm_stash *st,
				   struct rk_stash_sst *sst,
				   struct list_head *issue)
{
	struct rk_stash_rec *rec = sst->brec;
	unsigned int rbytes = sst->brbytes;
	int tgt[RK_STASH_IT];
	u8 blks[RK_STASH_IT];
	int i, nt, opens = 0;
	bool oldest = rk_stash_oldest(st, sst);

	nt = rk_stash_b_targets(st, sst, tgt);
	for (i = 0; i < nt; i++) {
		struct rk_stash_ring *r = &st->ring[tgt[i]];

		blks[i] = 0;
		if (r->cur && rk_stash_fits(r->cur, rbytes, 0))
			continue;
		opens++;
		if (rk_stash_room(st, r, RK_STASH_IO_BLKS))
			blks[i] = RK_STASH_IO_BLKS;
		else if (oldest && rk_stash_room(st, r, 1))
			blks[i] = 1;	/* in the floor reserve */
		else
			return 0;
	}
	if (READ_ONCE(st->npool) < opens)
		return -1;
	for (i = 0; i < nt; i++) {
		struct rk_stash_ring *r = &st->ring[tgt[i]];
		struct rk_stash_io *io = r->cur;

		if (io && !rk_stash_fits(io, rbytes, 0)) {
			rk_stash_close(st, io, issue);
			io = NULL;
		}
		if (!io)
			io = rk_stash_open(st, tgt[i],
					   blks[i] ?: RK_STASH_IO_BLKS);
		if (WARN_ON_ONCE(!io))
			continue;	/* the others carry the record */
		memcpy((u8 *)page_address(io->hdr) + io->bytes, rec, rbytes);
		io->bytes += rbytes;
		io->nrec++;
		if (sst->rseq > io->max_rseq)
			io->max_rseq = sst->rseq;
		io->sphase[io->nsh] = 1;
		if (sst->fua)
			io->only_full = false;
		io->sst[io->nsh++] = sst;
		atomic_inc(&io->unreleased);
		sst->io[sst->nio++] = io;
		atomic_inc(&sst->bpending);
		if (io->ndata == RK_STASH_IO_DATA || io->nsh == RK_STASH_IO_REC ||
		    blks[i] == 1 || READ_ONCE(stash_rec_now))
			rk_stash_close(st, io, issue);
	}
	return 1;
}

/* one late full record, alone (the retry worker) */
static bool rk_stash_b_place(struct r5conf *conf, struct rk_stash_sst *sst,
			     struct list_head *issue)
{
	struct raidkm_stash *st = conf->stash;
	int tgt[RK_STASH_IT], tries, r;

	for (tries = 0; tries <= 4; tries++) {
		if (rk_stash_refill(st, rk_stash_b_targets(st, sst, tgt)))
			return false;
		spin_lock(&st->lock);
		r = rk_stash_b_place_locked(st, sst, issue);
		spin_unlock(&st->lock);
		if (r >= 0)
			return r;
	}
	return false;
}

/* the new hashes (the stripe held, no pass on it: its pages as written) */
static void rk_stash_b_hash(struct stripe_head *sh, struct rk_stash_sst *sst)
{
	struct rk_stash_rec *rec = sst->brec;
	int j;

	for (j = 0; j < rec->nent; j++) {
		struct r5dev *dev = &sh->dev[rec->e[j].member];

		rec->e[j].new_h = cpu_to_le64(rk_stash_page_hash(dev->page,
								 dev->offset));
	}
	smp_store_release(&sst->bhashed, true);
}

/*
 * A late full record placed (its units issued by the caller): drop its
 * hold.  Not placed: st->b_retry, holding the stripe, until the lazy worker
 * or a freed unit places it.  The member writes are out by then -- as when
 * a crash comes before a full record lands: the intent alone, listed at
 * degraded == m (never wrong data); the ack, a flush, FUA and check_done
 * still wait for it (bpending).
 */
/*
 * A late full record is placed: drop its hold on bpending.  The stripe may
 * be idle and parked by now (no reference is held for the placement):
 * noref, the hold drops like one of its units (raidkm_stash_kick_dec); a
 * referencing record releases its reference at zero.
 */
static void rk_stash_b_hold_drop(struct raidkm_stash *st,
				 struct stripe_head *sh,
				 struct rk_stash_sst *sst)
{
	bool last;

	if (sst->noref) {
		last = raidkm_stash_kick_dec(sh, &sst->bpending, false);
	} else {
		last = atomic_dec_and_test(&sst->bpending);
		if (last) {
			set_bit(STRIPE_HANDLE, &sh->state);
			raid5_release_stripe(sh);	/* the record's */
		}
	}
	if (last && wq_has_sleeper(&st->wait))
		wake_up(&st->wait);			/* a flush barrier */
}

static void rk_stash_b_finish(struct r5conf *conf, struct stripe_head *sh,
			      struct rk_stash_sst *sst, bool placed)
{
	struct raidkm_stash *st = conf->stash;
	unsigned long flags;

	if (!placed) {
		/* (the hold keeps the record; its hold drop kicks the
		 * stripe, parked or not) */
		atomic64_inc(&st->b_retries);
		spin_lock_irqsave(&st->slock, flags);
		list_add_tail(&sst->bretry, &st->b_retry);
		spin_unlock_irqrestore(&st->slock, flags);
		rk_stash_run(conf, true);
		if (!READ_ONCE(st->stopping))
			mod_delayed_work(st->wq, &st->lazy, 1);
		return;
	}
	kfree(sst->brec);
	sst->brec = NULL;
	atomic64_inc(&st->late_b);
	rk_stash_b_hold_drop(st, sh, sst);
}

/* after the batch's bios, in the md worker (stash_b_offload off) */
static void rk_stash_b_late(struct r5conf *conf, struct stripe_head *sh)
{
	struct rk_stash_sst *sst = sh->stash_st;
	LIST_HEAD(issue);
	bool placed;

	if (WARN_ON_ONCE(!sst || !sst->brec))
		return;
	placed = rk_stash_b_place(conf, sst, &issue);
	rk_stash_issue_list(conf->stash, &issue);
	rk_stash_b_finish(conf, sh, sst, placed);
}

static void rk_stash_bretry_fn(struct work_struct *work)
{
	struct raidkm_stash *st = container_of(work, struct raidkm_stash,
					       bretry_work);
	struct r5conf *conf = st->conf;
	struct rk_stash_sst *sst;
	unsigned long flags;
	LIST_HEAD(list);

	spin_lock_irqsave(&st->slock, flags);
	list_splice_init(&st->b_retry, &list);
	spin_unlock_irqrestore(&st->slock, flags);
	while (!list_empty(&list)) {
		struct stripe_head *sh;
		LIST_HEAD(issue);

		sst = list_first_entry(&list, struct rk_stash_sst, bretry);
		sh = sst->sh;
		if (!rk_stash_b_place(conf, sst, &issue)) {
			/* still no room: back in order, try again soon */
			spin_lock_irqsave(&st->slock, flags);
			list_splice(&list, &st->b_retry);
			spin_unlock_irqrestore(&st->slock, flags);
			rk_stash_run(conf, true);
			if (!READ_ONCE(st->stopping))
				mod_delayed_work(st->wq, &st->lazy, 1);
			return;
		}
		list_del_init(&sst->bretry);
		rk_stash_issue_list(st, &issue);
		rk_stash_b_finish(conf, sh, sst, true);
	}
	rk_stash_run(conf, false);	/* as in rk_stash_b_work_fn */
}

/*
 * stash_b_offload: a batch's late full records, off the md workers --
 * hashed, then placed under one st->lock (the md workers' intents take
 * the same lock).
 */
static void rk_stash_b_work_fn(struct work_struct *work)
{
	struct rk_stash_sst *sst = container_of(work, struct rk_stash_sst,
						bwork);

	while (sst) {
		struct rk_stash_sst *v[MAX_STRIPE_BATCH];
		int placed[MAX_STRIPE_BATCH];
		struct raidkm_stash *st = sst->sh->raid_conf->stash;
		struct r5conf *conf = sst->sh->raid_conf;
		int tgt[RK_STASH_IT], i, n = 0, total = 0, tries;
		LIST_HEAD(issue);

		/* (hashed already: rk_stash_b_finish below may let a
		 * record finish, so every bnext is read first) */
		for (; sst && n < MAX_STRIPE_BATCH; sst = sst->bnext) {
			v[n] = sst;
			placed[n] = -1;
			total += rk_stash_b_targets(st, sst, tgt);
			n++;
		}
		/* (sst: the next group's first, read before any finishes) */
		for (tries = 0; tries <= 4; tries++) {
			bool again = false;

			if (rk_stash_refill(st, total))
				break;
			spin_lock(&st->lock);
			for (i = 0; i < n; i++)
				if (placed[i] < 0) {
					placed[i] = rk_stash_b_place_locked(st,
							v[i], &issue);
					again |= placed[i] < 0;
				}
			spin_unlock(&st->lock);
			if (!again)
				break;
		}
		rk_stash_issue_list(st, &issue);
		for (i = 0; i < n; i++)
			rk_stash_b_finish(conf, v[i]->sh, v[i], placed[i] > 0);
		/* no md batch may follow (the stripes may be parked): send
		 * the units now, as after a batch */
		rk_stash_run(conf, false);
	}
}

/*
 * handle_active_stripes (and retry_aligned_read), after the batch's
 * handle_stripe passes, the stripes still held: the batch's member bios go
 * out first (flush the plug), then the intents and full records the passes
 * left to here (stash_intent_late, stash_full_late).
 */
void raidkm_stash_batch_tail(struct r5conf *conf, struct stripe_head **batch,
			     int n)
{
	struct raidkm_stash *st = conf->stash;
	struct rk_stash_sst *bhead = NULL, *btail = NULL;
	struct stripe_head *iv[MAX_STRIPE_BATCH];
	struct blk_plug *plug;
	int i, j, ni = 0, nb = 0;
	bool offload;

	for (i = 0; i < n; i++)
		if (test_bit(STRIPE_STASH_INTENT_DUE, &batch[i]->state) ||
		    test_bit(STRIPE_STASH_B_DUE, &batch[i]->state))
			break;
	if (i == n)
		return;
	/* __blk_flush_plug is not exported: finish the plug and start it
	 * again (the caller's, same struct; flushed, it is empty) */
	plug = current->plug;
	if (plug) {
		blk_finish_plug(plug);
		blk_start_plug(plug);
	}
	/* the batch's intents together (one st->lock) */
	for (j = i; j < n; j++) {
		if (test_and_clear_bit(STRIPE_STASH_INTENT_DUE,
				       &batch[j]->state))
			iv[ni++] = batch[j];
		if (test_bit(STRIPE_STASH_B_DUE, &batch[j]->state))
			nb++;
	}
	if (ni)
		rk_stash_intent_batch(conf, iv, ni);
	offload = st->bwq && READ_ONCE(stash_b_offload) &&
		  nb >= READ_ONCE(stash_b_offload_min);
	for (; i < n; i++) {
		struct stripe_head *sh = batch[i];

		if (!test_and_clear_bit(STRIPE_STASH_B_DUE, &sh->state))
			continue;
		/* the new hashes now, while the batch holds the stripe (its
		 * pages as written); then its ack need wait for nothing more */
		rk_stash_b_hash(sh, sh->stash_st);
		if (!offload) {
			rk_stash_b_late(conf, sh);
			continue;
		}
		/* the placement only (no stripe reference: the record's hold
		 * keeps it, rk_stash_b_hold_drop kicks the stripe) */
		sh->stash_st->bnext = NULL;
		if (bhead)
			btail->bnext = sh->stash_st;
		else
			bhead = sh->stash_st;
		btail = sh->stash_st;
	}
	if (bhead) {
		INIT_WORK(&bhead->bwork, rk_stash_b_work_fn);
		queue_work(st->bwq, &bhead->bwork);
	}
}

/*
 * Write records: a direct full-row write's record, before any member write
 * of the row goes out.  Synchronous (the row path's submit worker may
 * sleep): on m + 1 present members, FUA, the units closed and issued at once.
 * Returns the record's handle; raidkm_stash_row_record_done() releases it
 * once every member write of the row is done.
 */
struct rk_stash_sst *raidkm_stash_row_record(struct r5conf *conf,
					     sector_t msect, int k, int m,
					     const int *member, const u64 *hash)
{
	struct raidkm_stash *st = conf->stash;
	int n = k + m, i, c, nc = 0, cm[RAIDKM_MAX_M + 2];
	DECLARE_COMPLETION_ONSTACK(done);
	struct rk_stash_rec *rec;
	struct rk_stash_sst *sst;
	unsigned int rbytes = sizeof(*rec) + n * sizeof(rec->e[0]);
	unsigned long flags;
	u64 row = div_u64(msect, conf->chunk_sectors);
	LIST_HEAD(issue);

	BUILD_BUG_ON(RK_STASH_MAXEXT > RAIDKM_MAX_M + 2);
	/* the copies: one per working stash device; or the parities, then
	 * the data columns from (row % k), present members only, until m + 1 */
	for (i = 0; i < st->next; i++)
		if (!READ_ONCE(st->ext_failed[i]))
			cm[nc++] = st->ext0 + i;
	for (i = 0; !st->next && i < n &&
		    nc < m + !READ_ONCE(stash_test_rec_pm); i++) {
		int g = i < m ? k + i : (int)((row + (i - m)) % k);
		struct md_rdev *rdev;

		rcu_read_lock();
		rdev = rk_stash_rdev(st, member[g]);
		rcu_read_unlock();
		if (rdev)
			cm[nc++] = member[g];
	}
	rec = kzalloc(rbytes, GFP_NOIO | __GFP_NOFAIL);
	sst = kzalloc(struct_size(sst, io, nc), GFP_NOIO | __GFP_NOFAIL);
	rec->sector = cpu_to_le64(msect);
	rec->nent = n;
	rec->k = k;
	rec->rflags = cpu_to_le32(RK_STASH_R_ROW);
	for (i = 0; i < n; i++) {
		rec->e[i].gidx = i;
		rec->e[i].member = member[i];
		rec->e[i].new_h = cpu_to_le64(hash[i]);
	}
	sst->done = &done;
	INIT_LIST_HEAD(&sst->flush);

	for (;;) {
		bool room = true;

		if (rk_stash_refill(st, nc)) {
			usleep_range(100, 200);
			continue;
		}
		spin_lock(&st->lock);
		for (c = 0; c < nc && room; c++) {
			struct rk_stash_ring *r = &st->ring[cm[c]];

			if (!(r->cur && rk_stash_fits(r->cur, rbytes, 0)))
				room = rk_stash_room(st, r, RK_STASH_IO_BLKS);
		}
		if (room && READ_ONCE(st->npool) >= nc)
			break;
		spin_unlock(&st->lock);
		rk_stash_run(conf, true);
		atomic64_inc(&st->no_space_waits);
		usleep_range(100, 200);
	}
	atomic_set(&sst->io_pending, 1);	/* held until all are issued */
	spin_lock_irqsave(&st->slock, flags);
	sst->rseq = st->next_rseq++;
	list_add_tail(&sst->order, &st->unreleased);
	spin_unlock_irqrestore(&st->slock, flags);
	rec->rseq = cpu_to_le64(sst->rseq);
	for (c = 0; c < nc; c++) {
		struct rk_stash_ring *r = &st->ring[cm[c]];
		struct rk_stash_io *io = r->cur;

		if (io && !rk_stash_fits(io, rbytes, 0)) {
			rk_stash_close(st, io, &issue);
			io = NULL;
		}
		if (!io)
			io = rk_stash_open(st, cm[c], RK_STASH_IO_BLKS);
		if (WARN_ON_ONCE(!io))
			continue;
		memcpy((u8 *)page_address(io->hdr) + io->bytes, rec, rbytes);
		io->bytes += rbytes;
		io->nrec++;
		if (sst->rseq > io->max_rseq)
			io->max_rseq = sst->rseq;
		io->only_full = false;
		io->sst[io->nsh++] = sst;
		atomic_inc(&io->unreleased);
		sst->io[sst->nio++] = io;
		atomic_inc(&sst->io_pending);
		/*
		 * Group commit: out now when nothing is in flight on this
		 * ring, else the next completion sends every row record that
		 * gathered meanwhile in one unit (rk_stash_rec_fn).  The
		 * flag before the look at busy, the dec before the look at
		 * the flag (rk_stash_io_done): one of the two sees the other.
		 */
		if (io->nsh == RK_STASH_IO_REC ||
		    !rk_stash_fits(io, rbytes, 0)) {
			rk_stash_close(st, io, &issue);
			continue;
		}
		r->rec_waiting = true;
		smp_mb();
		if (atomic_read(&r->busy) < rk_stash_gcd())
			rk_stash_close(st, io, &issue);
	}
	spin_unlock(&st->lock);
	/* before any member write of the row (see live_rrow): the caller
	 * sends them after this returns.  Not under st->lock: the xarray
	 * store may allocate (GFP_NOIO sleeps) */
	rk_stash_live_note1(&st->live_rrow, row, sst->rseq);
	kfree(rec);
	rk_stash_issue_list(st, &issue);
	if (!atomic_dec_and_test(&sst->io_pending))
		wait_for_completion_io(&done);
	sst->done = NULL;
	atomic64_inc(&st->row_recs);
	return sst;
}

static void rk_stash_full_fn(struct work_struct *work)
{
	struct raidkm_stash *st = container_of(to_delayed_work(work),
					       struct raidkm_stash, full_dw);

	rk_stash_run(st->conf, true);
}

static void rk_stash_run_fn(struct work_struct *work)
{
	struct raidkm_stash *st = container_of(work, struct raidkm_stash,
					       run_work);

	rk_stash_run(st->conf, true);
}

static void rk_stash_rec_fn(struct work_struct *work)
{
	struct raidkm_stash *st = container_of(work, struct raidkm_stash,
					       rec_work);
	LIST_HEAD(issue);
	int i;

	spin_lock(&st->lock);
	for (i = rk_stash_ring0(st); i < rk_stash_nring(st); i++) {
		struct rk_stash_ring *r = &st->ring[i];

		if (r->rec_waiting && r->cur &&
		    atomic_read(&r->busy) < rk_stash_gcd() &&
		    !rk_stash_hold_full(r->cur, ktime_get()))
			rk_stash_close(st, r->cur, &issue);
	}
	spin_unlock(&st->lock);
	rk_stash_issue_list(st, &issue);
}

void raidkm_stash_row_record_done(struct r5conf *conf, struct rk_stash_sst *sst)
{
	if (sst)
		rk_stash_sst_finish(conf->stash, sst);
}

/* idle: put the floor on disk, so finished records stop being live */
static void rk_stash_lazy_fn(struct work_struct *work)
{
	struct raidkm_stash *st = container_of(to_delayed_work(work),
					       struct raidkm_stash, lazy);
	struct r5conf *conf = st->conf;
	unsigned long idx;
	bool push = READ_ONCE(st->floor_push);
	void *v;
	int i;

	if (READ_ONCE(st->pending))
		return;
	/* a unit opened outside handle_active_stripes() goes out here at
	 * the latest */
	rk_stash_run(conf, true);
	rk_stash_wake_no_space(st);
	if ((rk_stash_floor_now(st) > READ_ONCE(st->floor_disk) ||
	     READ_ONCE(st->floor_push)) &&
	    !rk_stash_refill(st, rk_stash_nring(st) - rk_stash_ring0(st))) {
		LIST_HEAD(issue);

		bool left = false;	/* a ring that did not take it */

		push |= xchg(&st->floor_push, false);
		spin_lock(&st->lock);
		for (i = rk_stash_ring0(st); i < rk_stash_nring(st); i++) {
			struct rk_stash_ring *r = &st->ring[i];

			if (rk_stash_is_ext(st, i) ? !rk_stash_ext_bdev(st, i) :
						     !rk_stash_rdev(st, i))
				continue;
			if (r->cur) {
				left = true;	/* its floor may be older */
				continue;
			}
			/* to every member: a floor counts once m have it */
			if (rk_stash_room(st, r, 1) && rk_stash_open(st, i, 1))
				rk_stash_close(st, r->cur, &issue);
			else
				left = true;
		}
		spin_unlock(&st->lock);
		rk_stash_issue_list(st, &issue);
		if (push && left)
			WRITE_ONCE(st->floor_push, true);
	}
	xa_for_each(&st->live, idx, v)
		if (xa_to_value(v) < READ_ONCE(st->floor_disk))
			xa_cmpxchg(&st->live, idx, v, NULL, 0);
	xa_for_each(&st->live_sh, idx, v)
		if (xa_to_value(v) < READ_ONCE(st->floor_disk))
			xa_cmpxchg(&st->live_sh, idx, v, NULL, 0);
	xa_for_each(&st->live_rrow, idx, v)
		if (xa_to_value(v) < READ_ONCE(st->floor_disk))
			xa_cmpxchg(&st->live_rrow, idx, v, NULL, 0);
	if (!READ_ONCE(st->stopping) &&
	    (!list_empty(&st->unreleased) || !xa_empty(&st->live) ||
	     !xa_empty(&st->live_sh) || !xa_empty(&st->live_rrow) ||
	     READ_ONCE(st->floor_push)))
		queue_delayed_work(st->wq, &st->lazy, RK_STASH_LAZY);
}

/*
 * raid5_quiesce: a parked stripe (stash_noref) is out of active_stripes
 * while its record is in flight -- quiesce waits for the park list too.
 * The list only empties under device_lock; a stale look only waits on.
 */
bool raidkm_stash_parked(struct r5conf *conf)
{
	struct raidkm_stash *st = conf->stash;

	return st && !list_empty_careful(&st->park);
}

/* raid5_quiesce, before it waits: no unit left open (group commit) for a
 * parked stripe's record to wait in (atomic context: the work sends them) */
void raidkm_stash_quiesce_kick(struct r5conf *conf)
{
	struct raidkm_stash *st = conf->stash;

	if (st && !READ_ONCE(st->stopping))
		queue_work(st->wq, &st->run_work);
}

void raidkm_stash_quiesce(struct r5conf *conf, int quiesce)
{
	struct raidkm_stash *st = conf->stash;

	if (!st || !quiesce)
		return;
	rk_stash_run(conf, true);
	flush_work(&st->flush_work);
	wait_event_timeout(st->wait, list_empty(&st->unreleased), 30 * HZ);
}

/* ---- recovery ----------------------------------------------------------- */

struct rk_stash_rr {
	u64			rseq;
	sector_t		sector;
	int			pd_idx;
	int			nent;
	bool			intent;	/* an intent alone (so far) */
	struct {
		struct rk_stash_ent	e;
		int			dmember;	/* -1: none */
		u64			dblk;
	} x[];
};

/* a row record found by the scan: the newest of its row */
struct rk_stash_rowr {
	u64			rseq;
	sector_t		msect;
	int			nent;
	int			k;
	bool			dead;	/* a newer stripe record in the row */
	/* per column: 0 not looked at, 1 the chunk on disk is the row
	 * write's (hash == new_h), 2 it is not (or unreadable) */
	u8			cv[RK_STASH_MAXDISKS];
	struct rk_stash_ent	e[];
};

/*
 * Every live record's version of every column, not only the newest
 * record's (per stripe, per generator column: the two newest records that
 * wrote it).  On a volatile cache an earlier write's data can be acked and
 * still lost at the cut, while a later write's FUA parity encodes it; a
 * column the newest record does not name is then NOT "untouched" -- it
 * must hold the version the last live record that wrote it says, or it is
 * unknown.  And a column the newest record wrote without an old hash (RCW)
 * has its old version from the record before.
 */
struct rk_stash_xv {
	u64	rseq;		/* 0: none */
	u64	h;		/* new_h of that record for this column */
	int	dmember;	/* its stash data: ring member, -1 none */
	u64	dblk;
};

static void rk_stash_xv_note(struct rk_stash_xv *v, u64 rseq, u64 h,
			     int dm, u64 db)
{
	struct rk_stash_xv nv = { rseq, h, dm, db };
	int i;

	for (i = 0; i < 2; i++)
		if (v[i].rseq == rseq) {
			if (dm >= 0) {
				v[i].dmember = dm;
				v[i].dblk = db;
			}
			return;
		}
	if (rseq > v[0].rseq) {
		v[1] = v[0];
		v[0] = nv;
	} else if (rseq > v[1].rseq) {
		v[1] = nv;
	}
}

/* 512 KiB a bio: a bio holds at most BIO_MAX_VECS pages (a chunk of
 * 1 MiB or more would not fit one) */
#define RK_STASH_RW_PIECE	(512 * 1024)

static int rk_stash_rw(struct md_rdev *rdev, sector_t sect, void *buf,
		       size_t bytes, blk_opf_t op)
{
	size_t done = 0;
	int ret = 0;

	while (done < bytes && !ret) {
		size_t n = min_t(size_t, bytes - done, RK_STASH_RW_PIECE);
		struct bio *bio;
		size_t off;

		bio = bio_alloc(rdev->bdev, DIV_ROUND_UP(n, PAGE_SIZE) + 1,
				op, GFP_NOIO);
		bio->bi_iter.bi_sector = rdev->data_offset + sect +
					 (done >> 9);
		for (off = 0; off < n; ) {
			void *a = (u8 *)buf + done + off;
			size_t l = min_t(size_t, n - off,
					 PAGE_SIZE - offset_in_page(a));

			__bio_add_page(bio, is_vmalloc_addr(a) ?
				       vmalloc_to_page(a) : virt_to_page(a),
				       l, offset_in_page(a));
			off += l;
		}
		ret = submit_bio_wait(bio);
		bio_put(bio);
		done += n;
	}
	return ret;
}

/* read one member's ring and add its records to @recs */
static int rk_stash_scan_member(struct raidkm_stash *st, struct md_rdev *rdev,
				int member, void *buf, struct xarray *recs,
				struct xarray *rows, struct xarray *exps,
				u64 *floor, u64 *maxr)
{
	int n = st->conf->raid_disks;

	sector_t s;
	u64 b;
	int ret;

	for (s = 0; s < RK_STASH_SECTORS; s += 1024) {
		ret = rk_stash_rw(rdev, st->region + s, (u8 *)buf + (s << 9),
				  1024 << 9, REQ_OP_READ);
		if (ret)
			return ret;
	}
	for (b = 0; b < RK_STASH_NBLK; b++) {
		struct rk_stash_hdr *h = (void *)((u8 *)buf + b * RK_STASH_BLK);
		unsigned int off, bytes, r, nrec, nd;

		if (le32_to_cpu(h->magic) != RK_STASH_MAGIC ||
		    le32_to_cpu(h->id) != st->id ||
		    le32_to_cpu(h->member) != member ||
		    le32_to_cpu(h->hcrc) != rk_stash_blk_crc(h))
			continue;
		bytes = le32_to_cpu(h->bytes);
		nrec = le16_to_cpu(h->nrec);
		nd = le16_to_cpu(h->ndata);
		if (bytes > RK_STASH_BLK || b + 1 + nd > RK_STASH_NBLK)
			continue;
		*floor = max_t(u64, *floor, le64_to_cpu(h->floor));
		*maxr = max_t(u64, *maxr, le64_to_cpu(h->max_rseq));
		off = sizeof(*h);
		nd = 0;
		for (r = 0; r < nrec; r++) {
			struct rk_stash_rec *rec = (void *)((u8 *)h + off);
			struct rk_stash_rr *rr;
			struct rk_stash_xv *xs;
			unsigned int sz;
			bool ri;
			unsigned long key;
			u64 rseq;
			int i;

			if (off + sizeof(*rec) > bytes)
				break;
			sz = sizeof(*rec) + rec->nent * sizeof(rec->e[0]);
			if (off + sz > bytes || rec->nent > RK_STASH_MAXDISKS)
				break;
			off += sz;
			rseq = le64_to_cpu(rec->rseq);
			ri = le32_to_cpu(rec->rflags) == RK_STASH_R_INTENT;
			if (ri && (!rk_stash_rec(st) || rec->nent)) {
				atomic64_inc(&st->rec_ignored);
				continue;
			}
			if (rec->rflags && !ri) {
				/* a row record (no data blocks follow) */
				struct rk_stash_rowr *ro, *nro;
				u64 rk;

				if (le32_to_cpu(rec->rflags) != RK_STASH_R_ROW ||
				    !rk_stash_rec(st) ||
				    rec->nent != st->conf->raid_disks) {
					atomic64_inc(&st->rec_ignored);
					continue;
				}
				rk = div_u64(le64_to_cpu(rec->sector),
					     st->conf->chunk_sectors);
				ro = xa_load(rows, rk);
				if (ro && ro->rseq >= rseq)
					continue;
				nro = kmalloc(struct_size(nro, e, rec->nent),
					      GFP_KERNEL);
				if (!nro)
					return -ENOMEM;
				nro->rseq = rseq;
				nro->msect = le64_to_cpu(rec->sector);
				nro->nent = rec->nent;
				nro->k = rec->k;
				nro->dead = false;
				memset(nro->cv, 0, sizeof(nro->cv));
				memcpy(nro->e, rec->e,
				       rec->nent * sizeof(rec->e[0]));
				if (xa_err(xa_store(rows, rk, nro, GFP_KERNEL))) {
					kfree(nro);
					return -ENOMEM;
				}
				kfree(ro);
				continue;
			}
			key = le64_to_cpu(rec->sector) >> 3;
			xs = xa_load(exps, key);
			if (!xs) {
				xs = kcalloc(2 * n, sizeof(*xs), GFP_KERNEL);
				if (!xs)
					return -ENOMEM;
				for (i = 0; i < 2 * n; i++)
					xs[i].dmember = -1;
				if (xa_err(xa_store(exps, key, xs, GFP_KERNEL))) {
					kfree(xs);
					return -ENOMEM;
				}
			}
			rr = xa_load(recs, key);
			/* an intent and its full record share the rseq: the
			 * full record is the one that counts */
			if (rr && (rr->rseq > rseq ||
				   (rr->rseq == rseq && !rr->intent && ri)))
				goto count_data;
			if (!rr || rr->rseq < rseq ||
			    (rr->rseq == rseq && rr->intent && !ri)) {
				struct rk_stash_rr *nr;

				nr = kmalloc(struct_size(nr, x, rec->nent),
					     GFP_KERNEL);
				if (!nr)
					return -ENOMEM;
				nr->rseq = rseq;
				nr->sector = le64_to_cpu(rec->sector);
				nr->pd_idx = le16_to_cpu(rec->pd_idx);
				nr->nent = rec->nent;
				nr->intent = ri;
				for (i = 0; i < nr->nent; i++) {
					nr->x[i].e = rec->e[i];
					nr->x[i].e.flags &= ~RK_STASH_E_DATA;
					nr->x[i].dmember = -1;
				}
				if (xa_err(xa_store(recs, key, nr, GFP_KERNEL))) {
					kfree(nr);
					return -ENOMEM;
				}
				kfree(rr);
				rr = nr;
			}
count_data:
			for (i = 0; i < rec->nent; i++) {
				bool hd = rec->e[i].flags & RK_STASH_E_DATA;
				int g = rec->e[i].gidx;

				if (g < n)
					rk_stash_xv_note(&xs[2 * g], rseq,
							 le64_to_cpu(rec->e[i].new_h),
							 hd ? member : -1,
							 hd ? b + 1 + nd : 0);
				if (!hd)
					continue;
				if (rr->rseq == rseq && i < rr->nent) {
					rr->x[i].dmember = member;
					rr->x[i].dblk = b + 1 + nd;
				}
				nd++;
			}
		}
	}
	return 0;
}

static int rk_stash_reset(struct raidkm_stash *st, u64 next)
{
	struct r5conf *conf = st->conf;
	struct page *pg = alloc_page(GFP_KERNEL | __GFP_ZERO);
	struct rk_stash_hdr *h;
	int i, ret = 0;

	if (!pg)
		return -ENOMEM;
	h = page_address(pg);
	h->magic = cpu_to_le32(RK_STASH_MAGIC);
	h->id = cpu_to_le32(st->id);
	h->floor = cpu_to_le64(next);
	h->bytes = cpu_to_le32(sizeof(*h));
	for (i = 0; i < conf->raid_disks; i++) {
		struct md_rdev *rdev = rk_stash_rdev(st, i);

		st->ring[i].head = 1;
		st->mfloor[i] = 0;
		if (!rdev)
			continue;
		h->member = cpu_to_le32(i);
		h->hcrc = 0;
		h->hcrc = cpu_to_le32(rk_stash_blk_crc(h));
		if (rk_stash_rw(rdev, st->region, h, RK_STASH_BLK,
				REQ_OP_WRITE | REQ_FUA | REQ_SYNC)) {
			/* its old records are all below @next (the start
			 * gap), and its floor counts as 0: the array runs */
			pr_warn("md/raid:%s: stash: cannot reset the ring of %pg\n",
				mdname(conf->mddev), rdev->bdev);
			md_error(conf->mddev, rdev);
		} else {
			st->mfloor[i] = next;
		}
	}
	__free_page(pg);
	return ret;
}

/*
 * Before the first write: a dirty array's newest records put their
 * stripes right, then every ring starts over above them.  At raid5_run, or
 * (read-only start) before the first write.
 */
/* slot of generator column @g in a stripe whose first parity is at @pd
 * (raidkm_stash_apply's mapping) */
static int rk_stash_gmember(int pd, int g, int k, int m, int n)
{
	return g < k ? (pd + m + g) % n : (pd + g - k) % n;
}

/*
 * Write records, a torn stripe or row: the data columns of the members
 * that are missing (or failed to read) go on the lost list.  @msect,
 * @sectors per member; @map: slot per generator column; @bad: columns that
 * read badly (or NULL).  -ENOSPC: the list is full.
 */
static int rk_stash_list_missing(struct raidkm_stash *st, sector_t msect,
				 unsigned int sectors, int k, const int *map,
				 const bool *bad)
{
	struct r5conf *conf = st->conf;
	unsigned int b;
	int g, r;

	for (g = 0; g < k; g++) {
		struct md_rdev *rdev = rk_stash_rdev(st, map[g]);

		for (b = 0; b < sectors; b += 8) {
			/* there but behind is missing too: it is rebuilt from
			 * what this stripe decodes to */
			if (rdev && !(bad && bad[g]) &&
			    (test_bit(In_sync, &rdev->flags) ||
			     rdev->recovery_offset >= msect + b + 8))
				continue;
			r = raidkm_lost_add(conf, msect + b, map[g],
					    RK_LOST_AT_START);
			if (r < 0)
				return r;
		}
	}
	return 0;
}

/* a row record: is every present column at the version the row write
 * wrote?  Then the row is whole, and so is the decode of a missing one.
 * @bad: columns whose read failed. */
static bool rk_stash_row_whole(struct raidkm_stash *st,
			       const struct rk_stash_rowr *ro, void *buf,
			       bool *bad)
{
	struct r5conf *conf = st->conf;
	size_t len = (size_t)conf->chunk_sectors << 9;
	bool whole = true;
	int g;

	for (g = 0; g < ro->nent; g++) {
		struct md_rdev *rdev = rk_stash_rdev(st, ro->e[g].member);

		bad[g] = false;
		if (!rdev)
			continue;
		if (rk_stash_rw(rdev, ro->msect, buf, len, REQ_OP_READ)) {
			bad[g] = true;
			whole = false;
			continue;
		}
		if (raidkm_stash_hash(buf, len) != le64_to_cpu(ro->e[g].new_h))
			whole = false;
	}
	return whole;
}

/*
 * What recovery may assume of the columns around the newest record @rr
 * (see struct rk_stash_xv): into fx->xmode/xh/xstash for columns @rr does
 * not name, fx->xold for columns it wrote without an old hash.  @ro: a
 * live row record older than @rr in its row (its write completed, maybe
 * not durably): a column whose last live writer is that row write must
 * still hold the row write's chunk.  -ENOMEM, else 0.
 */
static int rk_stash_expect(struct raidkm_stash *st, struct rk_stash_fix *fx,
			   const struct rk_stash_rr *rr,
			   const struct rk_stash_xv *xs,
			   struct rk_stash_rowr *ro, u64 floor, void **xbuf,
			   void *rbuf)
{
	struct r5conf *conf = st->conf;
	int n = conf->raid_disks, k = n - conf->m, i, g;
	bool in[RK_STASH_MAXDISKS] = { false };
	size_t clen = (size_t)conf->chunk_sectors << 9;

	for (i = 0; i < rr->nent; i++)
		if (rr->x[i].e.gidx < n)
			in[rr->x[i].e.gidx] = true;
	for (g = 0; g < k; g++) {
		const struct rk_stash_xv *v = xs ? &xs[2 * g] : NULL;
		const struct rk_stash_xv *prev = NULL;
		struct md_rdev *rdev;

		/* the newest live record before @rr that wrote column g */
		if (v && v[0].rseq && v[0].rseq < rr->rseq)
			prev = &v[0];
		else if (v && v[0].rseq == rr->rseq && v[1].rseq)
			prev = &v[1];
		if (prev && prev->rseq < floor)
			prev = NULL;	/* released: its data is durable */
		if (in[g]) {
			if (prev) {
				fx->xold_on[g] = true;
				fx->xold[g] = prev->h;
			}
			continue;
		}
		if (prev && (!ro || prev->rseq > ro->rseq)) {
			fx->xmode[g] = 1;
			fx->xh[g] = prev->h;
			if (prev->dmember < 0)
				continue;
			rdev = rk_stash_rdev(st, prev->dmember);
			if (!rdev)
				continue;
			if (!xbuf[g])
				xbuf[g] = kmalloc(RK_STASH_BLK, GFP_KERNEL);
			if (!xbuf[g])
				return -ENOMEM;
			if (!rk_stash_rw(rdev, rk_stash_pos_sector(st, prev->dblk),
					 xbuf[g], RK_STASH_BLK, REQ_OP_READ) &&
			    raidkm_stash_hash(xbuf[g], RK_STASH_BLK) == prev->h)
				fx->xstash[g] = xbuf[g];
			continue;
		}
		if (!ro || g >= ro->nent)
			continue;
		/* the row write is this column's last live writer */
		if (!ro->cv[g]) {
			rdev = rk_stash_rdev(st, ro->e[g].member);
			ro->cv[g] = 2;
			if (rdev && rbuf &&
			    !rk_stash_rw(rdev, ro->msect, rbuf, clen, REQ_OP_READ) &&
			    raidkm_stash_hash(rbuf, clen) == le64_to_cpu(ro->e[g].new_h))
				ro->cv[g] = 1;
		}
		if (ro->cv[g] == 2)
			fx->xmode[g] = 2;
	}
	return 0;
}

/*
 * A dirty start's recovery.  @dry (write records, a read-only start with
 * members missing): nothing is written -- every recorded stripe and row
 * goes on the lost list for now, the real recovery runs before the first
 * write and takes off what it puts right.
 */
static int rk_stash_recover(struct r5conf *conf, bool dry)
{
	struct raidkm_stash *st = conf->stash;
	struct mddev *mddev = conf->mddev;
	struct xarray recs, rows, exps;
	struct rk_stash_xv *xs;
	struct rk_stash_rr *rr;
	struct rk_stash_rowr *ro;
	struct rk_stash_fix *fx = NULL;
	unsigned long key;
	u64 floor = 0, maxr = 0;
	void *buf = NULL, **dbuf = NULL, *rbuf = NULL, **xbuf = NULL;
	int i, ret = 0, n = conf->raid_disks, m = conf->m, k = n - m;
	int map[RK_STASH_MAXDISKS];
	bool bad[RK_STASH_MAXDISKS];
	/*
	 * Dirty as assembled, not now: with m members missing md's resync is
	 * a no-op that marks the array clean as soon as a read-only start goes
	 * read-write -- before the first write runs this recovery.
	 */
	bool dirty = st && st->start_dirty;
	bool rec = rk_stash_rec(st), listed = false, unsettled = false;
	bool unlisted = false;
	int deg = mddev->degraded;
	u64 torn_s = 0, torn_r = 0, whole_r = 0;

	if (!st || !READ_ONCE(st->pending))
		return 0;
	mutex_lock(&st->start_mutex);
	if (!st->pending)
		goto out_unlock;
	xa_init(&recs);
	xa_init(&rows);
	xa_init(&exps);
	buf = vmalloc(RK_STASH_SECTORS << 9);
	fx = kvzalloc(sizeof(*fx), GFP_KERNEL);
	dbuf = kcalloc(RK_STASH_MAXDISKS, sizeof(*dbuf), GFP_KERNEL);
	rbuf = rec ? vmalloc((size_t)conf->chunk_sectors << 9) : NULL;
	xbuf = kcalloc(RK_STASH_MAXDISKS, sizeof(*xbuf), GFP_KERNEL);
	if (!buf || !fx || !dbuf || !xbuf || (rec && !rbuf)) {
		ret = -ENOMEM;
		goto out;
	}
	for (i = 0; i < conf->raid_disks; i++) {
		struct md_rdev *rdev = rk_stash_rdev(st, i);

		if (!rdev)
			continue;
		ret = rk_stash_scan_member(st, rdev, i, buf, &recs, &rows,
					   &exps, &floor, &maxr);
		if (ret) {
			pr_warn("md/raid:%s: stash: cannot read the ring of %pg (%d); its records are not used\n",
				mdname(mddev), rdev->bdev, ret);
			ret = 0;
		}
	}
	xa_for_each(&recs, key, rr) {
		int r;

		if (!dry)
			atomic64_inc(&st->rec_found);
		if (!dirty || rr->rseq < floor || stash_test_no_apply) {
			if (!dry)
				atomic64_inc(&st->rec_ignored);
			continue;
		}
		ro = NULL;
		if (rec) {
			/* a row write after this stripe write stands for it;
			 * a stripe write after a live row write should not be
			 * (it waits for the floor to pass the row record:
			 * live_rrow) -- a record from before that rule: the
			 * row write's columns are checked below */
			ro = xa_load(&rows, div_u64(rr->sector,
						    conf->chunk_sectors));
			if (ro && ro->rseq >= floor) {
				if (ro->rseq > rr->rseq) {
					if (!dry)
						atomic64_inc(&st->rec_ignored);
					continue;
				}
				ro->dead = true;
			} else {
				ro = NULL;
			}
			for (i = 0; i < n; i++)
				map[i] = rk_stash_gmember(rr->pd_idx, i, k, m, n);
		}
		if (dry) {
			if (deg && rk_stash_list_missing(st, rr->sector, 8, k,
							 map, NULL))
				ret = -ENOSPC;
			listed = true;
			continue;
		}
		memset(fx, 0, sizeof(*fx));
		fx->sector = rr->sector;
		fx->pd_idx = rr->pd_idx;
		fx->nent = rr->nent;
		fx->intent = rr->intent;
		for (i = 0; i < rr->nent; i++)
			fx->e[i] = rr->x[i].e;
		for (i = 0; i < rr->nent; i++) {
			struct md_rdev *rdev;
			int g = rr->x[i].e.gidx;

			if (rr->x[i].dmember < 0 || g >= RK_STASH_MAXDISKS)
				continue;
			rdev = rk_stash_rdev(st, rr->x[i].dmember);
			if (!rdev)
				continue;
			if (!dbuf[g])
				dbuf[g] = kmalloc(RK_STASH_BLK, GFP_KERNEL);
			if (!dbuf[g])
				continue;
			if (rk_stash_rw(rdev, rk_stash_pos_sector(st,
							rr->x[i].dblk),
					dbuf[g], RK_STASH_BLK, REQ_OP_READ))
				continue;
			if (raidkm_stash_hash(dbuf[g], RK_STASH_BLK) !=
			    le64_to_cpu(rr->x[i].e.new_h))
				continue;	/* torn stash block */
			fx->stash[g] = dbuf[g];
		}
		xs = xa_load(&exps, key);
		if (rk_stash_expect(st, fx, rr, xs, ro, floor, xbuf, rbuf) < 0) {
			ret = -ENOMEM;
			goto out;
		}
		/*
		 * An intent alone: the write's full record never made it, so
		 * it was not acknowledged and may be torn.  With a parity to
		 * spare, apply with no entries is a plain consistency check
		 * (every column at its version, the spare must agree); with
		 * m missing there is nothing to check against: torn.
		 */
		if (rr->intent && deg >= m)
			r = 0;
		else
			r = raidkm_stash_apply(conf, fx);
		if (rr->intent && r <= 0)
			atomic64_inc(&st->rec_intent_torn);
		if (r == 1)
			atomic64_inc(&st->rec_applied_new);
		else if (r == 2)
			atomic64_inc(&st->rec_applied_old);
		else if (r == 3)
			atomic64_inc(&st->rec_applied_mixed);
		else
			atomic64_inc(&st->rec_unsolved);
		if (r > 0 && conf->lost && atomic_long_read(&conf->lost->count))
			for (i = 0; i < conf->raid_disks; i++)
				raidkm_lost_unlist_new(conf, rr->sector, 8, i),
				unlisted = true;
		if (r <= 0 && rec) {
			/* torn: what is missing is lost, the rest stays as
			 * it is, the parity follows it */
			torn_s++;
			if (deg && rk_stash_list_missing(st, rr->sector, 8, k,
							 map, NULL))
				ret = -ENOSPC;
			listed = true;
			r = raidkm_stash_settle(conf, rr->sector, 8, map);
			if (r < 0)
				ret = ret ?: -EIO;
			else if (r)
				unsettled = true;
		}
	}
	xa_for_each(&rows, key, ro) {
		bool whole;
		int r;

		if (!dirty || ro->dead || ro->rseq < floor ||
		    stash_test_no_apply || ro->nent != n)
			continue;
		for (i = 0; i < n; i++)
			map[i] = ro->e[i].member;
		if (dry) {
			if (deg && rk_stash_list_missing(st, ro->msect,
							 conf->chunk_sectors,
							 k, map, NULL))
				ret = -ENOSPC;
			listed = true;
			continue;
		}
		whole = rk_stash_row_whole(st, ro, rbuf, bad);
		if (whole) {
			whole_r++;
			if (conf->lost && atomic_long_read(&conf->lost->count))
				for (i = 0; i < n; i++)
					raidkm_lost_unlist_new(conf, ro->msect,
							       conf->chunk_sectors,
							       map[i]),
					unlisted = true;
			continue;
		}
		torn_r++;
		if (rk_stash_list_missing(st, ro->msect, conf->chunk_sectors,
					  k, map, bad))
			ret = -ENOSPC;
		listed = true;
		r = raidkm_stash_settle(conf, ro->msect, conf->chunk_sectors,
					map);
		if (r < 0)
			ret = ret ?: -EIO;
		else if (r)
			unsettled = true;
	}
	if (ret == -ENOSPC)
		pr_err("md/raid:%s: stash: the lost list is full: cannot list every torn block\n",
		       mdname(mddev));
	if (ret)
		goto out;
	/*
	 * Write records: every stripe that may be torn had a record and is
	 * put right, or listed and consistent again.  Nothing else needs the
	 * lost list's row check -- which could not run anyway with m members
	 * missing.
	 */
	if (rec && dirty && deg && conf->lost) {
		/* a stripe with a present block that cannot be read is not
		 * settled: the row checks stay */
		if (!unsettled)
			raidkm_lost_verified_all(conf);
		/* on disk before the records go: the stripes are settled, so a
		 * listed block would read as what they decode to.  A failed save
		 * fails the start; the records stay for the next one */
		if (listed && !dry) {
			ret = raidkm_lost_save(conf);
			if (ret)
				goto out;
		}
	}
	if (dry) {
		pr_info("md/raid:%s: stash: read-only start: every recorded stripe reads as lost until the first write\n",
			mdname(mddev));
		goto out;
	}
	if (atomic64_read(&st->rec_found) || torn_r || whole_r)
		pr_info("md/raid:%s: stash: %lld record(s), floor %llu: %lld put right at the new version, %lld at the old, %lld left to the lost list, %lld done or stale\n",
			mdname(mddev), atomic64_read(&st->rec_found),
			floor, atomic64_read(&st->rec_applied_new),
			atomic64_read(&st->rec_applied_old),
			atomic64_read(&st->rec_unsolved),
			atomic64_read(&st->rec_ignored));
	atomic64_add(torn_s, &st->rec_torn);
	atomic64_add(whole_r, &st->rec_rows_whole);
	atomic64_add(torn_r, &st->rec_rows_torn);
	if (rec && (torn_s || torn_r || whole_r))
		pr_info("md/raid:%s: stash: write records: %llu torn stripe(s), %llu whole row(s), %llu torn row(s) listed and settled (%d missing)\n",
			mdname(mddev), torn_s, whole_r, torn_r, deg);
	/*
	 * A gap above every record seen: a member missing now (or whose ring
	 * could not be read) may hold newer records -- copies the others
	 * never got -- and come back by a re-add with its ring not reset.
	 * Such a record must stay below every floor from here on, or after
	 * the next crash it would count as the newest of its stripe, whose
	 * later writes may not have gone through the stash.  A ring holds
	 * far fewer than 2^32 records.
	 */
	st->next_rseq = max_t(u64, maxr, floor) + RK_STASH_START_GAP;
	/* what the records vouched for is durable, and what they took off
	 * the list is off it on disk, before they go */
	if (rk_stash_any_wc(st))
		rk_stash_flush_members(st);
	if (unlisted) {
		/* (A member that fails just here keeps them named until the
		 * superblock is written, right after the start: a crash before
		 * that makes them read errors, never old data.) */
		ret = raidkm_lost_save(conf);
		if (ret)	/* the records stay: the next start solves again */
			goto out;
	}
	ret = rk_stash_reset(st, st->next_rseq);
	if (!ret)
		ret = rk_smap_load(st);
	{
		unsigned long flags;

		spin_lock_irqsave(&st->slock, flags);
		st->floor_disk = rk_stash_floor_safe_locked(st);
		spin_unlock_irqrestore(&st->slock, flags);
	}
	WRITE_ONCE(st->pending, false);
	queue_delayed_work(st->wq, &st->lazy, RK_STASH_LAZY);
out:
	xa_for_each(&recs, key, rr)
		kfree(rr);
	xa_destroy(&recs);
	xa_for_each(&exps, key, xs)
		kfree(xs);
	xa_destroy(&exps);
	for (i = 0; xbuf && i < RK_STASH_MAXDISKS; i++)
		kfree(xbuf[i]);
	kfree(xbuf);
	xa_for_each(&rows, key, ro)
		kfree(ro);
	xa_destroy(&rows);
	for (i = 0; dbuf && i < RK_STASH_MAXDISKS; i++)
		kfree(dbuf[i]);
	kfree(dbuf);
	kvfree(fx);
	vfree(buf);
	vfree(rbuf);
out_unlock:
	mutex_unlock(&st->start_mutex);
	return ret;
}

int raidkm_stash_start(struct r5conf *conf)
{
	return rk_stash_recover(conf, false);
}

/*
 * Write records, a read-only dirty start with members missing: the lost
 * list's row check cannot tell a torn stripe without parity to spare, so
 * the recorded stripes read as lost (in memory) until the first write runs
 * the real recovery, and nothing else is checked.
 */
int raidkm_stash_prelist(struct r5conf *conf)
{
	struct raidkm_stash *st = conf->stash;

	if (!st || !rk_stash_rec(st) || !conf->mddev->degraded ||
	    conf->mddev->recovery_cp == MaxSector)
		return 0;
	return rk_stash_recover(conf, true);
}

/* may a dirty start miss every parity's worth of members?  Only when every
 * write since the array was made left a record */
bool raidkm_stash_rec_start_ok(struct r5conf *conf)
{
	struct raidkm_stash *st = conf->stash;

	return st && (st->rec || READ_ONCE(stash_test_rec_trust));
}

struct rk_stash_start_job {
	struct work_struct	work;
	struct r5conf		*conf;
	int			ret;
};

static void rk_stash_start_fn(struct work_struct *work)
{
	struct rk_stash_start_job *j =
		container_of(work, struct rk_stash_start_job, work);
	unsigned int noio = memalloc_noio_save();

	j->ret = raidkm_stash_start(j->conf);
	memalloc_noio_restore(noio);
}

/* raidkm_stash_start() from a worker: the caller may be inside
 * submit_bio (current->bio_list), where its own reads would never run */
int raidkm_stash_start_wait(struct r5conf *conf)
{
	struct raidkm_stash *st = conf->stash;
	struct rk_stash_start_job j = { .conf = conf };

	if (!st || !READ_ONCE(st->pending))
		return 0;
	INIT_WORK_ONSTACK(&j.work, rk_stash_start_fn);
	queue_work(st->wq, &j.work);
	flush_work(&j.work);
	destroy_work_on_stack(&j.work);
	return j.ret;
}

/* ---- the metadata-row map ------------------------------------------------ */

/* is @row (a member chunk row = an array row) marked? */
static bool rk_smap_test(struct raidkm_stash *st, u64 row)
{
	u64 b;

	if (!st->map_on || READ_ONCE(stash_test_no_map))
		return false;
	b = div_u64(row, st->map_rpb);
	return b < st->map_nbits && test_bit(b, st->map);
}

static u32 rk_smap_blk_crc(void *blk)
{
	struct rk_smap_hdr *h = blk;
	u32 saved = h->crc, c;

	h->crc = 0;
	c = raidkm_crc32c_buf(blk, RK_STASH_BLK);
	h->crc = saved;
	return c;
}

static unsigned long *rk_smap_blk_bits(struct raidkm_stash *st, u32 idx)
{
	return st->map + (size_t)idx * (RK_SMAP_BITS / BITS_PER_LONG);
}

/* every member's device, the replacement being built too */
static int rk_smap_rdevs(struct raidkm_stash *st, struct md_rdev **out)
{
	struct r5conf *conf = st->conf;
	int i, n = 0;

	rcu_read_lock();
	for (i = 0; i < conf->raid_disks; i++) {
		struct md_rdev *r[2] = { READ_ONCE(conf->disks[i].rdev),
					 READ_ONCE(conf->disks[i].replacement) };
		int j;

		for (j = 0; j < 2; j++) {
			if (!r[j] || test_bit(Faulty, &r[j]->flags) ||
			    !r[j]->bdev)
				continue;
			atomic_inc(&r[j]->nr_pending);
			out[n++] = r[j];
		}
	}
	rcu_read_unlock();
	return n;
}

static void rk_smap_put_rdevs(struct raidkm_stash *st, struct md_rdev **r,
			      int n)
{
	while (n--)
		rdev_dec_pending(r[n], st->conf->mddev);
}

/*
 * Write map block @idx (its next seq, into the other slot) to every member,
 * FUA.  Under map_mutex.  @buf: one RK_STASH_BLK block.
 */
static void rk_smap_write_block(struct raidkm_stash *st, u32 idx, void *buf,
				struct md_rdev **rdevs)
{
	struct rk_smap_hdr *h = buf;
	u64 seq = ++st->map_seq[idx];
	sector_t sect = st->map_region +
			(sector_t)(seq & 1) * RK_SMAP_COPY_SECTORS +
			(sector_t)idx * (RK_STASH_BLK >> 9);
	int i, n;

	/* little-endian bitmap on disk: the in-memory one as it is (raidkm
	 * runs on little-endian hosts only) */
	memcpy(h + 1, rk_smap_blk_bits(st, idx), RK_SMAP_BITS / 8);
	h->magic = cpu_to_le32(RK_SMAP_MAGIC);
	h->id = cpu_to_le32(st->id);
	h->seq = cpu_to_le64(seq);
	h->idx = cpu_to_le32(idx);
	h->rpb = cpu_to_le32(st->map_rpb);
	h->pad = 0;
	h->crc = cpu_to_le32(rk_smap_blk_crc(buf));
	n = rk_smap_rdevs(st, rdevs);
	for (i = 0; i < n; i++)
		if (rk_stash_rw(rdevs[i], sect, buf, RK_STASH_BLK,
				REQ_OP_WRITE | REQ_FUA | REQ_SYNC))
			md_error(st->conf->mddev, rdevs[i]);
	rk_smap_put_rdevs(st, rdevs, n);
	atomic64_inc(&st->map_writes);
}

/*
 * Write every dirty block; under map_mutex.  The buffers are st's, made at
 * init: a flush cannot fail for memory, so a bio never goes in with its bit
 * only in memory.  A block's dirty bit is cleared only once its write is on
 * every member: rk_smap_covered() treats a dirty block as not covered.
 */
static void rk_smap_flush_dirty(struct raidkm_stash *st)
{
	unsigned long idx;

	for_each_set_bit(idx, st->map_dirty, st->map_nblk) {
		rk_smap_write_block(st, idx, st->map_buf, st->map_rdevs);
		smp_mb__before_atomic();
		clear_bit(idx, st->map_dirty);
	}
}

/* mark the bits of array sectors [s, e); under map_mutex */
static void rk_smap_mark(struct raidkm_stash *st, sector_t s, sector_t e)
{
	struct r5conf *conf = st->conf;
	u64 rowlen = (u64)conf->chunk_sectors *
		     (conf->raid_disks - conf->max_degraded);
	u64 b, b0, b1;

	if (e <= s)
		return;
	b0 = div_u64(div64_u64(s, rowlen), st->map_rpb);
	b1 = div_u64(div64_u64(e - 1, rowlen), st->map_rpb);
	for (b = b0; b <= b1 && b < st->map_nbits; b++) {
		if (test_bit(b, st->map))
			continue;
		/* dirty first: a reader that sees the bit sees the block
		 * dirty until it is on disk (rk_smap_covered) */
		set_bit(div_u64(b, RK_SMAP_BITS), st->map_dirty);
		smp_mb__before_atomic();
		if (!test_and_set_bit(b, st->map))
			atomic64_inc(&st->map_bits);
	}
}

static bool rk_smap_covered(struct raidkm_stash *st, sector_t s, sector_t e)
{
	struct r5conf *conf = st->conf;
	u64 rowlen = (u64)conf->chunk_sectors *
		     (conf->raid_disks - conf->max_degraded);
	u64 b, b0, b1;

	b0 = div_u64(div64_u64(s, rowlen), st->map_rpb);
	b1 = div_u64(div64_u64(e - 1, rowlen), st->map_rpb);
	for (b = b0; b <= b1 && b < st->map_nbits; b++) {
		if (!test_bit(b, st->map))
			return false;
		smp_rmb();
		if (test_bit(div_u64(b, RK_SMAP_BITS), st->map_dirty))
			return false;	/* set, but not on disk yet */
	}
	return true;
}

/* the worker: mark the waiting bios' rows, write the blocks, resubmit */
static void rk_smap_work_fn(struct work_struct *work)
{
	struct raidkm_stash *st = container_of(work, struct raidkm_stash,
					       map_work);
	struct mddev *mddev = st->conf->mddev;
	struct bio_list bl;
	struct bio *bi;
	int n = 0;
	bool queued;
	unsigned int noio = memalloc_noio_save();

	spin_lock_irq(&st->map_lock);
	bl = st->map_bios;
	bio_list_init(&st->map_bios);
	spin_unlock_irq(&st->map_lock);
	mutex_lock(&st->map_mutex);
	for (bi = bl.head; bi; bi = bi->bi_next)
		rk_smap_mark(st, bi->bi_iter.bi_sector, bio_end_sector(bi));
	rk_smap_flush_dirty(st);
	mutex_unlock(&st->map_mutex);
	memalloc_noio_restore(noio);
	/* native snapshots: once the pins go, a snapshot may come to share
	 * the row; the bio looks its row up again */
	for (bi = bl.head; bi; bi = bi->bi_next)
		raidkm_snap_unmap_write(st->conf, bi);
	/*
	 * Their rows are on disk: they go on, through md again, from another
	 * worker.  Every active_io pin is dropped first, and this worker does
	 * not submit: a suspend waits for all the pins -- those of bios still
	 * on map_bios too -- and holds every submitter until it has them.
	 */
	for (bi = bl.head; bi; bi = bi->bi_next)
		n++;
	spin_lock_irq(&st->map_lock);
	bio_list_merge(&st->map_go, &bl);
	spin_unlock_irq(&st->map_lock);
	queued = n > 0;
	while (n--)
		percpu_ref_put(&mddev->active_io);
	if (queued)
		queue_work(st->map_go_wq, &st->map_go_work);
}

static void rk_smap_go_fn(struct work_struct *work)
{
	struct raidkm_stash *st = container_of(work, struct raidkm_stash,
					       map_go_work);
	struct bio_list bl;
	struct bio *bi;

	spin_lock_irq(&st->map_lock);
	bl = st->map_go;
	bio_list_init(&st->map_go);
	spin_unlock_irq(&st->map_lock);
	while ((bi = bio_list_pop(&bl)))
		submit_bio_noacct(bi);
}

/*
 * raid5_make_request: a metadata write into a row the map does not mark
 * yet waits for its bit to be on every member (the worker resubmits it).
 * 1 = handed over, 0 = go on, -EAGAIN = REQ_NOWAIT and it would wait.
 */
int raidkm_stash_map_defer(struct r5conf *conf, struct bio *bi)
{
	struct raidkm_stash *st = conf->stash;
	unsigned long flags;

	if (!st || !st->map_on || bio_op(bi) != REQ_OP_WRITE ||
	    !(bi->bi_opf & REQ_META) || !bio_sectors(bi) ||
	    rk_smap_covered(st, bi->bi_iter.bi_sector, bio_end_sector(bi)))
		return 0;
	if (bi->bi_opf & REQ_NOWAIT)
		return -EAGAIN;
	/* inside md_handle_request (active_io held): pinned while it
	 * waits, so a suspend waits for the map write */
	percpu_ref_get(&conf->mddev->active_io);
	spin_lock_irqsave(&st->map_lock, flags);
	bio_list_add(&st->map_bios, bi);
	spin_unlock_irqrestore(&st->map_lock, flags);
	queue_work(st->map_wq, &st->map_work);
	return 1;
}

/*
 * A snapshot COW copied row @from to @to (not the origin's yet): the copy
 * holds the same metadata, or @meta: the write merged into it is some.  Its
 * bit is on every member before this returns.  (A whole-row COW copies
 * nothing: its own REQ_META, if any, marks the new row in
 * raidkm_stash_map_defer.)
 */
void raidkm_stash_map_copy(struct r5conf *conf, u64 from, u64 to, bool meta)
{
	struct raidkm_stash *st = conf->stash;
	u64 rowlen = (u64)conf->chunk_sectors *
		     (conf->raid_disks - conf->max_degraded), b;

	if (!st || !st->map_on)
		return;
	mutex_lock(&st->map_mutex);
	b = div_u64(from, st->map_rpb);
	if (meta || (b < st->map_nbits && test_bit(b, st->map))) {
		rk_smap_mark(st, to * rowlen, (to + 1) * rowlen);
		rk_smap_flush_dirty(st);
	}
	mutex_unlock(&st->map_mutex);
}

/* raid5_add_disk: a new, replacement or re-added member gets every marked
 * block (its own copy may be empty or old) */
void raidkm_stash_note_member_added(struct r5conf *conf, int slot)
{
	struct raidkm_stash *st = conf->stash;
	u32 idx;

	if (!st)
		return;
	raidkm_stash_slot_changed(conf, slot);
	if (!st->map_on || READ_ONCE(st->pending))
		return;		/* a start writes the union to every member */
	mutex_lock(&st->map_mutex);
	for (idx = 0; idx < st->map_nblk; idx++)
		if (!bitmap_empty(rk_smap_blk_bits(st, idx), RK_SMAP_BITS))
			set_bit(idx, st->map_dirty);
	mutex_unlock(&st->map_mutex);
	queue_work(st->map_wq, &st->map_work);
}

/* another disk is in @slot (added, or its replacement took over): its ring
 * holds no floor yet, and its cache may differ */
void raidkm_stash_slot_changed(struct r5conf *conf, int slot)
{
	struct raidkm_stash *st = conf->stash;
	unsigned long flags;

	if (!st)
		return;
	rk_stash_wc_update(st);
	if (slot >= 0 && slot < RK_STASH_MAXDISKS) {
		spin_lock_irqsave(&st->slock, flags);
		st->mfloor[slot] = 0;
		/* m copies again only once every record sent so far is below
		 * the floor on disk (stash_copies_m) */
		WRITE_ONCE(st->cut_hold_rseq, st->next_rseq);
		spin_unlock_irqrestore(&st->slock, flags);
		WRITE_ONCE(st->floor_push, true);
		if (!READ_ONCE(st->stopping))
			mod_delayed_work(st->wq, &st->lazy, 0);
	}
}

/*
 * md/rk_stash_seed: "<start> <sectors>" per line, array sectors -- the rows
 * a filesystem's mkfs wrote metadata to (tools/raidkm-stash-seed.sh).
 */
int raidkm_stash_map_seed(struct r5conf *conf, const char *page, size_t len)
{
	struct raidkm_stash *st = conf->stash;
	char *buf, *p, *line;
	int ret = 0;

	if (!st || !st->map_on)
		return -EOPNOTSUPP;
	if (conf->mddev->ro)
		return -EROFS;
	if (READ_ONCE(st->pending))
		return -EBUSY;		/* not loaded yet */
	buf = kmemdup_nul(page, len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	mutex_lock(&st->map_mutex);
	p = buf;
	while ((line = strsep(&p, "\n")) && !ret) {
		unsigned long long a, n;

		line = strim(line);
		if (!*line)
			continue;
		if (sscanf(line, "%llu %llu", &a, &n) != 2 || !n ||
		    a + n > conf->mddev->array_sectors || a + n < a) {
			ret = -EINVAL;
			break;
		}
		if (!conf->snap) {
			rk_smap_mark(st, a, a + n);
			continue;
		}
		/*
		 * Origin rows: mark where they are now, and where a COW in
		 * flight is copying one to -- it may have copied the mark
		 * (raidkm_stash_map_copy) already.  A COW that has not yet, or
		 * starts later, needs map_mutex for that and finds this mark.
		 */
		while (n) {
			unsigned long long len;
			sector_t to, s = raidkm_snap_origin_sector(conf, a,
								   &len, &to);

			len = min(len, n);
			rk_smap_mark(st, s, s + len);
			if (to != MaxSector)
				rk_smap_mark(st, to, to + len);
			a += len;
			n -= len;
		}
	}
	rk_smap_flush_dirty(st);	/* what was marked before an error too */
	mutex_unlock(&st->map_mutex);
	kfree(buf);
	return ret;
}

/* a start: every member's newest valid copy of each block, OR-ed; the
 * merged blocks with any bit go back to every member */
static int rk_smap_load(struct raidkm_stash *st)
{
	struct mddev *mddev = st->conf->mddev;
	size_t clen = (size_t)st->map_nblk * RK_STASH_BLK;
	struct md_rdev **rdevs;
	u8 *buf;
	int i, n, c;
	u32 idx;

	if (!st->map_on)
		return 0;
	buf = vmalloc(2 * clen);
	rdevs = kcalloc(2 * RK_STASH_MAXDISKS, sizeof(*rdevs), GFP_KERNEL);
	if (!buf || !rdevs) {
		vfree(buf);
		kfree(rdevs);
		return -ENOMEM;
	}
	mutex_lock(&st->map_mutex);
	n = rk_smap_rdevs(st, rdevs);
	for (i = 0; i < n; i++) {
		for (c = 0; c < 2; c++) {
			size_t o;

			/* 512 KiB a bio: a bio holds at most BIO_MAX_VECS */
			for (o = 0; o < clen; o += RK_SMAP_READ_BYTES)
				if (rk_stash_rw(rdevs[i], st->map_region +
						(sector_t)c * RK_SMAP_COPY_SECTORS +
						(o >> 9), buf + c * clen + o,
						min_t(size_t, clen - o,
						      RK_SMAP_READ_BYTES),
						REQ_OP_READ)) {
					pr_warn("md/raid:%s: stash: cannot read the metadata-row map of %pg; the other members' copies are used\n",
						mdname(mddev), rdevs[i]->bdev);
					goto next;
				}
		}
		for (idx = 0; idx < st->map_nblk; idx++) {
			struct rk_smap_hdr *best = NULL;

			for (c = 0; c < 2; c++) {
				struct rk_smap_hdr *h = (void *)(buf + c * clen +
						(size_t)idx * RK_STASH_BLK);

				if (le32_to_cpu(h->magic) != RK_SMAP_MAGIC ||
				    le32_to_cpu(h->id) != st->id ||
				    le32_to_cpu(h->idx) != idx ||
				    le32_to_cpu(h->rpb) != st->map_rpb ||
				    le32_to_cpu(h->crc) != rk_smap_blk_crc(h))
					continue;
				if (!best || le64_to_cpu(h->seq) >
					     le64_to_cpu(best->seq))
					best = h;
			}
			if (!best)
				continue;
			bitmap_or(rk_smap_blk_bits(st, idx),
				  rk_smap_blk_bits(st, idx),
				  (unsigned long *)(best + 1), RK_SMAP_BITS);
			st->map_seq[idx] = max(st->map_seq[idx],
					       le64_to_cpu(best->seq));
		}
next:
		;
	}
	rk_smap_put_rdevs(st, rdevs, n);
	kfree(rdevs);
	vfree(buf);
	/* bits past the end (a partial last block) never count */
	bitmap_clear(st->map, st->map_nbits,
		     st->map_nblk * RK_SMAP_BITS - st->map_nbits);
	atomic64_set(&st->map_bits, bitmap_weight(st->map, st->map_nbits));
	for (idx = 0; idx < st->map_nblk; idx++)
		if (!bitmap_empty(rk_smap_blk_bits(st, idx), RK_SMAP_BITS))
			set_bit(idx, st->map_dirty);
	rk_smap_flush_dirty(st);
	mutex_unlock(&st->map_mutex);
	return 0;
}

/* init: the map's geometry, or off (no room: an array from an older mdadm) */
static int rk_smap_init(struct raidkm_stash *st)
{
	struct r5conf *conf = st->conf;
	struct mddev *mddev = conf->mddev;
	struct md_rdev *rdev;
	u64 nrows, cap = (u64)RK_SMAP_NBLK * RK_SMAP_BITS;

	BUILD_BUG_ON(RK_SMAP_BITS % BITS_PER_LONG);
	mutex_init(&st->map_mutex);
	spin_lock_init(&st->map_lock);
	bio_list_init(&st->map_bios);
	bio_list_init(&st->map_go);
	INIT_WORK(&st->map_work, rk_smap_work_fn);
	INIT_WORK(&st->map_go_work, rk_smap_go_fn);
	if (!(mddev->new_layout & RAIDKM_LAYOUT_STASH_META))
		return 0;
	st->map_region = st->region + RK_STASH_SECTORS;
	rdev_for_each(rdev, mddev) {
		if (rdev->raid_disk < 0 || !rdev->bdev ||
		    test_bit(Journal, &rdev->flags))
			continue;
		if (bdev_nr_sectors(rdev->bdev) <
		    rdev->data_offset + st->map_region + RK_SMAP_SECTORS) {
			pr_warn("md/raid:%s: stash: %pg has no room for the metadata-row map; metadata at rest beside file data is not covered\n",
				mdname(mddev), rdev->bdev);
			return 0;
		}
	}
	nrows = div_u64(mddev->dev_sectors, conf->chunk_sectors) + 1;
	st->map_rpb = max_t(u64, 1, div64_u64(nrows + cap - 1, cap));
	st->map_nbits = div_u64(nrows + st->map_rpb - 1, st->map_rpb);
	st->map_nblk = div_u64(st->map_nbits + RK_SMAP_BITS - 1, RK_SMAP_BITS);
	st->map = kvcalloc((size_t)st->map_nblk * RK_SMAP_BITS / BITS_PER_LONG,
			   sizeof(long), GFP_KERNEL);
	st->map_seq = kvcalloc(st->map_nblk, sizeof(u64), GFP_KERNEL);
	st->map_dirty = bitmap_zalloc(st->map_nblk, GFP_KERNEL);
	st->map_buf = kmalloc(RK_STASH_BLK, GFP_KERNEL);
	st->map_rdevs = kcalloc(2 * RK_STASH_MAXDISKS, sizeof(*st->map_rdevs),
				GFP_KERNEL);
	/* its own queue: the worker resubmits bios, which may wait for
	 * stripes that st->wq's flush work frees */
	st->map_go_wq = alloc_workqueue("raidkm_smapgo",
					WQ_MEM_RECLAIM | WQ_UNBOUND, 0);
	st->map_wq = alloc_workqueue("raidkm_smap", WQ_MEM_RECLAIM | WQ_UNBOUND,
				     0);
	if (!st->map || !st->map_seq || !st->map_dirty || !st->map_buf ||
	    !st->map_rdevs || !st->map_wq || !st->map_go_wq)
		return -ENOMEM;
	st->map_on = true;
	return 0;
}

static void rk_smap_free(struct raidkm_stash *st)
{
	if (st->map_wq) {
		flush_work(&st->map_work);
		destroy_workqueue(st->map_wq);
	}
	if (st->map_go_wq)
		destroy_workqueue(st->map_go_wq);
	st->map_go_wq = NULL;
	kvfree(st->map);
	kvfree(st->map_seq);
	bitmap_free(st->map_dirty);
	kfree(st->map_buf);
	kfree(st->map_rdevs);
}

/* ---- setup -------------------------------------------------------------- */

static void rk_stash_ext_close(struct raidkm_stash *st)
{
	int i;

	for (i = 0; i < st->next; i++)
		if (st->ext_file[i])
			fput(st->ext_file[i]);
	st->next = 0;
}

/* stash_test_ext: "dev,dev,..." -> st->ext_file[], rings after the members */
static int rk_stash_ext_open(struct raidkm_stash *st)
{
	struct r5conf *conf = st->conf;
	char *buf, *p, *tok;
	int ret = 0;

	if (!stash_test_ext[0])
		return 0;
	buf = kstrdup(stash_test_ext, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	/* each device copy carries every data block of the write in one
	 * unit (rk_stash_io.dpage[RK_STASH_IO_DATA]) */
	if (conf->raid_disks - conf->max_degraded > RK_STASH_IO_DATA) {
		pr_err("md/raid:%s: stash devices: at most %d data members\n",
		       mdname(conf->mddev), RK_STASH_IO_DATA);
		kfree(buf);
		return -E2BIG;
	}
	st->ext0 = conf->raid_disks;
	p = strim(buf);
	while ((tok = strsep(&p, ", \n")) != NULL) {
		struct file *f;

		if (!*tok)
			continue;
		if (st->next == RK_STASH_MAXEXT ||
		    st->ext0 + st->next >= RK_STASH_MAXDISKS) {
			ret = -E2BIG;
			break;
		}
		f = bdev_file_open_by_path(tok, BLK_OPEN_READ | BLK_OPEN_WRITE,
					   st, NULL);
		if (IS_ERR(f)) {
			ret = PTR_ERR(f);
			pr_err("md/raid:%s: stash device %s: %d\n",
			       mdname(conf->mddev), tok, ret);
			break;
		}
		if (bdev_nr_sectors(file_bdev(f)) < RK_STASH_SECTORS) {
			fput(f);
			ret = -ENOSPC;
			break;
		}
		st->ext_file[st->next++] = f;
	}
	kfree(buf);
	if (ret) {
		rk_stash_ext_close(st);
		return ret;
	}
	if (st->next)
		pr_info("md/raid:%s: stash: %d stash devices (prototype, write side only)\n",
			mdname(conf->mddev), st->next);
	return 0;
}

int raidkm_stash_init(struct r5conf *conf)
{
	struct mddev *mddev = conf->mddev;
	struct raidkm_stash *st;
	struct md_rdev *rdev;
	int i, ret;

	if (!conf->lost || (mddev->new_layout & RAIDKM_LAYOUT_CSUM) ||
	    RAID5_STRIPE_SIZE(conf) != RK_STASH_BLK ||
	    conf->raid_disks > RK_STASH_MAXDISKS ||
	    sizeof(struct rk_stash_hdr) + sizeof(struct rk_stash_rec) +
	    conf->raid_disks * sizeof(struct rk_stash_ent) > RK_STASH_BLK) {
		pr_err("md/raid:%s: stash: needs the lost list, 4 KiB stripes, no native checksums, at most %zu members\n",
		       mdname(mddev),
		       (RK_STASH_BLK - sizeof(struct rk_stash_hdr) -
			sizeof(struct rk_stash_rec)) / sizeof(struct rk_stash_ent));
		return -EINVAL;
	}
	st = kzalloc(sizeof(*st), GFP_KERNEL);
	if (!st)
		return -ENOMEM;
	st->conf = conf;
	st->region = raidkm_lost_start(conf) + RK_LOST_SECTORS;
	st->id = crc32c(0, mddev->uuid, sizeof(mddev->uuid));
	spin_lock_init(&st->lock);
	INIT_LIST_HEAD(&st->pool);
	atomic_set(&st->nopen, 0);
	mutex_init(&st->start_mutex);
	spin_lock_init(&st->slock);
	INIT_LIST_HEAD(&st->unreleased);
	INIT_LIST_HEAD(&st->to_flush);
	INIT_LIST_HEAD(&st->no_space);
	xa_init(&st->live);
	xa_init(&st->live_rrow);
	xa_init(&st->live_sh);
	init_waitqueue_head(&st->wait);
	init_waitqueue_head(&st->flush_wait);
	atomic_set(&st->inflight, 0);
	INIT_WORK(&st->flush_work, rk_stash_flush_fn);
	INIT_WORK(&st->rec_work, rk_stash_rec_fn);
	INIT_WORK(&st->run_work, rk_stash_run_fn);
	INIT_WORK(&st->bretry_work, rk_stash_bretry_fn);
	INIT_LIST_HEAD(&st->b_retry);
	INIT_DELAYED_WORK(&st->full_dw, rk_stash_full_fn);
	INIT_LIST_HEAD(&st->park);
	INIT_DELAYED_WORK(&st->lazy, rk_stash_lazy_fn);
	st->next_rseq = 1;
	st->pending = true;
	st->meta = !!(mddev->new_layout & RAIDKM_LAYOUT_STASH_META);
	st->rec = !raidkm_layout_is_dcl(mddev->new_layout) &&
		  (mddev->new_layout & RAIDKM_LAYOUT_STASH_REC);
	st->start_dirty = mddev->recovery_cp != MaxSector;
	for (i = 0; i < RK_STASH_MAXDISKS; i++) {
		INIT_LIST_HEAD(&st->ring[i].ios);
		st->ring[i].head = 1;
	}
	rdev_for_each(rdev, mddev) {
		if (rdev->raid_disk < 0 || !rdev->bdev ||
		    test_bit(Journal, &rdev->flags))
			continue;
		if (bdev_nr_sectors(rdev->bdev) <
		    rdev->data_offset + st->region + RK_STASH_SECTORS) {
			pr_err("md/raid:%s: stash: %pg has no room for its ring (mdadm --lost-list=stash reserves it)\n",
			       mdname(mddev), rdev->bdev);
			kfree(st);
			return -EINVAL;
		}
	}
	ret = rk_smap_init(st);
	if (ret) {
		rk_smap_free(st);
		kfree(st);
		return ret;
	}
	/* a volatile cache on any member: data writes are flushed before
	 * their records are released.  Again when a slot's disk changes. */
	rk_stash_wc_update(st);
	if (!st->rec) {
		st->uf_row = vzalloc(sizeof(u64) << RK_STASH_UF_BITS_ROW);
		st->uf_sh = vzalloc(sizeof(u64) << RK_STASH_UF_BITS_SH);
		if (!st->uf_row || !st->uf_sh) {
			vfree(st->uf_row);
			vfree(st->uf_sh);
			rk_smap_free(st);
			kfree(st);
			return -ENOMEM;
		}
	}
	st->wq = alloc_workqueue("raidkm_stash", WQ_MEM_RECLAIM | WQ_UNBOUND, 0);
	if (!st->wq) {
		vfree(st->uf_row);
		vfree(st->uf_sh);
		rk_smap_free(st);
		kfree(st);
		return -ENOMEM;
	}
	ret = rk_stash_ext_open(st);
	if (ret) {
		destroy_workqueue(st->wq);
		vfree(st->uf_row);
		vfree(st->uf_sh);
		rk_smap_free(st);
		kfree(st);
		return ret;
	}
	/* no queue: the md worker builds them (stash_b_offload has no effect) */
	st->bwq = alloc_workqueue("raidkm_stash_b", WQ_UNBOUND | WQ_HIGHPRI |
				  WQ_MEM_RECLAIM, 0);
	conf->stash = st;
	return 0;
}

void raidkm_stash_free(struct r5conf *conf)
{
	struct raidkm_stash *st = conf->stash;
	int i;

	if (!st)
		return;
	/* the flush worker re-arms the lazy one: flush, then cancel, and
	 * nothing re-arms it after that */
	WRITE_ONCE(st->stopping, true);
	flush_work(&st->flush_work);
	flush_work(&st->rec_work);
	flush_work(&st->run_work);
	if (st->bwq) {
		/* its works hold stripes: none left once quiesced */
		destroy_workqueue(st->bwq);
		st->bwq = NULL;
	}
	flush_work(&st->bretry_work);
	cancel_delayed_work_sync(&st->full_dw);
	cancel_delayed_work_sync(&st->lazy);
	/* ring writes still out (a quiesce that gave up): their endio uses
	 * st; once the count is 0, the lock orders its last use before us */
	wait_event(st->wait, !atomic_read(&st->inflight));
	spin_lock_irq(&st->wait.lock);
	spin_unlock_irq(&st->wait.lock);
	destroy_workqueue(st->wq);
	{
		struct rk_stash_sst *sst, *n;

		/* left by a quiesce that gave up (to_flush ones are here too) */
		list_for_each_entry_safe(sst, n, &st->unreleased, order) {
			list_del(&sst->order);
			kfree(sst->brec);
			kfree(sst);
		}
	}
	for (i = 0; i < RK_STASH_MAXDISKS; i++) {
		struct rk_stash_io *io, *n;

		list_for_each_entry_safe(io, n, &st->ring[i].ios, ring) {
			WARN_ON_ONCE(io->submitted && !io->done);
			list_del(&io->ring);
			__free_page(io->hdr);
			kfree(io);
		}
	}
	rk_stash_pool_free(st);
	vfree(st->uf_row);
	vfree(st->uf_sh);
	rk_stash_ext_close(st);
	xa_destroy(&st->live);
	xa_destroy(&st->live_rrow);
	xa_destroy(&st->live_sh);
	rk_smap_free(st);
	conf->stash = NULL;
	kfree(st);
}

ssize_t raidkm_stash_show(struct r5conf *conf, char *page)
{
	struct raidkm_stash *st = conf->stash;
	int n;

	if (!st)
		return sprintf(page, "off\n");
	n = sprintf(page,
		       "scope %s pending %d next_rseq %llu floor_disk %llu stripes %lld forced %lld ios %lld no_space_waits %lld flushes %lld found %lld applied_new %lld applied_old %lld unsolved %lld ignored %lld map %s rpb %u map_bits %lld map_writes %lld map_stashed %lld rec %d rec_only %lld row_recs %lld torn %lld rows_whole %lld rows_torn %lld ext %d gc %d applied_mixed %lld intents %lld intent_torn %lld two_phase %d pf_data_only %d ack_early %d late_b %lld b_retries %lld old_pre %lld old_pre_bad %lld old_skip %lld rescued %lld rrow_waits %lld preflushes %lld copies_m %lld nodata1 %lld\n",
		       rk_stash_meta_only(st) ? "meta" : "all",
		       READ_ONCE(st->pending), st->next_rseq,
		       READ_ONCE(st->floor_disk),
		       atomic64_read(&st->stripes), atomic64_read(&st->forced),
		       atomic64_read(&st->ios),
		       atomic64_read(&st->no_space_waits),
		       atomic64_read(&st->flushes),
		       atomic64_read(&st->rec_found),
		       atomic64_read(&st->rec_applied_new),
		       atomic64_read(&st->rec_applied_old),
		       atomic64_read(&st->rec_unsolved),
		       atomic64_read(&st->rec_ignored),
		       st->map_on ? "on" : "off", st->map_rpb,
		       atomic64_read(&st->map_bits),
		       atomic64_read(&st->map_writes),
		       atomic64_read(&st->map_stashed),
		       rk_stash_rec(st), atomic64_read(&st->rec_only),
		       atomic64_read(&st->row_recs),
		       atomic64_read(&st->rec_torn),
		       atomic64_read(&st->rec_rows_whole),
		       atomic64_read(&st->rec_rows_torn), st->next,
		       READ_ONCE(stash_gc_depth),
		       atomic64_read(&st->rec_applied_mixed),
		       atomic64_read(&st->intents),
		       atomic64_read(&st->rec_intent_torn),
		       READ_ONCE(stash_two_phase), READ_ONCE(stash_pf_data_only),
		       READ_ONCE(stash_ack_early),
		       atomic64_read(&st->late_b),
		       atomic64_read(&st->b_retries),
		       atomic64_read(&st->old_pre),
		       atomic64_read(&st->old_pre_bad),
		       atomic64_read(&st->old_skip),
		       atomic64_read(&st->rescued),
		       atomic64_read(&st->rrow_waits),
		       atomic64_read(&st->preflushes),
		       atomic64_read(&st->copies_m),
		       atomic64_read(&st->nodata1));
	return n;
}
