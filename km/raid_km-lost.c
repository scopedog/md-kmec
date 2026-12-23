// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * raidkm lost list: storage.  See raid_km_lost.h; the row check that fills
 * it and the I/O gates that use it are in raid_km.c.
 */
#include <linux/blkdev.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/crc32c.h>
#include <linux/bitmap.h>
#include <linux/math64.h>

#include "md.h"
#include "raid_km.h"
#include "raid_km-log.h"
#include "raid_km_rowmap.h"
#include "raid_km_snap.h"
#include "raid_km_lost.h"

#define RK_LOST_LAZY_DELAY	(5 * HZ)

struct rk_lost_hdr {
	__le32	magic;
	__le32	id;
	__le64	gen;
	__le32	count;
	__le32	ecrc;		/* crc32c of the count entries */
	__le32	hcrc;		/* crc32c of the fields above, dirty_cp1 when set,
				 * and the event counts */
	__le32	hflags;		/* RK_LOST_HF_*; not in hcrc (below) */
	__le64	dirty_cp1;	/* lo->dirty_cp + 1; 0 = none (older lists) */
	__le32	il_nonce;	/* the intent log the list trusts (its devices' */
	__le32	il_mask;	/* nonce) and which of them are current; 0 = none */
};

/*
 * A resync was given up because the list was full (lo->room_gaveup).  Not
 * covered by hcrc, unlike dirty_cp1: it only keeps a recovery from
 * freezing and never decides what a read is served, so a kernel that does
 * not know it starts the array (as before: a new disk may be taken and its
 * recovery freeze), and a damaged bit can only refuse a disk or let one in.
 */
#define RK_LOST_HF_ROOM_GAVEUP	0x1

struct rk_lost_ent {
	__le64	msect;
	__le32	member;
	__le32	flags;
};

static inline unsigned long rk_lost_key_msect(unsigned long key)
{
	return (key >> 8) << 3;
}

sector_t raidkm_lost_reserve_sectors(int layout)
{
	/* the stash rings follow the list (raid_km_stash.h) */
	return (layout & RAIDKM_LAYOUT_LOST) ?
	       RK_LOST_SECTORS + raidkm_stash_reserve_sectors(layout) : 0;
}

/* data_offset relative start of copy @c */
static sector_t rk_lost_copy(struct raidkm_lost *lo, int c)
{
	return lo->region + (sector_t)c * RK_LOST_COPY_PAGES * (RK_LOST_PAGE >> 9);
}

/* the per-member event counts follow the header in its page */
#define RK_LOST_HDR_EVENTS	64

static u32 rk_lost_hcrc(const struct rk_lost_hdr *h)
{
	u32 c = crc32c(0, h, offsetof(struct rk_lost_hdr, hcrc));

	/* only when set: a list without one keeps its crc, and a kernel
	 * that does not know the field finds a list with one damaged and
	 * refuses to start -- rather than serve the unchecked rows (both
	 * copies carry it: raidkm_lost_sync_skip saves twice) */
	if (h->dirty_cp1)
		c = crc32c(c, &h->dirty_cp1, sizeof(h->dirty_cp1));
	if (h->il_nonce || h->il_mask)	/* the same rule: only when set */
		c = crc32c(c, &h->il_nonce, 2 * sizeof(h->il_nonce));

	return crc32c(c, (const u8 *)h + RK_LOST_HDR_EVENTS,
		      RK_LOST_MAXDISKS * sizeof(__le64)) ^ RK_LOST_MAGIC;
}

/* ---- load ------------------------------------------------------------ */

/*
 * Read copy @c on @rdev into @buf (RK_LOST_COPY_PAGES pages).  1 = a good
 * copy of this array (*gen set), 0 = never written (all-zero header),
 * -1 = damaged or another array's.
 */
static int rk_lost_read_copy(struct raidkm_lost *lo, struct md_rdev *rdev,
			     int c, u8 *buf, u64 *gen)
{
	struct rk_lost_hdr *h = (struct rk_lost_hdr *)buf;
	sector_t s = rk_lost_copy(lo, c);
	u32 count, p, pages;

	if (!sync_page_io(rdev, s, RK_LOST_PAGE, lo->bounce, REQ_OP_READ, false))
		return -1;
	memcpy(buf, page_address(lo->bounce), RK_LOST_PAGE);
	if (!memchr_inv(buf, 0, sizeof(*h)))
		return 0;
	if (le32_to_cpu(h->magic) != RK_LOST_MAGIC ||
	    le32_to_cpu(h->hcrc) != rk_lost_hcrc(h) ||
	    le32_to_cpu(h->id) != lo->id)
		return -1;
	count = le32_to_cpu(h->count);
	if (count > RK_LOST_MAX)
		return -1;
	pages = DIV_ROUND_UP(count * RK_LOST_ENTRY, RK_LOST_PAGE);
	for (p = 0; p < pages; p++) {
		if (!sync_page_io(rdev, s + (sector_t)(p + 1) * (RK_LOST_PAGE >> 9),
				  RK_LOST_PAGE, lo->bounce, REQ_OP_READ, false))
			return -1;
		memcpy(buf + (size_t)(p + 1) * RK_LOST_PAGE,
		       page_address(lo->bounce), RK_LOST_PAGE);
	}
	if (crc32c(0, buf + RK_LOST_PAGE, (size_t)count * RK_LOST_ENTRY) !=
	    le32_to_cpu(h->ecrc))
		return -1;
	*gen = le64_to_cpu(h->gen);
	return 1;
}

/*
 * The newest good copy on any member in the array wins.  No member with a
 * copy at all = a fresh list.  Copies, but none good = refuse: we cannot
 * tell which blocks are lost, and starting would serve them.
 */
static int rk_lost_load(struct raidkm_lost *lo)
{
	struct r5conf *conf = lo->conf;
	struct mddev *mddev = conf->mddev;
	u8 *buf, *best;
	u64 bestgen = 0, gen;
	bool found = false, damaged = false;
	struct md_rdev *rdev;
	u32 i, count;
	int c, r;

	buf = vmalloc((size_t)RK_LOST_COPY_PAGES * RK_LOST_PAGE);
	best = vmalloc((size_t)RK_LOST_COPY_PAGES * RK_LOST_PAGE);
	if (!buf || !best) {
		vfree(buf);
		vfree(best);
		return -ENOMEM;
	}
	rdev_for_each(rdev, mddev) {
		if (rdev->raid_disk < 0 || test_bit(Faulty, &rdev->flags) ||
		    test_bit(Journal, &rdev->flags) || !rdev->bdev)
			continue;
		for (c = 0; c < 2; c++) {
			r = rk_lost_read_copy(lo, rdev, c, buf, &gen);
			if (r < 0) {
				damaged = true;
				continue;
			}
			if (r == 0 || (found && gen <= bestgen))
				continue;
			found = true;
			bestgen = gen;
			swap(buf, best);
		}
	}
	if (!found) {
		vfree(buf);
		vfree(best);
		if (damaged) {
			pr_err("md/raid:%s: lost list: no member has a readable copy; not starting (the blocks it lists would be served)\n",
			       mdname(mddev));
			return -EIO;
		}
		return 0;
	}
	if (damaged)
		pr_warn("md/raid:%s: lost list: some copies are damaged; using generation %llu\n",
			mdname(mddev), bestgen);
	count = le32_to_cpu(((struct rk_lost_hdr *)best)->count);
	for (i = 0; i < count; i++) {
		struct rk_lost_ent *e = (struct rk_lost_ent *)
			(best + RK_LOST_PAGE) + i;
		unsigned long key = rk_lost_key(le64_to_cpu(e->msect),
						le32_to_cpu(e->member));

		void *old = xa_store(&lo->map, key, xa_mk_value(
				le32_to_cpu(e->flags) & RK_LOST_F_FINAL ?
				RK_LOST_FINAL : RK_LOST_RESTORABLE), GFP_KERNEL);

		if (xa_is_err(old)) {
			/* an entry left out would be served */
			vfree(buf);
			vfree(best);
			pr_err("md/raid:%s: lost list: no memory for its %u entries; not starting\n",
			       mdname(mddev), count);
			return xa_err(old);
		}
		if (!old)
			atomic_long_inc(&lo->count);
	}
	lo->gen = bestgen;
	lo->il_nonce = le32_to_cpu(((struct rk_lost_hdr *)best)->il_nonce);
	lo->il_mask = le32_to_cpu(((struct rk_lost_hdr *)best)->il_mask);
	if (((struct rk_lost_hdr *)best)->dirty_cp1) {
		lo->dirty_cp = le64_to_cpu(((struct rk_lost_hdr *)best)->dirty_cp1) - 1;
		/* only with a kept point: a whole resync clears both */
		lo->room_gaveup = le32_to_cpu(((struct rk_lost_hdr *)best)->hflags) &
				  RK_LOST_HF_ROOM_GAVEUP;
		lo->gaveup_loaded = lo->room_gaveup;
		pr_warn("md/raid:%s: lost list: rows past sector %llu were never checked after a resync given up (%s)%s\n",
			mdname(mddev), (unsigned long long)lo->dirty_cp,
			lo->room_gaveup ? "the list was full" : "members missing",
			lo->room_gaveup ? "; a new member is not taken until a whole resync" : "");
	}
	for (i = 0; i < RK_LOST_MAXDISKS; i++)
		lo->cur_events[i] = le64_to_cpu(((__le64 *)(best +
					RK_LOST_HDR_EVENTS))[i]);
	vfree(buf);
	vfree(best);
	if (count)
		pr_warn("md/raid:%s: lost list: %u block(s) cannot be read (generation %llu)\n",
			mdname(mddev), count, bestgen);
	return 0;
}

/* ---- save ------------------------------------------------------------ */

/* write page @p of copy @c (in lo->bounce) to every member; 0 = none took it */
static int rk_lost_write_page(struct raidkm_lost *lo, int c, u32 p)
{
	struct r5conf *conf = lo->conf;
	struct mddev *mddev = conf->mddev;
	sector_t s = rk_lost_copy(lo, c) + (sector_t)p * (RK_LOST_PAGE >> 9);
	int slot, ok = 0;

	for (slot = 0; slot < conf->raid_disks * 2; slot++) {
		struct md_rdev *rdev = raidkm_rowmap_member(conf, slot);

		if (!rdev)
			continue;
		if (sync_page_io(rdev, s, RK_LOST_PAGE, lo->bounce,
				 REQ_OP_WRITE | REQ_SYNC | REQ_FUA, false))
			ok++;
		else
			md_error(mddev, rdev);
		rdev_dec_pending(rdev, mddev);
	}
	return ok;
}

/*
 * Write the whole list as the next generation, to the copy the last save
 * did not use: entries first, then the header, each with FUA, so a crash
 * leaves the previous copy the newest good one.  0 or -errno; on an error
 * the caller must not act as if the list were on disk.
 */
int raidkm_lost_save(struct r5conf *conf)
{
	struct raidkm_lost *lo = conf->lost;
	struct rk_lost_hdr *h;
	u8 *ents;
	unsigned long key;
	void *v;
	u32 count = 0, p, pages;
	int c, ret = 0;

	if (!lo)
		return 0;
	/* read-only or auto-read-only (mddev->ro != MD_RDWR): nothing is
	 * written to the members; raidkm_lost_bio() saves before the first
	 * write, raid5_sync_request() before a pass */
	if (READ_ONCE(conf->mddev->ro)) {
		WRITE_ONCE(lo->ro_pending, true);
		return 0;
	}
	/* what the list says may follow from replayed snapshot records */
	if (raidkm_snap_settle(conf))
		return -EIO;
	ents = vzalloc((size_t)(RK_LOST_COPY_PAGES - 1) * RK_LOST_PAGE);
	if (!ents)
		return -ENOMEM;
	mutex_lock(&lo->save_mutex);
	lo->dirty = false;
	WRITE_ONCE(lo->final_pending, false);
	bitmap_zero(lo->returning_scratch, RK_LOST_MAXDISKS);
	xa_for_each(&lo->map, key, v) {
		__set_bit(key & 0xff, lo->returning_scratch);
		struct rk_lost_ent *e = (struct rk_lost_ent *)ents + count;

		if (count == RK_LOST_MAX) {
			ret = -ENOSPC;
			break;
		}
		e->msect = cpu_to_le64(rk_lost_key_msect(key));
		e->member = cpu_to_le32(key & 0xff);
		e->flags = cpu_to_le32(xa_to_value(v) == RK_LOST_FINAL ?
				       RK_LOST_F_FINAL : 0);
		count++;
	}
	if (ret)
		goto out;
	c = (lo->gen + 1) & 1;
	pages = DIV_ROUND_UP(count * RK_LOST_ENTRY, RK_LOST_PAGE);
	for (p = 0; p < pages; p++) {
		memcpy(page_address(lo->bounce), ents + (size_t)p * RK_LOST_PAGE,
		       RK_LOST_PAGE);
		if (!rk_lost_write_page(lo, c, p + 1)) {
			ret = -EIO;
			goto out;
		}
	}
	/* a member back in sync with nothing listed needs no event count */
	for (p = 0; p < RK_LOST_MAXDISKS && p < conf->raid_disks; p++) {
		struct md_rdev *rd;

		if (!lo->cur_events[p] || test_bit(p, lo->returning_scratch))
			continue;
		rcu_read_lock();
		rd = READ_ONCE(conf->disks[p].rdev);
		if (rd && test_bit(In_sync, &rd->flags) &&
		    !test_bit(Faulty, &rd->flags)) {
			lo->cur_events[p] = 0;
			clear_bit(p, lo->crash_member);
		}
		rcu_read_unlock();
	}
	h = page_address(lo->bounce);
	memset(h, 0, RK_LOST_PAGE);
	for (p = 0; p < RK_LOST_MAXDISKS; p++)
		((__le64 *)((u8 *)h + RK_LOST_HDR_EVENTS))[p] =
			cpu_to_le64(lo->cur_events[p]);
	h->magic = cpu_to_le32(RK_LOST_MAGIC);
	h->id = cpu_to_le32(lo->id);
	h->gen = cpu_to_le64(lo->gen + 1);
	h->count = cpu_to_le32(count);
	if (lo->dirty_cp != MaxSector) {
		h->dirty_cp1 = cpu_to_le64((u64)lo->dirty_cp + 1);
		if (READ_ONCE(lo->room_gaveup))
			h->hflags = cpu_to_le32(RK_LOST_HF_ROOM_GAVEUP);
	}
	h->il_nonce = cpu_to_le32(lo->il_nonce);
	h->il_mask = cpu_to_le32(lo->il_mask);
	h->ecrc = cpu_to_le32(crc32c(0, ents, (size_t)count * RK_LOST_ENTRY));
	h->hcrc = cpu_to_le32(rk_lost_hcrc(h));
	if (!rk_lost_write_page(lo, c, 0)) {
		ret = -EIO;
		goto out;
	}
	lo->gen++;
	WRITE_ONCE(lo->ro_pending, false);
	atomic64_inc(&lo->saves);
out:
	if (ret) {
		lo->dirty = true;
		WRITE_ONCE(lo->final_pending, true);
		atomic64_inc(&lo->save_errors);
		pr_err_ratelimited("md/raid:%s: lost list: save failed (%d)\n",
				   mdname(conf->mddev), ret);
	}
	mutex_unlock(&lo->save_mutex);
	vfree(ents);
	return ret;
}

static void rk_lost_lazy_fn(struct work_struct *work)
{
	struct raidkm_lost *lo = container_of(to_delayed_work(work),
					      struct raidkm_lost, lazy);

	if (READ_ONCE(lo->dirty) && !READ_ONCE(lo->conf->mddev->ro))
		raidkm_lost_save(lo->conf);
}

/* ---- the intent log's devices ----------------------------------------- */

/*
 * The intent log (raid_km-intent.c) writes every unit to each of its
 * current devices.  Which devices are current, and of which log (its
 * nonce), is kept here, on the members: a start trusts the log only from a
 * device still current, and a device that misses a write -- absent, failed,
 * or written to while the log was off -- stops being current on disk
 * before the write goes out.  The save is synchronous.
 */
void raidkm_lost_il_get(struct r5conf *conf, u32 *nonce, u32 *mask)
{
	/* (raidkm_lost_il_set @lazy: at start, saved before the first write) */
	*nonce = conf->lost->il_nonce;
	*mask = conf->lost->il_mask;
}

int raidkm_lost_il_set(struct r5conf *conf, u32 nonce, u32 mask, bool lazy)
{
	struct raidkm_lost *lo = conf->lost;
	u32 on = lo->il_nonce, om = lo->il_mask;
	int ret;

	if (on == nonce && om == mask)
		return 0;
	lo->il_nonce = nonce;
	lo->il_mask = mask;
	/* at start: on disk before the first write (raidkm_lost_bio, a sync
	 * pass), and not at all if the start is refused -- a start refused
	 * without its log devices must not cost the next one the log */
	if (lazy) {
		WRITE_ONCE(lo->ro_pending, true);
		return 0;
	}
	ret = raidkm_lost_save(conf);
	if (ret) {	/* what is on disk stays what we know: retry it all */
		lo->il_nonce = on;
		lo->il_mask = om;
	}
	return ret;
}

/* ---- a member failing ------------------------------------------------- */

/*
 * A row checked with d members missing may still hold half-written
 * stripes: the check listed only the missing members' blocks, the parity
 * stays torn.  Once another member fails, its blocks there would be
 * decoded from that parity -- so every row and stripe mark goes, and the
 * rows past the resync point are checked again with the members left.
 * Until the clear has run, every mark counts as stale.  Any context.
 */
void raidkm_lost_note_failure(struct r5conf *conf)
{
	struct raidkm_lost *lo = conf->lost;

	if (READ_ONCE(lo->consistent))
		return;
	atomic_inc(&lo->vepoch);
	queue_work(system_unbound_wq, &lo->vclear);
}

/* no room for another entry */
bool raidkm_lost_full(struct r5conf *conf)
{
	return atomic_long_read(&conf->lost->count) >= RK_LOST_MAX;
}

/*
 * Rows are still unchecked and, for a row whose missing members all hold
 * data, fewer parities are left over than blocks to rebuild: a check cannot
 * tell every torn stripe (raidkm_lost_verify_span), so a resync would list
 * the rest of the array.  It is given up, as with m members missing.
 */
bool raidkm_lost_too_few(struct r5conf *conf)
{
	struct raidkm_lost *lo = conf->lost;

	return lo && !READ_ONCE(lo->consistent) &&
	       2 * READ_ONCE(conf->mddev->degraded) > conf->m &&
	       min(READ_ONCE(conf->mddev->recovery_cp),
		   READ_ONCE(lo->dirty_cp)) != MaxSector;
}

/*
 * Every stripe the crash may have torn had its blocks on the members in
 * @miss listed, with the members as they were at @epoch.
 */
void raidkm_lost_log_listed(struct r5conf *conf, int epoch,
			    const unsigned long *miss)
{
	struct raidkm_lost *lo = conf->lost;

	WRITE_ONCE(lo->log_listed, false);
	smp_wmb();
	bitmap_copy(lo->log_miss, miss, RK_LOST_MAXDISKS);
	lo->log_epoch = epoch;
	smp_store_release(&lo->log_listed, true);
}

/* @member's blocks in every stripe the crash may have torn are listed */
bool raidkm_lost_log_has(struct r5conf *conf, int member)
{
	struct raidkm_lost *lo = conf->lost;

	return smp_load_acquire(&lo->log_listed) &&
	       lo->log_epoch == atomic_read(&lo->vepoch) &&
	       test_bit(member, lo->log_miss);
}

static void rk_lost_vclear_fn(struct work_struct *work)
{
	struct raidkm_lost *lo = container_of(work, struct raidkm_lost, vclear);
	unsigned long key;
	void *v;
	int e;

	down_write(&lo->vsem);
	e = atomic_read(&lo->vepoch);
	if (READ_ONCE(lo->consistent)) {
		smp_store_release(&lo->vclean, e);
		up_write(&lo->vsem);
		return;
	}
	/* rows found whole stay so */
	bitmap_copy(lo->verified, lo->whole, lo->nrows);
	xa_for_each(&lo->spans, key, v) {
		struct rk_lost_spans *sp = v;
		unsigned int bits = lo->span_longs * BITS_PER_LONG;

		if (bitmap_empty(sp->bits + lo->span_longs, bits)) {
			xa_erase(&lo->spans, key);
			kfree_rcu(sp, rcu);
		} else {
			bitmap_copy(sp->bits, sp->bits + lo->span_longs, bits);
		}
	}
	smp_store_release(&lo->vclean, e);	/* after the clear: marks_stale */
	up_write(&lo->vsem);
}

/* ---- the resync point md gives up ------------------------------------ */

/*
 * A resync with m members missing has nothing to resync with, and
 * raid5_sync_request() declares it done: md then records the array clean
 * (recovery_cp = MaxSector) and the row checks would stop -- every row
 * past the resync point would be decoded as it is, half-written stripes
 * included.  The lost list keeps that point instead, on disk before md
 * records anything; the checks go on (raidkm_lost_gating), and a start
 * takes the point back as its resync point.  @full: given up because the
 * list is full (the caller says so in its own message), which is kept too
 * (room_gaveup, saved): a new member is refused until a whole resync, also
 * after a restart.  0, or -errno: the caller must not let the pass end.
 */
int raidkm_lost_sync_skip(struct r5conf *conf, sector_t sector_nr, bool full)
{
	struct raidkm_lost *lo = conf->lost;
	struct mddev *mddev = conf->mddev;
	sector_t cp = READ_ONCE(mddev->recovery_cp);
	bool mark = full && !READ_ONCE(lo->room_gaveup);
	int ret;

	/* a clean array stays clean (a check or repair skipped with m
	 * missing changes nothing), and a check never moves recovery_cp */
	if (!READ_ONCE(mddev->degraded) || cp == MaxSector ||
	    READ_ONCE(lo->consistent) ||
	    test_bit(MD_RECOVERY_CHECK, &mddev->recovery) ||
	    (cp >= lo->dirty_cp && !mark))
		return 0;
	if (cp < lo->dirty_cp) {
		WRITE_ONCE(lo->dirty_cp, cp);
		if (!full)
			pr_warn("md/raid:%s: lost list: the resync is given up with %d members missing; rows past sector %llu stay checked before use\n",
				mdname(mddev), mddev->degraded,
				(unsigned long long)cp);
	}
	if (full)
		WRITE_ONCE(lo->room_gaveup, true);
	/* both copies: a kernel that does not know the point must find no
	 * good copy without it (the older copy would start it clean) */
	ret = raidkm_lost_save(conf);
	if (!ret)
		ret = raidkm_lost_save(conf);
	return ret;
}

/*
 * The end of a sync pass.  @whole: a resync or repair that ran to the end
 * without giving up.  If it began at or before the kept point, every row
 * past it has been resynced: the point goes.
 */
void raidkm_lost_sync_end(struct r5conf *conf, bool whole)
{
	struct raidkm_lost *lo = conf->lost;

	if (whole && lo->dirty_cp != MaxSector &&
	    lo->pass_start <= lo->dirty_cp) {
		sector_t old = lo->dirty_cp;

		WRITE_ONCE(lo->dirty_cp, MaxSector);
		if (raidkm_lost_save(conf)) {
			WRITE_ONCE(lo->dirty_cp, old);	/* still on disk: keep checking */
		} else {
			WRITE_ONCE(lo->room_gaveup, false);
			WRITE_ONCE(lo->gaveup_loaded, false);
			pr_info("md/raid:%s: lost list: resync complete, every row is consistent again\n",
				mdname(conf->mddev));
		}
	}
	lo->pass_start = MaxSector;
}

/* ---- entries --------------------------------------------------------- */

bool raidkm_lost_has(struct r5conf *conf, sector_t msect, int member)
{
	struct raidkm_lost *lo = conf->lost;

	if (!lo || !atomic_long_read(&lo->count))
		return false;
	return xa_load(&lo->map, rk_lost_key(msect, member)) != NULL;
}

/* in memory only: the caller saves before anything depends on it */
/* write records: every row counts as checked (the stash recovery put right
 * or listed every stripe that may be torn) */
void raidkm_lost_verified_all(struct r5conf *conf)
{
	struct raidkm_lost *lo = conf->lost;

	if (lo && lo->verified) {
		bitmap_fill(lo->verified, lo->nrows);
		WRITE_ONCE(lo->consistent, true);
	}
}

/*
 * 1 = added, 0 = it was listed already, or -errno.  In memory only.  A
 * member's copy is the right data only if it dropped out with this crash
 * (fresh), and only for a block nothing could write since.  Anything else
 * reads as an error until overwritten.
 */
int raidkm_lost_add(struct r5conf *conf, sector_t msect, int member,
		    enum rk_lost_when when)
{
	struct raidkm_lost *lo = conf->lost;
	/*
	 * Fresh: dropped out with this crash.  Fresh back: that member, back
	 * in its slot with its own data and still behind -- a row checked
	 * only now (a resync given up with the list full, then its recovery)
	 * has had no write since the crash either (a write checks its row
	 * first), so its copy there is the data all the same.  Not a member
	 * that dropped out at an earlier crash (raidkm_lost_member_current
	 * is true for it too): the array took writes without it since.
	 */
	bool restorable = (test_bit(member, lo->fresh) ||
			   (test_bit(member, lo->fresh_back) &&
			    test_bit(member, lo->returning))) &&
		(when == RK_LOST_AT_START ||
		 (when == RK_LOST_FIRST && !atomic_read(&lo->vepoch)));
	unsigned long key = rk_lost_key(msect, member);
	void *old;

	/* the intent log may name a stripe of a row nothing was written to, or
	 * of a row no snapshot or origin holds: nothing is lost there
	 * (raidkm_lost_init) */
	if (when == RK_LOST_AT_START &&
	    test_bit(div_u64(msect, conf->chunk_sectors), lo->whole))
		return 0;
	/* reserve the slot first: row checks run side by side */
	if (!atomic_long_add_unless(&lo->count, 1, RK_LOST_MAX))
		return xa_load(&lo->map, key) ? 0 : -ENOSPC;
	/* an entry there already stays: FINAL must not become restorable */
	old = xa_cmpxchg(&lo->map, key, NULL,
			 xa_mk_value(restorable ? RK_LOST_RESTORABLE :
				     RK_LOST_FINAL), GFP_NOIO);
	if (xa_is_err(old) || old)
		atomic_long_dec(&lo->count);	/* failed, or already listed */
	if (xa_is_err(old))
		return xa_err(old);
	if (old)
		return 0;
	/* not from the list on disk: lost by the crash this start is after.
	 * A carried one is not: its stripe is right as it is, the block in it
	 * is not the data (raidkm_lost_unlist_new must leave it) */
	if (when != RK_LOST_CARRIED) {
		xa_set_mark(&lo->map, key, RK_LOST_NEW);
		atomic64_inc(&lo->torn_blocks);
	}
	return 1;
}

/* no entry of @slot may be restored any more, and its member's drop at the
 * next crash is a new one */
static void rk_lost_slot_final(struct raidkm_lost *lo, int slot)
{
	unsigned long key;
	void *v;

	xa_for_each(&lo->map, key, v)
		if ((key & 0xff) == slot &&
		    xa_to_value(v) == RK_LOST_RESTORABLE)
			xa_cmpxchg(&lo->map, key, v,
				   xa_mk_value(RK_LOST_FINAL), GFP_NOIO);
	clear_bit(slot, lo->fresh);
	clear_bit(slot, lo->fresh_back);
	clear_bit(slot, lo->crash_member);
	lo->cur_events[slot] = 0;
	WRITE_ONCE(lo->dirty, true);
}

/* @slot's member is in sync: what is still listed stays an error, and a
 * later drop starts afresh */
void raidkm_lost_slot_insync(struct r5conf *conf, int slot)
{
	struct raidkm_lost *lo = conf->lost;

	if (!lo || slot < 0 || slot >= RK_LOST_MAXDISKS)
		return;
	rk_lost_slot_final(lo, slot);
	mod_delayed_work(system_wq, &lo->lazy, 0);
}

/*
 * A disk takes @slot (its recovery not begun).  @back = the old member with
 * its own data.  Otherwise a new disk: its copies are whatever the recovery
 * writes, so nothing is ever restored from it.  Either way it is behind: if
 * the host crashes before it is in sync it is not a member that dropped out
 * with the crash.  On disk before its recovery starts.
 */
int raidkm_lost_slot_added(struct r5conf *conf, int slot, bool back)
{
	struct raidkm_lost *lo = conf->lost;

	if (!lo || slot < 0 || slot >= RK_LOST_MAXDISKS)
		return 0;
	if (!back)
		rk_lost_slot_final(lo, slot);
	if (back && test_bit(slot, lo->fresh))
		set_bit(slot, lo->fresh_back);
	else
		clear_bit(slot, lo->fresh_back);
	if (!lo->cur_events[slot])
		lo->cur_events[slot] = RK_LOST_BEHIND;
	clear_bit(slot, lo->fresh);
	return raidkm_lost_save(conf);
}

/*
 * Recovery put the stripe at @msect right.  That takes back what this start
 * listed for it -- not a block on the list before: an earlier crash lost
 * that one, and the stripe since agrees with whatever it decodes to (a
 * settle, a resync or a reconstruct-write made it so).
 */
void raidkm_lost_unlist_new(struct r5conf *conf, sector_t msect,
			    unsigned int sectors, int member)
{
	struct raidkm_lost *lo = conf->lost;
	sector_t s;

	if (!lo || !atomic_long_read(&lo->count))
		return;
	for (s = msect & ~7ULL; s < msect + sectors; s += 8)
		if (xa_get_mark(&lo->map, rk_lost_key(s, member), RK_LOST_NEW))
			raidkm_lost_clear(conf, s, 8, member);
}

/*
 * [msect, msect + sectors) of @member was written whole and the write is
 * complete: its blocks read correctly again.  Saved lazily -- an entry that
 * survives a crash only costs a read error on a good block.
 */
void raidkm_lost_clear(struct r5conf *conf, sector_t msect,
		       unsigned int sectors, int member)
{
	struct raidkm_lost *lo = conf->lost;
	sector_t s;
	bool any = false;

	if (!lo || !atomic_long_read(&lo->count))
		return;
	for (s = msect & ~7ULL; s + 8 <= msect + sectors; s += 8) {
		if (xa_erase(&lo->map, rk_lost_key(s, member))) {
			atomic_long_dec(&lo->count);
			atomic64_inc(&lo->cleared);
			any = true;
		}
	}
	if (any) {
		WRITE_ONCE(lo->dirty, true);
		queue_delayed_work(system_wq, &lo->lazy, RK_LOST_LAZY_DELAY);
	}
}

/* any entry in member row @row (all members) */
bool raidkm_lost_row_has(struct r5conf *conf, u64 row)
{
	struct raidkm_lost *lo = conf->lost;
	unsigned long first, last;

	if (!lo || !atomic_long_read(&lo->count))
		return false;
	first = rk_lost_key((sector_t)row * conf->chunk_sectors, 0);
	last = rk_lost_key((sector_t)(row + 1) * conf->chunk_sectors, 0) - 1;
	return xa_find(&lo->map, &first, last, XA_PRESENT) != NULL;
}

/* ---- native snapshots (raid_km-snap.c) ---- */

/*
 * The 4 KiB blocks of array sectors [s, s + nblk * 8) that are listed, as bits
 * of @map.  Physical sectors, as every entry: a snapshot shares a row with
 * the origin, or has its own, and each is listed once.
 */
unsigned int raidkm_lost_blocks(struct r5conf *conf, sector_t s,
				unsigned int nblk, unsigned long *map)
{
	unsigned int i, n = 0;
	sector_t ms;
	int dd;

	bitmap_zero(map, nblk);
	for (i = 0; i < nblk; i++) {
		ms = raid5_compute_sector(conf, s + (sector_t)i * 8, 0, &dd, NULL);
		if (raidkm_lost_has(conf, ms & ~7ULL, dd)) {
			__set_bit(i, map);
			n++;
		}
	}
	return n;
}

/*
 * A copy-on-write copied a row with listed blocks (@map): the copy, at array
 * sector @s, holds zeroes there.  List them, on disk before this returns 0:
 * the caller makes the copy the origin's only after that.  Never restorable:
 * the member that may come back has the old row's block, not this one.
 */
int raidkm_lost_carry(struct r5conf *conf, sector_t s, unsigned int nblk,
		      const unsigned long *map)
{
	unsigned int i;
	sector_t ms;
	int dd, ret;

	for_each_set_bit(i, map, nblk) {
		ms = raid5_compute_sector(conf, s + (sector_t)i * 8, 0, &dd, NULL);
		ret = raidkm_lost_add(conf, ms & ~7ULL, dd, RK_LOST_CARRIED);
		if (ret < 0)
			return ret;
	}
	return raidkm_lost_save(conf);
}

/*
 * Row @row belongs to neither the origin nor a snapshot (on disk: the record
 * that says so is durable) and is unwritten in the row map: nothing in it can
 * be lost, and its next use writes it whole, by reconstruct-writes.  Its
 * entries go, and it need not be checked -- unless a check of it runs right
 * now: that one may still list a block, so the row stays unchecked and the
 * next write waits for it as any does, then takes the entries off.
 *
 * True when it had entries.  They are still on disk then, and one of them
 * could bring an old block back over what is written to the row next: the
 * caller saves the list before the row can be used again.
 */
bool raidkm_lost_row_freed(struct r5conf *conf, u64 row)
{
	struct raidkm_lost *lo = conf->lost;
	unsigned long key, last;
	bool any = false;
	struct mutex *l;
	void *v;

	if (!lo || row >= lo->nrows)
		return false;
	if (raidkm_lost_row_has(conf, row)) {
		key = rk_lost_key((sector_t)row * conf->chunk_sectors, 0);
		last = rk_lost_key((sector_t)(row + 1) * conf->chunk_sectors, 0) - 1;
		xa_for_each_range(&lo->map, key, v, key, last)
			if (xa_erase(&lo->map, key)) {
				atomic_long_dec(&lo->count);
				atomic64_inc(&lo->cleared);
				any = true;
			}
	}
	l = &lo->vlock[row & (RK_LOST_VLOCKS - 1)];
	if (!mutex_trylock(l))
		return any;
	down_read(&lo->vsem);
	set_bit(row, lo->whole);
	set_bit(row, lo->verified);
	up_read(&lo->vsem);
	mutex_unlock(l);
	return any;
}

/*
 * raidkm_snap_free(), conf->snap still there: no lazy save may look at it any
 * more.  @unsettled: what the start replayed is not on every member, and the
 * list in memory follows from it (raidkm_snap_lost_init): what is on disk
 * stays, the next start works the rest out again.
 */
void raidkm_lost_snap_gone(struct r5conf *conf, bool unsettled)
{
	struct raidkm_lost *lo = conf->lost;

	if (!lo)
		return;
	cancel_delayed_work_sync(&lo->lazy);
	if (unsettled)
		WRITE_ONCE(lo->dirty, false);
}

/* 0 = not listed, else RK_LOST_RESTORABLE / RK_LOST_FINAL */
int raidkm_lost_get(struct r5conf *conf, sector_t msect, int member)
{
	struct raidkm_lost *lo = conf->lost;
	void *v;

	if (!lo || !atomic_long_read(&lo->count))
		return 0;
	v = xa_load(&lo->map, rk_lost_key(msect, member));
	return v ? xa_to_value(v) : 0;
}

/*
 * A write touches a listed block: the member's own copy is no longer the
 * data, so the block must not be restored from it.  True when the entry
 * changed (the caller saves before the write goes out).
 */
bool raidkm_lost_make_final(struct r5conf *conf, sector_t msect, int member)
{
	struct raidkm_lost *lo = conf->lost;
	unsigned long key = rk_lost_key(msect, member);
	void *old;

	xa_lock(&lo->map);
	old = xa_load(&lo->map, key);
	if (old && xa_to_value(old) == RK_LOST_RESTORABLE) {
		__xa_store(&lo->map, key, xa_mk_value(RK_LOST_FINAL), GFP_ATOMIC);
		WRITE_ONCE(lo->final_pending, true);
		xa_unlock(&lo->map);
		return true;
	}
	xa_unlock(&lo->map);
	return false;
}

/* a member came back with its data (@back), or a new disk took the slot */
void raidkm_lost_note_returning(struct r5conf *conf, int member, bool back)
{
	struct raidkm_lost *lo = conf->lost;

	if (!lo || member < 0 || member >= RK_LOST_MAXDISKS)
		return;
	if (back) {
		set_bit(member, lo->returning);
	} else {
		clear_bit(member, lo->returning);
		clear_bit(member, lo->fresh_back);
	}
}

bool raidkm_lost_restoring(struct r5conf *conf)
{
	struct raidkm_lost *lo = conf->lost;

	/* a restore writes parity: never on a read-only array */
	return lo && atomic_long_read(&lo->count) &&
	       !READ_ONCE(conf->mddev->ro) &&
	       !bitmap_empty(lo->returning, RK_LOST_MAXDISKS);
}

/* @rdev, back in @slot, dropped out with the crash its entries came from */
bool raidkm_lost_member_current(struct r5conf *conf, struct md_rdev *rdev,
				int slot)
{
	struct raidkm_lost *lo = conf->lost;

	/* the same device back in its slot for a bitmap re-add (md's own
	 * test), and that slot's member dropped out with the crash: active in
	 * the survivors' superblocks at the dirty start (cur_events set) */
	return lo && slot >= 0 && slot < RK_LOST_MAXDISKS &&
	       rdev->saved_raid_disk == slot && lo->cur_events[slot] &&
	       lo->cur_events[slot] != RK_LOST_BEHIND;
}

/*
 * While a full-list give-up holds (room_gaveup), the one member raid5_add_disk
 * takes: the current member that dropped out with this start's crash
 * (crash_member: also when it left again after an earlier add) -- or, once
 * the give-up came from disk (a restart empties it), any current member
 * back in its slot.
 */
bool raidkm_lost_member_may_return(struct r5conf *conf, struct md_rdev *rdev,
				   int slot)
{
	return raidkm_lost_member_current(conf, rdev, slot) &&
	       (test_bit(slot, conf->lost->crash_member) ||
		READ_ONCE(conf->lost->gaveup_loaded));
}

/* @slot is missing at a dirty start: its copy is current as of now */
void raidkm_lost_note_missing(struct r5conf *conf, int slot)
{
	struct raidkm_lost *lo = conf->lost;

	if (lo && slot >= 0 && slot < RK_LOST_MAXDISKS &&
	    !lo->cur_events[slot]) {
		/* not recorded at an earlier dirty start: it dropped out
		 * with this crash, no write was made without it */
		__set_bit(slot, lo->fresh);
		__set_bit(slot, lo->crash_member);
		lo->cur_events[slot] = conf->mddev->events;
	}
}

/* a restorable entry of a returning member in member row @row */
bool raidkm_lost_row_restorable(struct r5conf *conf, u64 row)
{
	struct raidkm_lost *lo = conf->lost;
	unsigned long key, last;
	void *v;

	if (!raidkm_lost_restoring(conf))
		return false;
	key = rk_lost_key((sector_t)row * conf->chunk_sectors, 0);
	last = rk_lost_key((sector_t)(row + 1) * conf->chunk_sectors, 0) - 1;
	xa_for_each_range(&lo->map, key, v, key, last)
		if (xa_to_value(v) == RK_LOST_RESTORABLE &&
		    test_bit(key & 0xff, lo->returning))
			return true;
	return false;
}

/* a member joined: give it the list (lazily) */
void raidkm_lost_note_member_added(struct r5conf *conf)
{
	struct raidkm_lost *lo = conf->lost;

	if (!lo || !lo->gen)
		return;
	WRITE_ONCE(lo->dirty, true);
	queue_delayed_work(system_wq, &lo->lazy, RK_LOST_LAZY_DELAY);
}

/* ---- life cycle ------------------------------------------------------ */

/*
 * A row the row map has as unwritten at the start holds no half-written
 * stripe: U -> N/W is on every member before the first write of the row goes
 * out (raid_km_rowmap.h).  Its parity was never computed, so a check would
 * take whatever the members held before the create for torn stripes and list
 * it: reads of blocks nobody wrote fail, and the list fills.  Found whole,
 * for the life of the conf: what is written to the row from now on is a
 * reconstruct-write of this start, and only a crash tears a stripe.  So this
 * is the state at the start, not at the check -- by then a write may have
 * made the row N, on a dirty array that had every member (nothing is checked
 * there) until one failed.  A row with blocks on the list stays as it is.
 */
static void rk_lost_mark_unwritten(struct raidkm_lost *lo)
{
	struct r5conf *conf = lo->conf;
	u64 r;

	if (!conf->rowmap)
		return;
	for (r = 0; r < lo->nrows; r++) {
		if (!(r & 0xffff))
			cond_resched();
		if (!raidkm_rowmap_unwritten(conf, r) ||
		    raidkm_lost_row_has(conf, r) || test_bit(r, lo->whole))
			continue;
		__set_bit(r, lo->whole);
		__set_bit(r, lo->verified);
		lo->rows_unwritten++;
	}
}

int raidkm_lost_init(struct r5conf *conf)
{
	struct mddev *mddev = conf->mddev;
	struct raidkm_lost *lo;
	struct md_rdev *rdev;
	int i, ret;

	if (conf->dcl || raid5_has_log(conf) || raid5_has_ppl(conf) ||
	    mddev->reshape_position != MaxSector) {
		pr_err("md/raid:%s: lost list: not supported with a declustered layout, a journal/PPL or a reshape\n",
		       mdname(mddev));
		return -EINVAL;
	}
	lo = kzalloc(sizeof(*lo), GFP_KERNEL);
	if (!lo)
		return -ENOMEM;
	lo->conf = conf;
	xa_init(&lo->map);
	xa_init(&lo->spans);
	mutex_init(&lo->save_mutex);
	for (i = 0; i < RK_LOST_VLOCKS; i++)
		mutex_init(&lo->vlock[i]);
	INIT_DELAYED_WORK(&lo->lazy, rk_lost_lazy_fn);
	init_rwsem(&lo->vsem);
	INIT_WORK(&lo->vclear, rk_lost_vclear_fn);
	lo->region = raidkm_lost_start(conf);
	lo->id = crc32c(0, mddev->uuid, sizeof(mddev->uuid));
	lo->nrows = div_u64(mddev->dev_sectors, conf->chunk_sectors);
	lo->dirty_cp = lo->pass_start = MaxSector;

	rdev_for_each(rdev, mddev) {
		if (rdev->raid_disk < 0 || !rdev->bdev)
			continue;
		if (rdev->sb_start > rdev->data_offset ||
		    bdev_nr_sectors(rdev->bdev) <
		    rdev->data_offset + lo->region + RK_LOST_SECTORS) {
			pr_err("md/raid:%s: lost list: %pg has no room for it after the data (metadata 1.1/1.2 and the mdadm --lost-list reserve are needed)\n",
			       mdname(mddev), rdev->bdev);
			ret = -EINVAL;
			goto fail;
		}
	}
	lo->bounce = alloc_page(GFP_KERNEL);
	lo->verified = rk_bitmap_zalloc(lo->nrows);
	lo->whole = rk_bitmap_zalloc(lo->nrows);
	lo->span_longs = BITS_TO_LONGS(conf->chunk_sectors >> 3);
	lo->wq = alloc_workqueue("raidkm_lost", WQ_MEM_RECLAIM | WQ_UNBOUND, 0);
	lo->dwq = alloc_workqueue("raidkm_lostd", WQ_MEM_RECLAIM | WQ_UNBOUND, 0);
	if (!lo->bounce || !lo->verified || !lo->whole || !lo->wq || !lo->dwq) {
		ret = -ENOMEM;
		goto fail;
	}
	conf->lost = lo;
	ret = rk_lost_load(lo);
	if (ret) {
		conf->lost = NULL;
		goto fail;
	}
	raidkm_snap_lost_init(conf);	/* rows no snapshot or origin holds */
	rk_lost_mark_unwritten(lo);
	return 0;
fail:
	if (lo->dwq)
		destroy_workqueue(lo->dwq);
	if (lo->wq)
		destroy_workqueue(lo->wq);
	if (lo->bounce)
		__free_page(lo->bounce);
	rk_bitmap_free(lo->verified);
	rk_bitmap_free(lo->whole);
	xa_destroy(&lo->map);
	kfree(lo);
	return ret;
}

void raidkm_lost_free(struct r5conf *conf)
{
	struct raidkm_lost *lo = conf->lost;

	if (!lo)
		return;
	cancel_delayed_work_sync(&lo->lazy);
	cancel_work_sync(&lo->vclear);
	if (lo->dirty)
		raidkm_lost_save(conf);
	/* deferred bios first: they may queue row checks */
	destroy_workqueue(lo->dwq);
	conf->lost = NULL;
	destroy_workqueue(lo->wq);
	{
		unsigned long key;
		void *v;

		xa_for_each(&lo->spans, key, v)
			kfree(v);
		xa_destroy(&lo->spans);
	}
	xa_destroy(&lo->map);
	__free_page(lo->bounce);
	rk_bitmap_free(lo->verified);
	rk_bitmap_free(lo->whole);
	kfree(lo->gen_matrix);
	kfree(lo);
}

/* ---- sysfs ----------------------------------------------------------- */

ssize_t raidkm_lost_show(struct r5conf *conf, char *page)
{
	struct raidkm_lost *lo = conf->lost;
	struct mddev *mddev = conf->mddev;

	ssize_t n;
	int i;

	if (!lo)
		return sprintf(page, "off\n");
	n = sprintf(page,
		       "count %ld\nmax %d\ngeneration %llu\nregion %llu\n"
		       "checking %d\nrows_verified %lld\nrows_unverifiable %lld\n"
		       "torn_blocks %lld\neio_reads %lld\ncleared %lld\n"
		       "saves %lld\nsave_errors %lld\nrestored %lld\n"
		       "restore_skipped %lld\ndirty_cp %lld\nparked %lld\n"
		       "rows_unwritten %llu\n",
		       atomic_long_read(&lo->count), RK_LOST_MAX, lo->gen,
		       (unsigned long long)lo->region,
		       mddev->degraded &&
		       min(mddev->recovery_cp, lo->dirty_cp) != MaxSector,
		       atomic64_read(&lo->rows_verified),
		       atomic64_read(&lo->rows_unverifiable),
		       atomic64_read(&lo->torn_blocks),
		       atomic64_read(&lo->eio_reads),
		       atomic64_read(&lo->cleared),
		       atomic64_read(&lo->saves),
		       atomic64_read(&lo->save_errors),
		       atomic64_read(&lo->restored),
		       atomic64_read(&lo->restore_skipped),
		       lo->dirty_cp == MaxSector ? -1LL : (long long)lo->dirty_cp,
		       atomic64_read(&lo->parked), lo->rows_unwritten);
	/* members whose copy is current as of an event count, and those back
	 * to restore from */
	for (i = 0; i < RK_LOST_MAXDISKS && n < PAGE_SIZE - 64; i++)
		if (lo->cur_events[i] || test_bit(i, lo->returning))
			n += sprintf(page + n, "member %d events %llu%s\n", i,
				     lo->cur_events[i],
				     test_bit(i, lo->returning) ? " returning" : "");
	return n;
}

/* "member msect" per line, as many as fit in a page */
ssize_t raidkm_lost_list_show(struct r5conf *conf, char *page)
{
	struct raidkm_lost *lo = conf->lost;
	unsigned long key;
	ssize_t n = 0;
	void *v;

	if (!lo)
		return 0;
	xa_for_each(&lo->map, key, v) {
		if (n > PAGE_SIZE - 48)
			break;
		n += sprintf(page + n, "%lu %lu%s\n", key & 0xff,
			     rk_lost_key_msect(key),
			     xa_to_value(v) == RK_LOST_FINAL ? " final" : "");
	}
	return n;
}
