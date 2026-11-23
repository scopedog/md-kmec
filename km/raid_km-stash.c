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
	wake_up(&st->wait);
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
	int n = st->conf->raid_disks, m = st->conf->m, i, j;
	u64 top[RAIDKM_MAX_M + 1] = { 0 };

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

	for (i = 0; i < st->conf->raid_disks; i++) {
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
	int i, n = conf->raid_disks;

	bios = kcalloc(n, sizeof(*bios), GFP_NOIO);
	rdevs = kcalloc(n, sizeof(*rdevs), GFP_NOIO);
	if (!bios || !rdevs) {
		/* one at a time, then */
		for (i = 0; i < n; i++) {
			struct md_rdev *rdev;

			if (!st->ring[i].wc)
				continue;
			rcu_read_lock();
			rdev = rk_stash_rdev(st, i);
			if (rdev)
				atomic_inc(&rdev->nr_pending);
			rcu_read_unlock();
			if (!rdev)
				continue;
			if (blkdev_issue_flush(rdev->bdev))
				md_error(conf->mddev, rdev);
			rdev_dec_pending(rdev, conf->mddev);
		}
		goto out;
	}
	atomic_set(&f.pending, 1);
	init_completion(&f.done);
	for (i = 0; i < n; i++) {
		struct md_rdev *rdev;

		if (!st->ring[i].wc)
			continue;
		rcu_read_lock();
		rdev = rk_stash_rdev(st, i);
		if (rdev)
			atomic_inc(&rdev->nr_pending);
		rcu_read_unlock();
		if (!rdev)
			continue;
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
	for (i = 0; i < n; i++) {
		if (!bios[i])
			continue;
		if (bios[i]->bi_status)
			md_error(conf->mddev, rdevs[i]);
		bio_put(bios[i]);
		rdev_dec_pending(rdevs[i], conf->mddev);
	}
out:
	kfree(bios);
	kfree(rdevs);
}

/* finished stripes whose data may sit in a volatile cache: flush the
 * members, then release them */
static void rk_stash_flush_fn(struct work_struct *work)
{
	struct raidkm_stash *st = container_of(work, struct raidkm_stash,
					       flush_work);
	struct rk_stash_sst *sst, *n;
	unsigned long flags;
	LIST_HEAD(list);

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

		if (left > 0 && list_empty(&st->no_space))
			usleep_range(left, left + 500);
		spin_lock_irqsave(&st->slock, flags);
		list_splice_init(&st->to_flush, &list);
		st->nflush = 0;
		if (list_empty(&list))
			st->flushing = false;
		spin_unlock_irqrestore(&st->slock, flags);
		if (list_empty(&list))
			return;
		rk_stash_flush_members(st);
		st->last_flush = ktime_get();
		atomic64_inc(&st->flushes);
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
	if (io->rdev && !io->failed && io->floor > st->mfloor[io->member]) {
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

		if (atomic_dec_and_test(&sst->io_pending)) {
			struct stripe_head *sh = sst->sh;

			clear_bit(STRIPE_STASHING, &sh->state);
			set_bit(STRIPE_STASHED, &sh->state);
			set_bit(STRIPE_HANDLE, &sh->state);
			raid5_release_stripe(sh);
		}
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

	if (bio->bi_status) {
		io->failed = true;
		md_error(st->conf->mddev, rdev);
	}
	bio_uninit(bio);
	rdev_dec_pending(rdev, st->conf->mddev);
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
	}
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

	list_for_each_entry_safe(io, n, l, sub) {
		list_del_init(&io->sub);
		rk_stash_issue(st, io);
	}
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
 * (rk_stash_lazy_fn, @blks 1).
 */
#define RK_STASH_FLOOR_RESERVE	2
static bool rk_stash_room(struct raidkm_stash *st, struct rk_stash_ring *r,
			  int blks)
{
	u64 head = r->head, tail, p, skip;
	int keep = blks > 1 ? RK_STASH_FLOOR_RESERVE : 0;

	if (r->cur && head == r->cur->pos + r->cur->resv)
		head = r->cur->pos + 1 + r->cur->ndata;
	tail = rk_stash_ring_tail(st, r);
	p = head % RK_STASH_NBLK;
	skip = p + blks > RK_STASH_NBLK ? RK_STASH_NBLK - p : 0;
	return RK_STASH_NBLK - (head - tail) >= skip + blks + keep;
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
			  bool data)
{
	return io->bytes + bytes <= RK_STASH_BLK && io->nsh < RK_STASH_IO_REC &&
	       (!data || io->ndata < RK_STASH_IO_DATA);
}

void raidkm_stash_run(struct r5conf *conf)
{
	struct raidkm_stash *st = conf->stash;
	LIST_HEAD(issue);
	int i;

	/* called after every batch of every md worker: nothing open, no lock */
	if (!st || !atomic_read(&st->nopen))
		return;
	spin_lock(&st->lock);
	for (i = 0; i < conf->raid_disks; i++)
		if (st->ring[i].cur)
			rk_stash_close(st, st->ring[i].cur, &issue);
	spin_unlock(&st->lock);
	rk_stash_issue_list(st, &issue);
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
	struct page *page;
	unsigned int off;
};

/*
 * ops_run_io's log hook.  0: the stripe waits (its stash is being written,
 * or there is no ring room yet); -EAGAIN: go on with the writes.
 */
int raidkm_stash_write_stripe(struct r5conf *conf, struct stripe_head *sh)
{
	struct raidkm_stash *st = conf->stash;
	int disks = sh->disks, m = raidkm_sh_m(sh), k = disks - m;
	struct rk_stash_member *mem;
	struct rk_stash_rec *rec;
	struct rk_stash_sst *sst;
	unsigned int rbytes;
	int i, j, w = 0, nmem = 0, ne = 0, tries;
	bool full;
	u64 row;
	unsigned long flags;
	LIST_HEAD(issue);

	if (test_bit(STRIPE_STASHING, &sh->state) ||
	    test_bit(STRIPE_STASH_WAIT, &sh->state))
		return 0;
	if (sh->stash_st)
		return -EAGAIN;		/* on disk: the writes may go */
	bool odd = test_bit(STRIPE_SYNCING, &sh->state);
	int uw = 0;

	if (sh->batch_head || READ_ONCE(st->pending))
		return -EAGAIN;
	for (i = 0; i < disks; i++) {
		struct r5dev *dev = &sh->dev[i];

		if (is_parity_disk(sh, i) || !test_bit(R5_Wantwrite, &dev->flags))
			continue;
		if (dev->written)
			uw++;
		if (!dev->written || test_bit(R5_Discard, &dev->flags))
			odd = true;	/* not a normal write */
		else
			w++;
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
		if (uw && raidkm_stash_stripe_live(conf, sh->sector))
			goto wait;
		return -EAGAIN;
	}
	if (!w)
		return -EAGAIN;
	for (j = 0; j < m; j++)
		if (!test_bit(R5_Wantwrite,
			      &sh->dev[raidkm_parity_slot(sh, j)].flags) &&
		    test_bit(R5_Insync,
			     &sh->dev[raidkm_parity_slot(sh, j)].flags))
			return -EAGAIN;	/* not a stripe update */
	row = div_u64(sh->sector, conf->chunk_sectors);
	full = w == k;
	{
		/* stash-meta: metadata writes, and partial writes into a
		 * row the map marks (metadata at rest beside them) */
		bool mo = rk_stash_meta_only(st);
		bool other = mo && !rk_stash_writes_meta(conf, sh);
		bool byrow = !full && other && rk_smap_test(st, row);

		if ((full || (other && !byrow)) &&
		    !raidkm_stash_stripe_live(conf, sh->sector))
			return -EAGAIN;
		if (byrow && !raidkm_stash_stripe_live(conf, sh->sector))
			atomic64_inc(&st->map_stashed);
	}

	rbytes = sizeof(*rec) + (w + m) * sizeof(struct rk_stash_ent);
	rec = kzalloc(rbytes, GFP_NOIO);
	sst = kzalloc(struct_size(sst, io, w + m), GFP_NOIO);
	mem = kmalloc_array(w + m, sizeof(*mem), GFP_NOIO);
	if (!rec || !sst || !mem) {
		kfree(rec);
		kfree(sst);
		kfree(mem);
		goto wait;
	}
	rec->sector = cpu_to_le64(sh->sector);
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
			e->old_h = cpu_to_le64(dev->stash_old);
		}
		e->new_h = cpu_to_le64(rk_stash_page_hash(dev->page,
							   dev->offset));
		mem[nmem].member = i;
		mem[nmem].data = !parity;
		mem[nmem].page = dev->page;
		mem[nmem].off = dev->offset;
		nmem++;
	}

	sst->sh = sh;
	INIT_LIST_HEAD(&sst->flush);
	atomic_set(&sst->wpending, nmem);
	/* units for every member it may have to open, before the lock */
	for (tries = 0; ; tries++) {
		int opens = 0;

		if (rk_stash_refill(st, nmem) || tries > 4) {
			kfree(rec);
			kfree(sst);
			kfree(mem);
			goto wait;
		}
		spin_lock(&st->lock);
		/* all or nothing: room on every member it goes to */
		for (i = 0; i < nmem; i++) {
			struct rk_stash_ring *r = &st->ring[mem[i].member];

			if (r->cur && rk_stash_fits(r->cur, rbytes, mem[i].data))
				continue;
			opens++;
			if (!rk_stash_room(st, r, RK_STASH_IO_BLKS)) {
				spin_unlock(&st->lock);
				kfree(rec);
				kfree(sst);
				kfree(mem);
				raidkm_stash_run(conf);
				goto wait;
			}
		}
		if (READ_ONCE(st->npool) >= opens)
			break;
		spin_unlock(&st->lock);
	}
	atomic_set(&sst->io_pending, 1);	/* held until all are added */
	spin_lock_irqsave(&st->slock, flags);
	sst->rseq = st->next_rseq++;
	list_add_tail(&sst->order, &st->unreleased);
	spin_unlock_irqrestore(&st->slock, flags);
	rec->rseq = cpu_to_le64(sst->rseq);
	for (i = 0; i < nmem; i++)
		set_bit(R5_StashRec, &sh->dev[mem[i].member].flags);
	sh->stash_st = sst;
	set_bit(STRIPE_STASHING, &sh->state);
	atomic_inc(&sh->count);

	for (i = 0; i < nmem; i++) {
		struct rk_stash_ring *r = &st->ring[mem[i].member];
		struct rk_stash_io *io = r->cur;
		u8 *dst;

		if (io && !rk_stash_fits(io, rbytes, mem[i].data)) {
			rk_stash_close(st, io, &issue);
			io = NULL;
		}
		if (!io)
			io = rk_stash_open(st, mem[i].member,
					   RK_STASH_IO_BLKS);
		if (WARN_ON_ONCE(!io)) {
			/* the pool ran dry under us: this copy is missing, the
			 * others carry the record */
			continue;
		}
		dst = (u8 *)page_address(io->hdr) + io->bytes;
		memcpy(dst, rec, rbytes);
		/* mark which entry's data this unit carries */
		for (j = 0; j < rec->nent; j++) {
			struct rk_stash_ent *e =
				&((struct rk_stash_rec *)dst)->e[j];

			e->flags &= ~RK_STASH_E_DATA;
			if (mem[i].data && e->member == mem[i].member)
				e->flags |= RK_STASH_E_DATA;
		}
		io->bytes += rbytes;
		io->nrec++;
		if (mem[i].data) {
			io->dpage[io->ndata] = mem[i].page;
			io->doff[io->ndata] = mem[i].off;
			io->ndata++;
		}
		if (sst->rseq > io->max_rseq)
			io->max_rseq = sst->rseq;
		io->sst[io->nsh++] = sst;
		atomic_inc(&io->unreleased);
		sst->io[sst->nio++] = io;
		atomic_inc(&sst->io_pending);
		if (io->ndata == RK_STASH_IO_DATA || io->nsh == RK_STASH_IO_REC)
			rk_stash_close(st, io, &issue);
	}
	spin_unlock(&st->lock);
	/* in the map before any write of this stripe can complete: a later
	 * write to the row sees it */
	rk_stash_live_note(st, sh->sector, row, sst->rseq);
	if (full)
		atomic64_inc(&st->forced);
	atomic64_inc(&st->stripes);
	kfree(rec);
	kfree(mem);
	rk_stash_issue_list(st, &issue);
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
	spin_unlock_irqrestore(&st->slock, flags);
	/* nothing in flight may wake it: try again soon */
	if (!READ_ONCE(st->stopping))
		mod_delayed_work(st->wq, &st->lazy, 1);
	return 0;
}

/* idle: put the floor on disk, so finished records stop being live */
static void rk_stash_lazy_fn(struct work_struct *work)
{
	struct raidkm_stash *st = container_of(to_delayed_work(work),
					       struct raidkm_stash, lazy);
	struct r5conf *conf = st->conf;
	unsigned long idx;
	void *v;
	int i;

	if (READ_ONCE(st->pending))
		return;
	/* a unit opened outside handle_active_stripes() goes out here at
	 * the latest */
	raidkm_stash_run(conf);
	rk_stash_wake_no_space(st);
	if (rk_stash_floor_now(st) > READ_ONCE(st->floor_disk) &&
	    !rk_stash_refill(st, conf->raid_disks)) {
		LIST_HEAD(issue);

		spin_lock(&st->lock);
		for (i = 0; i < conf->raid_disks; i++) {
			struct rk_stash_ring *r = &st->ring[i];

			if (!rk_stash_rdev(st, i) || r->cur)
				continue;
			if (!rk_stash_room(st, r, 1))
				continue;
			/* to every member: a floor counts once m have it */
			if (rk_stash_open(st, i, 1))
				rk_stash_close(st, r->cur, &issue);
		}
		spin_unlock(&st->lock);
		rk_stash_issue_list(st, &issue);
	}
	xa_for_each(&st->live, idx, v)
		if (xa_to_value(v) < READ_ONCE(st->floor_disk))
			xa_cmpxchg(&st->live, idx, v, NULL, 0);
	xa_for_each(&st->live_sh, idx, v)
		if (xa_to_value(v) < READ_ONCE(st->floor_disk))
			xa_cmpxchg(&st->live_sh, idx, v, NULL, 0);
	if (!READ_ONCE(st->stopping) &&
	    (!list_empty(&st->unreleased) || !xa_empty(&st->live) ||
	     !xa_empty(&st->live_sh)))
		queue_delayed_work(st->wq, &st->lazy, RK_STASH_LAZY);
}

void raidkm_stash_quiesce(struct r5conf *conf, int quiesce)
{
	struct raidkm_stash *st = conf->stash;

	if (!st || !quiesce)
		return;
	raidkm_stash_run(conf);
	flush_work(&st->flush_work);
	wait_event_timeout(st->wait, list_empty(&st->unreleased), 30 * HZ);
}

/* ---- recovery ----------------------------------------------------------- */

struct rk_stash_rr {
	u64			rseq;
	sector_t		sector;
	int			pd_idx;
	int			nent;
	struct {
		struct rk_stash_ent	e;
		int			dmember;	/* -1: none */
		u64			dblk;
	} x[];
};

static int rk_stash_rw(struct md_rdev *rdev, sector_t sect, void *buf,
		       size_t bytes, blk_opf_t op)
{
	struct bio *bio;
	size_t off;
	int ret;

	bio = bio_alloc(rdev->bdev, DIV_ROUND_UP(bytes, PAGE_SIZE) + 1, op,
			GFP_NOIO);
	bio->bi_iter.bi_sector = rdev->data_offset + sect;
	for (off = 0; off < bytes; ) {
		void *a = (u8 *)buf + off;
		size_t l = min_t(size_t, bytes - off,
				 PAGE_SIZE - offset_in_page(a));

		__bio_add_page(bio, is_vmalloc_addr(a) ? vmalloc_to_page(a) :
			       virt_to_page(a), l, offset_in_page(a));
		off += l;
	}
	ret = submit_bio_wait(bio);
	bio_put(bio);
	return ret;
}

/* read one member's ring and add its records to @recs */
static int rk_stash_scan_member(struct raidkm_stash *st, struct md_rdev *rdev,
				int member, void *buf, struct xarray *recs,
				u64 *floor, u64 *maxr)
{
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
			unsigned int sz;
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
			key = le64_to_cpu(rec->sector) >> 3;
			rr = xa_load(recs, key);
			if (rr && rr->rseq > rseq)
				goto count_data;
			if (!rr || rr->rseq < rseq) {
				struct rk_stash_rr *nr;

				nr = kmalloc(struct_size(nr, x, rec->nent),
					     GFP_KERNEL);
				if (!nr)
					return -ENOMEM;
				nr->rseq = rseq;
				nr->sector = le64_to_cpu(rec->sector);
				nr->pd_idx = le16_to_cpu(rec->pd_idx);
				nr->nent = rec->nent;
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
				if (!(rec->e[i].flags & RK_STASH_E_DATA))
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
int raidkm_stash_start(struct r5conf *conf)
{
	struct raidkm_stash *st = conf->stash;
	struct mddev *mddev = conf->mddev;
	struct xarray recs;
	struct rk_stash_rr *rr;
	struct rk_stash_fix *fx = NULL;
	unsigned long key;
	u64 floor = 0, maxr = 0;
	void *buf = NULL, **dbuf = NULL;
	int i, ret = 0;
	bool dirty = mddev->recovery_cp != MaxSector;

	if (!st || !READ_ONCE(st->pending))
		return 0;
	mutex_lock(&st->start_mutex);
	if (!st->pending)
		goto out_unlock;
	xa_init(&recs);
	buf = vmalloc(RK_STASH_SECTORS << 9);
	fx = kvzalloc(sizeof(*fx), GFP_KERNEL);
	dbuf = kcalloc(RK_STASH_MAXDISKS, sizeof(*dbuf), GFP_KERNEL);
	if (!buf || !fx || !dbuf) {
		ret = -ENOMEM;
		goto out;
	}
	for (i = 0; i < conf->raid_disks; i++) {
		struct md_rdev *rdev = rk_stash_rdev(st, i);

		if (!rdev)
			continue;
		ret = rk_stash_scan_member(st, rdev, i, buf, &recs, &floor,
					   &maxr);
		if (ret) {
			pr_warn("md/raid:%s: stash: cannot read the ring of %pg (%d); its records are not used\n",
				mdname(mddev), rdev->bdev, ret);
			ret = 0;
		}
	}
	xa_for_each(&recs, key, rr) {
		int r;

		atomic64_inc(&st->rec_found);
		if (!dirty || rr->rseq < floor || stash_test_no_apply) {
			atomic64_inc(&st->rec_ignored);
			continue;
		}
		memset(fx, 0, sizeof(*fx));
		fx->sector = rr->sector;
		fx->pd_idx = rr->pd_idx;
		fx->nent = rr->nent;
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
		r = raidkm_stash_apply(conf, fx);
		if (r == 1)
			atomic64_inc(&st->rec_applied_new);
		else if (r == 2)
			atomic64_inc(&st->rec_applied_old);
		else
			atomic64_inc(&st->rec_unsolved);
		if (r > 0 && conf->lost && atomic_long_read(&conf->lost->count))
			for (i = 0; i < conf->raid_disks; i++)
				raidkm_lost_clear(conf, rr->sector, 8, i);
	}
	if (atomic64_read(&st->rec_found))
		pr_info("md/raid:%s: stash: %lld record(s), floor %llu: %lld put right at the new version, %lld at the old, %lld left to the lost list, %lld done or stale\n",
			mdname(mddev), atomic64_read(&st->rec_found),
			floor, atomic64_read(&st->rec_applied_new),
			atomic64_read(&st->rec_applied_old),
			atomic64_read(&st->rec_unsolved),
			atomic64_read(&st->rec_ignored));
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
	for (i = 0; dbuf && i < RK_STASH_MAXDISKS; i++)
		kfree(dbuf[i]);
	kfree(dbuf);
	kvfree(fx);
	vfree(buf);
out_unlock:
	mutex_unlock(&st->start_mutex);
	return ret;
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
	struct bio_list bl;
	struct bio *bi;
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
	while ((bi = bio_list_pop(&bl))) {
		/* its rows are on disk: it goes on, through md again (its
		 * active_io pin dropped first: a suspend may wait for it) */
		percpu_ref_put(&st->conf->mddev->active_io);
		submit_bio_noacct(bi);
	}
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

/* raid5_add_disk: a new, replacement or re-added member gets every marked
 * block (its own copy may be empty or old) */
void raidkm_stash_note_member_added(struct r5conf *conf)
{
	struct raidkm_stash *st = conf->stash;
	u32 idx;

	if (!st || !st->map_on || READ_ONCE(st->pending))
		return;		/* a start writes the union to every member */
	mutex_lock(&st->map_mutex);
	for (idx = 0; idx < st->map_nblk; idx++)
		if (!bitmap_empty(rk_smap_blk_bits(st, idx), RK_SMAP_BITS))
			set_bit(idx, st->map_dirty);
	mutex_unlock(&st->map_mutex);
	queue_work(st->map_wq, &st->map_work);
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
		rk_smap_mark(st, a, a + n);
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
	INIT_WORK(&st->map_work, rk_smap_work_fn);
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
	st->map_wq = alloc_workqueue("raidkm_smap", WQ_MEM_RECLAIM | WQ_UNBOUND,
				     0);
	if (!st->map || !st->map_seq || !st->map_dirty || !st->map_buf ||
	    !st->map_rdevs || !st->map_wq)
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
	kvfree(st->map);
	kvfree(st->map_seq);
	bitmap_free(st->map_dirty);
	kfree(st->map_buf);
	kfree(st->map_rdevs);
}

/* ---- setup -------------------------------------------------------------- */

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
	xa_init(&st->live_sh);
	init_waitqueue_head(&st->wait);
	atomic_set(&st->inflight, 0);
	INIT_WORK(&st->flush_work, rk_stash_flush_fn);
	INIT_DELAYED_WORK(&st->lazy, rk_stash_lazy_fn);
	st->next_rseq = 1;
	st->pending = true;
	st->meta = !!(mddev->new_layout & RAIDKM_LAYOUT_STASH_META);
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
	 * their records are released.  Members added later count as cached. */
	for (i = 0; i < conf->raid_disks; i++) {
		rdev = conf->disks[i].rdev;
		st->ring[i].wc = !rdev || !rdev->bdev ||
				 bdev_write_cache(rdev->bdev);
	}
	st->wq = alloc_workqueue("raidkm_stash", WQ_MEM_RECLAIM | WQ_UNBOUND, 0);
	if (!st->wq) {
		rk_smap_free(st);
		kfree(st);
		return -ENOMEM;
	}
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
	xa_destroy(&st->live);
	xa_destroy(&st->live_sh);
	rk_smap_free(st);
	conf->stash = NULL;
	kfree(st);
}

ssize_t raidkm_stash_show(struct r5conf *conf, char *page)
{
	struct raidkm_stash *st = conf->stash;

	if (!st)
		return sprintf(page, "off\n");
	return sprintf(page,
		       "scope %s pending %d next_rseq %llu floor_disk %llu stripes %lld forced %lld ios %lld no_space_waits %lld flushes %lld found %lld applied_new %lld applied_old %lld unsolved %lld ignored %lld map %s rpb %u map_bits %lld map_writes %lld map_stashed %lld\n",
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
		       atomic64_read(&st->map_stashed));
}
