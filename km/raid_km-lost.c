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
#include <linux/delay.h>

#include "md.h"
#include "raid_km.h"
#include "raid_km-log.h"
#include "raid_km_rowmap.h"
#include "raid_km_snap.h"
#include "raid_km_lost.h"

#define RK_LOST_LAZY_DELAY	(5 * HZ)
#define RK_LOST_SB_DELAY	(HZ / 10)	/* a superblock write is under way */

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
		if (!old) {
			atomic_long_inc(&lo->count);
			atomic_long_inc(&lo->used);
		}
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

struct rk_lost_io {
	atomic_t		pending;
	struct completion	done;
};

/* one member's part of a save */
struct rk_lost_mio {
	struct md_rdev		*rdev;
	struct bio		bio;
};

static void rk_lost_io_end(struct bio *bio)
{
	struct rk_lost_io *io = bio->bi_private;

	if (atomic_dec_and_test(&io->pending))
		complete(&io->done);
}

/* where sync_page_io() would put it */
static sector_t rk_lost_dev_sector(struct md_rdev *rdev, sector_t s)
{
	struct mddev *mddev = rdev->mddev;

	if (mddev->reshape_position != MaxSector &&
	    mddev->reshape_backwards == (s >= mddev->reshape_position))
		return s + rdev->new_data_offset;
	return s + rdev->data_offset;
}

/*
 * One bio to every member, all at once: @len bytes of @buf to member sector
 * @s, or with @len 0 a cache flush.  A member that fails it is failed.  How
 * many took it; @bad: how many did not.  Under save_mutex, and nothing is
 * allocated: writes wait for a save, also those that are to free memory.
 */
static int rk_lost_to_members(struct raidkm_lost *lo, blk_opf_t op, sector_t s,
			      void *buf, unsigned int len, int *bad)
{
	struct r5conf *conf = lo->conf;
	int i, ok = 0, nv = 0, rd = min(conf->raid_disks, lo->nmio / 2);
	struct rk_lost_io io;
	unsigned int off;

	for (off = 0; off < len; off += PAGE_SIZE, nv++) {
		void *b = buf + off;

		lo->bvec[nv].bv_page = is_vmalloc_addr(b) ?
			vmalloc_to_page(b) : virt_to_page(b);
		lo->bvec[nv].bv_len = min_t(unsigned int, len - off, PAGE_SIZE);
		lo->bvec[nv].bv_offset = 0;
	}
	atomic_set(&io.pending, 1);
	init_completion(&io.done);
	/* replacements, then members: one that takes its slot over meanwhile
	 * (raid5_remove_disk: rdev first) is seen as one or the other */
	for (i = 0; i < rd * 2; i++) {
		struct rk_lost_mio *t = &lo->mio[i];

		if (i == rd)
			smp_rmb();	/* raid5_remove_disk */
		t->rdev = raidkm_rowmap_member(conf, i < rd ? 2 * i + 1 :
							      2 * (i - rd));
		if (!t->rdev)
			continue;
		bio_init(&t->bio, t->rdev->bdev, len ? lo->bvec : NULL,
			 len ? RK_LOST_COPY_PAGES : 0, op);
		if (len) {
			t->bio.bi_iter.bi_sector =
				rk_lost_dev_sector(t->rdev, s);
			t->bio.bi_iter.bi_size = len;
			t->bio.bi_vcnt = nv;
		}
		t->bio.bi_private = &io;
		t->bio.bi_end_io = rk_lost_io_end;
		atomic_inc(&io.pending);
		submit_bio(&t->bio);
	}
	if (atomic_dec_and_test(&io.pending))
		complete(&io.done);
	wait_for_completion_io(&io.done);
	for (i = 0; i < rd * 2; i++) {
		struct rk_lost_mio *t = &lo->mio[i];

		if (!t->rdev)
			continue;
		if (t->bio.bi_status) {
			md_error(conf->mddev, t->rdev);
			if (bad)
				(*bad)++;
		} else {
			ok++;
		}
		bio_uninit(&t->bio);
		rdev_dec_pending(t->rdev, conf->mddev);
	}
	return ok;
}

/* write pages @p.. of copy @c from @buf (page aligned); 0 = no member took it */
static int rk_lost_write(struct raidkm_lost *lo, int c, u32 p, void *buf,
			 unsigned int len)
{
	return rk_lost_to_members(lo, REQ_OP_WRITE | REQ_SYNC | REQ_FUA,
				  rk_lost_copy(lo, c) +
				  (sector_t)p * (RK_LOST_PAGE >> 9), buf, len,
				  NULL);
}

/* raid5_error() has a member Faulty, from @begin until the flag is set that
 * holds writes back until the superblock says so (MD_SB_CHANGE_PENDING) */
void raidkm_lost_failing(struct r5conf *conf, bool begin)
{
	struct raidkm_lost *lo = conf->lost;

	if (!lo)
		return;
	if (begin) {
		atomic_inc(&lo->failing);
		smp_mb__after_atomic();
	} else {
		smp_mb__before_atomic();
		if (atomic_dec_and_test(&lo->failing)) {
			/* md_error() does not, for an array past its limit */
			md_wakeup_thread(conf->mddev->thread);
			wake_up(&conf->mddev->sb_wait);
		}
	}
}

/* a member failed, and the superblock does not say so yet: after a crash it
 * would be back in sync, without what it missed */
static bool rk_lost_sb_behind(struct raidkm_lost *lo)
{
	smp_rmb();		/* after its Faulty was seen (rk_rm_member) */
	if (atomic_read(&lo->failing))
		return true;
	smp_rmb();		/* raidkm_lost_failing */
	return test_bit(MD_SB_CHANGE_PENDING, &lo->conf->mddev->sb_flags);
}

/*
 * A block may leave the list on disk only after its data is there: what a
 * member still holds in its cache is gone with the power, and the block would
 * read as whatever was there before, without an error.  A member that cannot
 * flush is failed; but until the superblock says so, or with more failed than
 * there is parity for, the blocks stay named.  (A member that fails after its
 * flush has the data.)
 */
static bool rk_lost_flush_members(struct raidkm_lost *lo)
{
	int bad = 0;

	return rk_lost_to_members(lo, REQ_OP_WRITE | REQ_PREFLUSH, 0, NULL, 0,
				  &bad) &&
	       !bad && !rk_lost_sb_behind(lo) &&
	       !test_bit(MD_BROKEN, &lo->conf->mddev->flags);
}

/* blocks that were off the list before save @seq began: no list on disk that
 * a start would take names them now */
static void rk_lost_gone_saved(struct raidkm_lost *lo, unsigned long seq)
{
	unsigned long key;
	void *v;

	xa_for_each(&lo->map, key, v)
		if (!rk_lost_listed(v) && xa_to_value(v) / RK_LOST_GONE < seq &&
		    xa_cmpxchg(&lo->map, key, v, NULL, GFP_NOIO) == v) {
			atomic_long_dec(&lo->used);
			smp_mb__after_atomic();	/* raidkm_lost_full() */
			atomic_long_dec(&lo->ngone);
		}
}

static unsigned int lost_test_save_ms;
module_param(lost_test_save_ms, uint, 0644);
MODULE_PARM_DESC(lost_test_save_ms,
		 "TESTING ONLY: a save of the lost list waits so long before its flush, and before its header");

static void rk_lost_set_ent(struct raidkm_lost *lo, u32 n, unsigned long key,
			    void *v)
{
	struct rk_lost_ent *e = (struct rk_lost_ent *)lo->ents + n;

	memset(e, 0, sizeof(*e));
	e->msect = cpu_to_le64(rk_lost_key_msect(key));
	e->member = cpu_to_le32(key & 0xff);
	/* a block that a write put right must not be restored from the member
	 * that missed the write: FINAL */
	e->flags = cpu_to_le32(xa_to_value(v) == RK_LOST_RESTORABLE ? 0 :
			       RK_LOST_F_FINAL);
}

/*
 * Write the whole list as the next generation, to the copy the last save
 * did not use: entries first, then the header, each with FUA, so a crash
 * leaves the previous copy the newest good one.  0 or -errno; on an error
 * the caller must not act as if the list were on disk.
 *
 * Blocks that a write has put right are left out -- unless their data may not
 * be on every member that counts (rk_lost_flush_members): the list goes out
 * all the same, others wait for what is new in it, but names them too.
 * @kept: that happened (or the save failed); they need another save, once the
 * superblock is written.
 */
static int rk_lost_save(struct r5conf *conf, bool *kept)
{
	struct raidkm_lost *lo = conf->lost;
	struct rk_lost_hdr *h;
	unsigned long key;
	void *v;
	unsigned long seq;
	u32 count = 0, ngone = 0, p;
	int c, ret = 0;
	bool drop = true;

	*kept = true;
	/* read-only or auto-read-only (mddev->ro != MD_RDWR): nothing is
	 * written to the members; raidkm_lost_bio() saves before the first
	 * write, raid5_sync_request() before a pass */
	if (READ_ONCE(conf->mddev->ro)) {
		WRITE_ONCE(lo->ro_pending, true);
		return 0;
	}
	/* what the list says may follow from replayed snapshot records */
	if (raidkm_snap_settle(conf)) {
		WRITE_ONCE(lo->save_failed, true);
		return -EIO;
	}
	mutex_lock(&lo->save_mutex);
	WRITE_ONCE(lo->dirty, false);
	WRITE_ONCE(lo->final_pending, false);
	bitmap_zero(lo->returning_scratch, RK_LOST_MAXDISKS);
	xa_lock(&lo->map);	/* what goes off the list now: the next save */
	seq = ++lo->save_seq;
	xa_unlock(&lo->map);
	if (unlikely(lost_test_save_ms))
		msleep(lost_test_save_ms);
	/* the listed ones from the front, the others from the end */
	xa_for_each(&lo->map, key, v) {
		if (WARN_ON_ONCE(count + ngone == RK_LOST_MAX)) {
			ret = -ENOSPC;		/* raidkm_lost_add: never */
			goto out;
		}
		if (rk_lost_listed(v)) {
			__set_bit(key & 0xff, lo->returning_scratch);
			rk_lost_set_ent(lo, count++, key, v);
		} else {
			rk_lost_set_ent(lo, RK_LOST_MAX - ++ngone, key, v);
		}
	}
	/* the writes of all that were off the list when we passed are complete:
	 * the flush is after that.  (What we saw, not lo->ngone: that is
	 * counted a moment after the entry changes.) */
	if (ngone)
		drop = rk_lost_flush_members(lo);
	if (!drop) {
		memmove(lo->ents + (size_t)count * RK_LOST_ENTRY,
			lo->ents + (size_t)(RK_LOST_MAX - ngone) * RK_LOST_ENTRY,
			(size_t)ngone * RK_LOST_ENTRY);
		count += ngone;
	}
	c = (lo->gen + 1) & 1;
	p = round_up(count * RK_LOST_ENTRY, RK_LOST_PAGE);
	memset(lo->ents + (size_t)count * RK_LOST_ENTRY, 0,
	       p - count * RK_LOST_ENTRY);
	if (count && !rk_lost_write(lo, c, 1, lo->ents, p)) {
		ret = -EIO;
		goto out;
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
	h->ecrc = cpu_to_le32(crc32c(0, lo->ents,
				     (size_t)count * RK_LOST_ENTRY));
	h->hcrc = cpu_to_le32(rk_lost_hcrc(h));
	if (unlikely(lost_test_save_ms))
		msleep(lost_test_save_ms);
	if (!rk_lost_write(lo, c, 0, h, RK_LOST_PAGE)) {
		ret = -EIO;
		goto out;
	}
	lo->gen++;
	WRITE_ONCE(lo->ro_pending, false);
	atomic64_inc(&lo->saves);
	if (drop) {
		rk_lost_gone_saved(lo, seq);
		*kept = false;
	} else {
		WRITE_ONCE(lo->dirty, true);
	}
out:
	WRITE_ONCE(lo->save_failed, ret != 0);
	if (ret) {
		WRITE_ONCE(lo->dirty, true);
		WRITE_ONCE(lo->final_pending, true);
		atomic64_inc(&lo->save_errors);
		pr_err_ratelimited("md/raid:%s: lost list: save failed (%d)\n",
				   mdname(conf->mddev), ret);
	}
	mutex_unlock(&lo->save_mutex);
	return ret;
}

int raidkm_lost_save(struct r5conf *conf)
{
	struct raidkm_lost *lo = conf->lost;
	bool kept;
	int ret;

	if (!lo)
		return 0;
	ret = rk_lost_save(conf, &kept);
	/* named still: again once the superblock is written.  Not with the
	 * array failed, that stays */
	if (!ret && kept && raidkm_lost_unsaved_any(lo) &&
	    !test_bit(MD_BROKEN, &conf->mddev->flags))
		mod_delayed_work(system_wq, &lo->lazy, RK_LOST_SB_DELAY);
	return ret;
}

static void rk_lost_lazy_fn(struct work_struct *work)
{
	struct raidkm_lost *lo = container_of(to_delayed_work(work),
					      struct raidkm_lost, lazy);

	struct mddev *mddev = lo->conf->mddev;

	if (!READ_ONCE(lo->dirty) || READ_ONCE(mddev->ro))
		return;
	/* no waiting: a stop cancels us with the array's mutex held, which the
	 * superblock write needs */
	if (rk_lost_sb_behind(lo) && !test_bit(MD_BROKEN, &mddev->flags)) {
		md_wakeup_thread(mddev->thread);
		queue_delayed_work(system_wq, &lo->lazy, RK_LOST_SB_DELAY);
		return;
	}
	raidkm_lost_save(lo->conf);
}

/*
 * The same, and 0 only if no list on disk names a block any more that was off
 * the list when we were called.  That may take the superblock to be written
 * first (a member failed): @wait, in jiffies, is how long.  MAX_SCHEDULE_TIMEOUT
 * only where nobody waits for us with the array's mutex held, which that write
 * needs; never from raid5d, which does it.
 */
int raidkm_lost_save_gone(struct r5conf *conf, long wait)
{
	struct raidkm_lost *lo = conf->lost;
	struct mddev *mddev = conf->mddev;
	unsigned long start = jiffies;
	bool kept;
	int ret;

	if (!lo)
		return 0;
	for (;;) {
		ret = rk_lost_save(conf, &kept);
		if (ret || !kept)
			break;
		ret = -EIO;
		/* another save helps once the superblock is written.  (md may
		 * drop MD_SB_CHANGE_PENDING without a wake-up: look again.) */
		while (rk_lost_sb_behind(lo) && !READ_ONCE(mddev->ro) &&
		       !test_bit(MD_BROKEN, &mddev->flags) &&
		       (wait == MAX_SCHEDULE_TIMEOUT ||
			time_before(jiffies, start + wait))) {
			md_wakeup_thread(mddev->thread);
			wait_event_timeout(mddev->sb_wait,
					   !rk_lost_sb_behind(lo), HZ / 2);
		}
		/* with the array failed an error is what these blocks should
		 * read as; read-only, nothing is written */
		if (test_bit(MD_BROKEN, &mddev->flags) ||
		    READ_ONCE(mddev->ro) ||
		    (wait != MAX_SCHEDULE_TIMEOUT &&
		     !time_before(jiffies, start + wait)))
			break;
	}
	if (ret && !test_bit(MD_BROKEN, &mddev->flags))
		mod_delayed_work(system_wq, &lo->lazy, RK_LOST_SB_DELAY);
	return ret;
}

/* the stripes of raidkm_lost_ack_wait(): one save for all that came meanwhile */
static void rk_lost_ack_fn(struct work_struct *work)
{
	struct raidkm_lost *lo = container_of(work, struct raidkm_lost,
					      ack_work);
	struct stripe_head *sh;
	unsigned int noio;
	LIST_HEAD(done);
	int err;

	spin_lock_irq(&lo->ack_lock);
	list_splice_init(&lo->ack_list, &done);
	spin_unlock_irq(&lo->ack_lock);
	if (list_empty(&done))
		return;
	noio = memalloc_noio_save();
	/* An error is not theirs: their data is on the members.  No member
	 * takes a list any more, or too many failed. */
	err = raidkm_lost_save_gone(lo->conf, MAX_SCHEDULE_TIMEOUT);
	memalloc_noio_restore(noio);
	while (!list_empty(&done)) {
		sh = list_first_entry(&done, struct stripe_head, lost_list);
		if (err)
			set_bit(STRIPE_LOST_NOSAVE, &sh->state);
		list_del_init_careful(&sh->lost_list);	/* after the mark */
		set_bit(STRIPE_HANDLE, &sh->state);
		raid5_release_stripe(sh);
	}
}

/*
 * The writes of @head_sh (and its batch) are complete and about to return: the
 * blocks that they covered leave the list.  True: the list on disk still names
 * one that they wrote to.  After a crash it would read as an error although
 * its write had returned, so the stripe is held, as it is, until a save without
 * the block is done (rk_lost_ack_fn).  No memory for it: the write may be there
 * to free some, and a save that waits for the superblock needs raid5d, our
 * caller, to go on.
 *
 * Looked at again after the save: what it was for is off the list for good
 * then, and a write that completed meanwhile is not covered by it.  @nosave: it
 * failed, and so will the next: no wait, but the blocks still leave the list.
 */
bool raidkm_lost_ack_wait(struct r5conf *conf, struct stripe_head *head_sh,
			  bool nosave)
{
	struct raidkm_lost *lo = conf->lost;
	struct stripe_head *sh = head_sh;
	bool wait = false;
	int i;

	do {
		for (i = sh->disks; i--; ) {
			struct r5dev *hdev = &head_sh->dev[i];
			struct r5dev *dev = &sh->dev[i];
			int member;

			/* as handle_stripe_clean_event() */
			if (!hdev->written || test_bit(R5_LOCKED, &hdev->flags) ||
			    !(test_bit(R5_UPTODATE, &hdev->flags) ||
			      test_bit(R5_Discard, &hdev->flags) ||
			      test_bit(R5_SkipCopy, &hdev->flags)))
				continue;
			member = raidkm_sh_member(conf, sh, i);
			/* a block written whole reads again */
			if (test_and_clear_bit(R5_LostClear, &dev->flags))
				raidkm_lost_clear(conf, sh->sector,
						  RAID5_STRIPE_SECTORS(conf),
						  member);
			wait |= raidkm_lost_unsaved(conf, sh->sector,
						    RAID5_STRIPE_SECTORS(conf),
						    member);
		}
		if (sh->batch_head)
			sh = list_first_entry(&sh->batch_list,
					      struct stripe_head, batch_list);
	} while (sh != head_sh);
	if (!wait || nosave)
		return false;
	atomic_inc(&head_sh->count);	/* until rk_lost_ack_fn() */
	spin_lock_irq(&lo->ack_lock);
	list_add_tail(&head_sh->lost_list, &lo->ack_list);
	spin_unlock_irq(&lo->ack_lock);
	/* not lo->dwq: its bios may all wait for a suspend to end, and that waits
	 * for these */
	queue_work(lo->awq, &lo->ack_work);
	return true;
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

/* no room for another entry, and no save will make any: read-only, or saves
 * fail, or the array has, and then what is off the list stays named
 * (rk_lost_flush_members) */
bool raidkm_lost_full(struct r5conf *conf)
{
	struct raidkm_lost *lo = conf->lost;

	if (raidkm_lost_unsaved_any(lo) && !READ_ONCE(lo->save_failed) &&
	    !READ_ONCE(conf->mddev->ro) &&
	    !test_bit(MD_BROKEN, &conf->mddev->flags))
		return false;
	/* the save that left nothing has given its room back before
	 * (rk_lost_gone_saved) */
	smp_rmb();
	return atomic_long_read(&lo->used) >= RK_LOST_MAX;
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
	return rk_lost_listed(xa_load(&lo->map, rk_lost_key(msect, member)));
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
 * 1 = added, 0 = it was listed already, or -errno: -ENOSPC, the list is full;
 * -EAGAIN, there is room after raidkm_lost_save_gone().  In memory only.  A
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
	bool slot, again = false;
	void *old, *cur;

	/* the intent log may name a stripe of a row nothing was written to, or
	 * of a row no snapshot or origin holds: nothing is lost there
	 * (raidkm_lost_init) */
	if (when == RK_LOST_AT_START &&
	    test_bit(div_u64(msect, conf->chunk_sectors), lo->whole))
		return 0;
retry:
	/* reserve the slot first: row checks run side by side */
	slot = atomic_long_add_unless(&lo->used, 1, RK_LOST_MAX);
	atomic_long_inc(&lo->count);	/* before the entry: readers look here */
	/* an entry there already stays: FINAL must not become restorable.  One
	 * that a write put right (RK_LOST_GONE) is lost again */
	old = xa_load(&lo->map, key);
	do {
		cur = old;
		if (rk_lost_listed(cur))
			break;
		if (!cur && !slot) {
			atomic_long_dec(&lo->count);
			if (raidkm_lost_full(conf))
				return -ENOSPC;
			/* blocks off the list take room until it is saved */
			if (again)
				return -EAGAIN;
			again = true;
			raidkm_lost_save(conf);
			goto retry;
		}
		old = xa_cmpxchg(&lo->map, key, cur,
				 xa_mk_value(restorable && !cur ?
					     RK_LOST_RESTORABLE :
					     RK_LOST_FINAL), GFP_NOIO);
	} while (old != cur && !xa_is_err(old));
	if (slot && (xa_is_err(old) || cur))
		atomic_long_dec(&lo->used);	/* failed, or it had one */
	if (xa_is_err(old) || rk_lost_listed(cur))
		atomic_long_dec(&lo->count);	/* failed, or already listed */
	if (xa_is_err(old))
		return xa_err(old);
	if (rk_lost_listed(cur))
		return 0;
	if (cur)
		atomic_long_dec(&lo->ngone);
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
 * Take a block off the list; it stays in the map as RK_LOST_GONE while the
 * list on disk names it.  No memory needed: the slot is there.
 */
static bool rk_lost_put_gone(struct raidkm_lost *lo, unsigned long key)
{
	bool listed;

	xa_lock(&lo->map);
	listed = rk_lost_listed(xa_load(&lo->map, key));
	if (listed) {
		/* save_seq with the lock: a save sees the block gone, or its
		 * number is above ours */
		__xa_store(&lo->map, key,
			   xa_mk_value(lo->save_seq * RK_LOST_GONE), GFP_ATOMIC);
		__xa_clear_mark(&lo->map, key, RK_LOST_NEW);
		atomic_long_inc(&lo->ngone);
		smp_mb__after_atomic();	/* never in neither: raidkm_lost_busy */
		atomic_long_dec(&lo->count);
		atomic64_inc(&lo->cleared);
	}
	xa_unlock(&lo->map);
	return listed;
}

/*
 * [msect, msect + sectors) of @member was written whole and the write is
 * complete: its blocks read correctly again.  The write, and others to these
 * blocks, must not return before the list is saved (raidkm_lost_ack_wait): a
 * crash would leave a read error on a good block.  Without such a write (what
 * recovery put right) the lazy save is enough.
 */
void raidkm_lost_clear(struct r5conf *conf, sector_t msect,
		       unsigned int sectors, int member)
{
	struct raidkm_lost *lo = conf->lost;
	sector_t s;
	bool any = false;

	if (!lo || !atomic_long_read(&lo->count))
		return;
	for (s = msect & ~7ULL; s + 8 <= msect + sectors; s += 8)
		any |= rk_lost_put_gone(lo, rk_lost_key(s, member));
	if (any) {
		WRITE_ONCE(lo->dirty, true);
		queue_delayed_work(system_wq, &lo->lazy, RK_LOST_LAZY_DELAY);
	}
}

/* does the list on disk still name a block that a write has put right? */
bool raidkm_lost_unsaved(struct r5conf *conf, sector_t msect,
			 unsigned int sectors, int member)
{
	struct raidkm_lost *lo = conf->lost;
	sector_t s;
	void *v;

	if (!lo || !raidkm_lost_unsaved_any(lo))
		return false;
	for (s = msect & ~7ULL; s < msect + sectors; s += 8) {
		v = xa_load(&lo->map, rk_lost_key(s, member));
		if (v && !rk_lost_listed(v))
			return true;
	}
	return false;
}

/*
 * any entry in member row @row (all members), or a block that is off the list
 * but not saved so: the stripe path makes a write wait for that
 */
bool raidkm_lost_row_has(struct r5conf *conf, u64 row)
{
	struct raidkm_lost *lo = conf->lost;
	unsigned long last, key;

	if (!lo || !raidkm_lost_busy(lo))
		return false;
	key = rk_lost_key((sector_t)row * conf->chunk_sectors, 0);
	last = rk_lost_key((sector_t)(row + 1) * conf->chunk_sectors, 0) - 1;
	return xa_find(&lo->map, &key, last, XA_PRESENT);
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
 * raidkm_lost_add(), for those who cannot come back later: waits for the save
 * that makes room.  -EAGAIN if it does not come: a member failed and the
 * superblock cannot be written, as in raid5_run(), under the array's mutex.
 * The start is refused then, as with a full list.
 */
int raidkm_lost_add_wait(struct r5conf *conf, sector_t msect, int member,
			 enum rk_lost_when when)
{
	int ret;

	do {
		ret = raidkm_lost_add(conf, msect, member, when);
	} while (ret == -EAGAIN &&
		 !raidkm_lost_save_gone(conf, RK_LOST_SB_WAIT));
	return ret;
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
		ret = raidkm_lost_add_wait(conf, ms & ~7ULL, dd,
					   RK_LOST_CARRIED);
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
		xa_for_each_range(&lo->map, key, v, key, last) {
			rk_lost_put_gone(lo, key);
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
	return rk_lost_listed(v) ? xa_to_value(v) : 0;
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
	lo->save_seq = 1;	/* RK_LOST_GONE * it: above the other values */
	spin_lock_init(&lo->ack_lock);
	INIT_LIST_HEAD(&lo->ack_list);
	INIT_WORK(&lo->ack_work, rk_lost_ack_fn);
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
	lo->awq = alloc_workqueue("raidkm_losta", WQ_MEM_RECLAIM | WQ_UNBOUND, 0);
	lo->ents = vzalloc((size_t)RK_LOST_MAX * RK_LOST_ENTRY);
	lo->nmio = conf->raid_disks * 2;
	lo->mio = kvcalloc(lo->nmio, sizeof(*lo->mio), GFP_KERNEL);
	lo->bvec = kcalloc(RK_LOST_COPY_PAGES, sizeof(*lo->bvec), GFP_KERNEL);
	if (!lo->bounce || !lo->verified || !lo->whole || !lo->wq ||
	    !lo->dwq || !lo->awq || !lo->ents || !lo->mio || !lo->bvec) {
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
	/* they hold nothing, and the list is saved before the first write
	 * (ro_pending): their entries need not take room until then */
	rk_lost_gone_saved(lo, ULONG_MAX);
	rk_lost_mark_unwritten(lo);
	return 0;
fail:
	if (lo->awq)
		destroy_workqueue(lo->awq);
	if (lo->dwq)
		destroy_workqueue(lo->dwq);
	if (lo->wq)
		destroy_workqueue(lo->wq);
	if (lo->bounce)
		__free_page(lo->bounce);
	rk_bitmap_free(lo->verified);
	rk_bitmap_free(lo->whole);
	xa_destroy(&lo->map);
	vfree(lo->ents);
	kvfree(lo->mio);
	kfree(lo->bvec);
	kfree(lo);
	return ret;
}

void raidkm_lost_free(struct r5conf *conf)
{
	struct raidkm_lost *lo = conf->lost;

	if (!lo)
		return;
	destroy_workqueue(lo->awq);	/* may queue ->lazy */
	cancel_delayed_work_sync(&lo->lazy);
	cancel_work_sync(&lo->vclear);
	if (lo->dirty) {
		raidkm_lost_save(conf);
		cancel_delayed_work_sync(&lo->lazy);	/* it may want another */
	}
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
	vfree(lo->ents);
	kvfree(lo->mio);
	kfree(lo->bvec);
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
		if (!rk_lost_listed(v))
			continue;
		if (n > PAGE_SIZE - 48)
			break;
		n += sprintf(page + n, "%lu %lu%s\n", key & 0xff,
			     rk_lost_key_msect(key),
			     xa_to_value(v) == RK_LOST_FINAL ? " final" : "");
	}
	return n;
}
