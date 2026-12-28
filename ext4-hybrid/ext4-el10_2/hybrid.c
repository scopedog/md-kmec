// SPDX-License-Identifier: GPL-2.0
/*
 * PROTOTYPE: small direct writes on a parity array that stashes partial
 * stripes (--lost-list=stash).  Per write, one of two ways:
 *
 *  copy-on-write: writes that come together fill whole stripes in free space,
 *	padded with zeroes; md writes a whole stripe with no read and no stash
 *	record.  Then each write has its own transaction: mark the new blocks used,
 *	switch the extents, free the old blocks.  A stripe is never added to here.
 *	The padding goes back to the allocator once the batch is on disk: a later
 *	write into it is a partial stripe, and md stashes that.
 *  in place: the old blocks are overwritten, md stashes the partial stripes.  It keeps no
 *	record of a whole stripe, so none may be overwritten whole: see hyb_hold.
 *
 * New data (holes, preallocated blocks, past the end of the file) goes the first way
 * too, with nothing to free; when no stripe is free it takes any free blocks, md
 * stashes, and the same transaction maps them and sets the file size.  All that is
 * under i_data_sem, so i_rwsem is held shared: whoever sets the size of a file has to
 * call ext4_hyb_size_wait() first.
 *
 * "No space" is never said here: a write that finds none, for its data or for the
 * tree, has changed nothing and starts again the usual way (hyb_usual_work()).
 *
 * The choice is about speed only: whatever is decided, md protects the stripe.
 * It goes by the free space (and by the padding: hyb_pad_pct, % of the data; the
 * default allows any).  Nobody waits for a timer
 * or for a new writer, only for small writes that are already on their way.
 *
 * Freed blocks: a direct read or an in-place write that looked its blocks up
 * before they were freed may still be in flight after the commit.  Each such I/O
 * is an SRCU reader from the lookup to the end of the I/O; freed blocks reach the
 * allocator after the commit AND a grace period.
 *
 * Limits: direct I/O only (cached writes go the usual way); a direct I/O whose
 * user memory never gets paged in (userfaultfd, a dead FUSE server) holds up the
 * freed blocks, the unmount, and in rare cases writes into the same stripes: iomap_dio_rw() faults inside the SRCU section, a
 * real version has to pin or fault in first; one filesystem at a time, the first
 * one whose stripe width is hyb_nd chunks, until its unmount; chunk = 32 blocks;
 * a row (nd chunks) must divide a block group and row 0 = block 0; no
 * compaction; the search for free stripes walks the groups one by one; no
 * fast_commit, no encryption; close to full, a write may wait for a commit and a
 * grace period until freed blocks are back.
 */
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/cred.h>
#include <linux/delay.h>
#include <linux/hash.h>
#include <linux/iomap.h>
#include <linux/module.h>
#include <linux/pagemap.h>
#include <linux/pagevec.h>
#include <linux/quotaops.h>
#include <linux/srcu.h>
#include <linux/workqueue.h>
#include "ext4.h"
#include "ext4_jbd2.h"
#include "ext4_extents.h"

#define HYB_CHUNK	32
#define HYB_MAX		256			/* blocks of a batch (and of one bio) */

static int hyb_on;
module_param(hyb_on, int, 0644);
static int hyb_nd = 8, hyb_unit = 1;		/* data chunks a row; md/stripe_size in blocks */
module_param(hyb_nd, int, 0644);
module_param(hyb_unit, int, 0644);
static uint hyb_pad_pct = 100000;		/* 0: only what fills stripes; 100000: always copy-on-write */
module_param(hyb_pad_pct, uint, 0644);
static int hyb_batches = 1;			/* padded batches in flight before others gather */
module_param(hyb_batches, int, 0644);
static bool hyb_lone = true;			/* one write in flight alone: nobody to wait for */
module_param(hyb_lone, bool, 0644);
static int hyb_gather = 8;			/* stripes that do not wait for that */
module_param(hyb_gather, int, 0644);
static bool hyb_sync;				/* O_DSYNC overwrites: copy-on-write + commit, or in place */
module_param(hyb_sync, bool, 0644);
static bool hyb_new = true;			/* new data too, not only overwrites */
module_param(hyb_new, bool, 0644);
bool hyb_share;					/* benchmarks: i_rwsem shared for new data the usual way */
module_param(hyb_share, bool, 0644);
static int hyb_reserve_pct = 5;			/* less free space than this: in place */
module_param(hyb_reserve_pct, int, 0644);
static bool hyb_split = true;			/* in place, never a whole stripe at once, so that md stashes it */
module_param(hyb_split, bool, 0644);
static int hyb_row_min = 8;			/* free stripes that make a used row worth opening */
module_param(hyb_row_min, int, 0644);
static bool hyb_srcu_on = true;			/* TESTING: N = free at the commit, as stock */
module_param(hyb_srcu_on, bool, 0644);
static int hyb_test_hold_ms;			/* TESTING: 1 of 4 partial-stripe writes sleeps after its lookup */
module_param(hyb_test_hold_ms, int, 0644);
/*
 * TESTING, bits: 1 = 1 of 4 lookups for a cached page fails, 2 = 1 of 16 switches
 * ends in an error, 4 = time for a writeback before the cached pages are looked at,
 * 8 = no block for the tree: 1 of 16 switches before anything has changed, 1 of 16 new
 * extents of new data half way
 * 16 = the blocks are taken and written, and used only 1.5 s later
 * 32 = one second between the two counters when taken blocks are used
 * 128 = the group of the new blocks is refused, 1 of 4 (64 and 256: only in the version for a server)
 */
int hyb_test_err;
module_param(hyb_test_err, int, 0644);
unsigned int hyb_meta_groups;			/* the first groups are for metadata only (a mirror) */
module_param(hyb_meta_groups, uint, 0644);

enum {
	S_COW, S_COW_BLK, S_INP_PAD, S_INP_PAD_BLK, S_INP_SPACE, S_INP_SYNC, S_INP_ROW, S_SKIP,
	S_WAIT, S_BATCH, S_STRIPE, S_PAD_BLK, S_NEWEXT, S_OLDEXT, S_OPEN, S_OPEN_USED, S_RESTART,
	S_AGAIN, S_GROUP_END, S_ERR, S_NEW, S_NEW_BLK, S_NEW_ANY, S_USUAL, S_SYNC_COW, S_SPLIT, S_HELD,
	S_NR
};
static const char * const hyb_names[S_NR] = {
	"cow", "cow_blocks", "inplace_padding", "inplace_padding_blocks", "inplace_space",
	"inplace_sync", "inplace_rows", "not_eligible", "waited", "batches", "stripes",
	"padding_blocks", "new_extents", "old_extents", "rows_opened", "rows_opened_used",
	"restarts", "again", "group_ends", "errors", "new", "new_blocks", "new_no_stripe",
	"usual_after_all", "sync_moved", "inplace_two_steps", "inplace_waited"
};
static DEFINE_PER_CPU(u64 [S_NR], hyb_stats);
#define STAT(i, n)	this_cpu_add(hyb_stats[i], n)

static int hyb_stat_get(char *buf, const struct kernel_param *kp)
{
	int i, cpu, len = 0;

	for (i = 0; i < S_NR; i++) {
		u64 v = 0;

		for_each_possible_cpu(cpu)
			v += per_cpu(hyb_stats, cpu)[i];
		len += scnprintf(buf + len, PAGE_SIZE - len, "%s %llu\n", hyb_names[i], v);
	}
	return len;
}

static int hyb_stat_set(const char *val, const struct kernel_param *kp)
{
	int cpu;

	for_each_possible_cpu(cpu)
		memset(per_cpu(hyb_stats, cpu), 0, sizeof(u64) * S_NR);
	return 0;
}

static const struct kernel_param_ops hyb_stat_ops = {
	.set = hyb_stat_set, .get = hyb_stat_get,
};
module_param_cb(hyb_stat, &hyb_stat_ops, NULL, 0644);

static struct workqueue_struct *hyb_wq;		/* the ends of async writes, padding, frees */
static struct workqueue_struct *hyb_kick_wq;	/* sending what waits */
static struct workqueue_struct *hyb_usual_wq;	/* no space: the usual way; may wait for i_rwsem */

/* ---- the one filesystem, and its geometry: fixed from its first hybrid write to its unmount ---- */
static struct super_block *hyb_sb;
static int geo_nd, geo_unit;
static DEFINE_MUTEX(hyb_bind_lock);

static bool hyb_bind(struct super_block *sb)
{
	struct super_block *cur = smp_load_acquire(&hyb_sb);
	int nd, unit;

	if (cur == sb)
		return true;
	if (cur) {
		if (!xchg(&EXT4_SB(sb)->s_hyb_told, true))
			pr_warn("ext4 hybrid (%s): NOT used: another filesystem has it until its unmount\n",
				sb->s_id);
		return false;
	}
	mutex_lock(&hyb_bind_lock);
	nd = READ_ONCE(hyb_nd);
	unit = READ_ONCE(hyb_unit);
	if (!hyb_sb && nd > 1 && unit > 0 && is_power_of_2(nd) && is_power_of_2(unit) &&
	    nd * HYB_CHUNK <= HYB_MAX && unit <= HYB_CHUNK &&
	    EXT4_SB(sb)->s_stripe == nd * HYB_CHUNK && sb->s_blocksize == PAGE_SIZE &&
	    EXT4_SB(sb)->s_cluster_ratio == 1 && !test_opt2(sb, JOURNAL_FAST_COMMIT) &&
	    EXT4_SB(sb)->s_journal && test_opt(sb, DATA_FLAGS) == EXT4_MOUNT_ORDERED_DATA &&
	    !bdev_is_partition(sb->s_bdev)) {
		geo_nd = nd;
		geo_unit = unit;
		smp_store_release(&hyb_sb, sb);
		pr_info("ext4 hybrid (%s): in use, %d data chunks of %d blocks, stripe unit %d blocks\n",
			sb->s_id, nd, HYB_CHUNK, unit);
	} else if (!hyb_sb && !xchg(&EXT4_SB(sb)->s_hyb_told, true)) {
		pr_warn("ext4 hybrid (%s): NOT used: needs the whole array (no partition), 4K blocks, stripe_width = hyb_nd * %d (hyb_nd is %d, stripe_width here %lu), a journal, data=ordered, no bigalloc, no fast_commit\n",
			sb->s_id, HYB_CHUNK, nd, EXT4_SB(sb)->s_stripe);
	}
	mutex_unlock(&hyb_bind_lock);
	return READ_ONCE(hyb_sb) == sb;
}

/* ---- freed blocks and I/O in flight ---- */
DEFINE_STATIC_SRCU(hyb_srcu);

struct hyb_free {
	struct rcu_head rcu;
	struct work_struct work;
	struct super_block *sb;
	struct list_head list;
};

static atomic64_t hyb_free_in, hyb_free_out;	/* commits whose blocks wait for a grace period; those done */
static DECLARE_WAIT_QUEUE_HEAD(hyb_free_wait);

static void hyb_free_work(struct work_struct *w)
{
	struct hyb_free *f = container_of(w, struct hyb_free, work);

	ext4_mb_free_committed(f->sb, &f->list);
	kfree(f);
	atomic64_inc(&hyb_free_out);
	wake_up_all(&hyb_free_wait);
}

/*
 * No space, and a commit has just ended: its blocks come back after a grace period.  A caller that may
 * be such a reader itself (a page fault in direct I/O) must not wait for long: then they do not.
 */
void ext4_hyb_wait_free(struct super_block *sb, long timeout)
{
	s64 want = atomic64_read(&hyb_free_in);

	if (smp_load_acquire(&hyb_sb) == sb)
		wait_event_timeout(hyb_free_wait, atomic64_read(&hyb_free_out) >= want, timeout);
}

/* a direct write of ours: a reader, so it waits for space in hyb_dio(), not where it finds none */
bool ext4_hyb_in_dio(struct iomap *iomap)
{
	return container_of(iomap, struct iomap_iter, iomap)->private == &hyb_srcu;
}

static void hyb_free_rcu(struct rcu_head *rcu)
{
	struct hyb_free *f = container_of(rcu, struct hyb_free, rcu);

	queue_work(hyb_wq, &f->work);
}

/* from the commit callback: true = the entries are taken, and freed after a grace period */
bool ext4_hyb_defer_free(struct super_block *sb, struct list_head *list)
{
	struct hyb_free *f;

	if (list_empty(list) || READ_ONCE(hyb_sb) != sb || !READ_ONCE(hyb_srcu_on))
		return false;
	f = kmalloc(sizeof(*f), GFP_NOFS | __GFP_NOFAIL);
	f->sb = sb;
	INIT_LIST_HEAD(&f->list);
	list_splice_init(list, &f->list);
	INIT_WORK(&f->work, hyb_free_work);
	atomic64_inc(&hyb_free_in);
	call_srcu(&hyb_srcu, &f->rcu, hyb_free_rcu);
	return true;
}

/* ---- overwrites in place: several must not make up a whole stripe either ---- */
/*
 * md keeps no record of a stripe that is overwritten whole, also when the blocks come from several
 * writes.  Where we have placed them, neighbours in the file share a stripe, so a few writes one after
 * another are enough for that.  So the blocks on their way are known by stripe, and a write that would
 * complete a stripe waits until others have ended: only for I/O that is already on its way, and in the
 * order of arrival.  Writes that touch large extents only do not wait for each other: there it takes a
 * whole row of writes at once, as without us.  By stripes of 4K: if none of those is whole, none of a
 * larger unit is.
 */
#define HYB_HOLD_BITS	13
static struct list_head hold_tab[1 << HYB_HOLD_BITS];	/* hyb_held: those on their way, then those waiting */
static DEFINE_SPINLOCK(hold_lock);

struct hyb_hold;
struct hyb_held {
	struct list_head node;
	struct hyb_hold *h;
	u64 stripe:48, n:15, waits:1;
};

struct hyb_hold {
	struct completion *done;	/* waiting: tell this one, */
	struct work_struct *work;	/* or start that */
	bool small;			/* touches small extents */
	bool whole;			/* fills a stripe by itself */
	bool rows;			/* overwrites whole rows only */
	unsigned int fit;		/* so many blocks from the first one on do not fill a stripe */
	unsigned int nr, max;
	struct hyb_held *k, k1[2];
};

static struct list_head *hold_list(u64 stripe)
{
	return &hold_tab[hash_64(stripe, HYB_HOLD_BITS)];
}

static int hyb_hold_init(struct hyb_hold *h, unsigned int max, gfp_t gfp)
{
	h->nr = 0;
	h->max = max;
	h->small = h->whole = h->rows = false;
	h->fit = 0;
	/* at most HYB_MAX: two pages */
	h->k = max <= ARRAY_SIZE(h->k1) ? h->k1 : kmalloc_array(max, sizeof(*h->k), gfp);
	if (h->k)
		return 0;
	h->k = h->k1;
	return -EAGAIN;
}

static void hyb_hold_free(struct hyb_hold *h)
{
	if (h->k != h->k1)
		kfree(h->k);
	h->k = h->k1;
	h->nr = 0;
}

static void hyb_hold_add(struct hyb_hold *h, ext4_fsblk_t pblk)
{
	u64 stripe = pblk / (geo_nd * HYB_CHUNK) * HYB_CHUNK + pblk % HYB_CHUNK;
	unsigned int i;

	for (i = 0; i < h->nr && h->k[i].stripe != stripe; i++)
		;
	if (i == h->nr) {
		if (WARN_ON_ONCE(h->nr == h->max))
			return;
		h->k[i].h = h;
		h->k[i].stripe = stripe;
		h->k[i].n = 0;
		h->nr++;
	}
	if (++h->k[i].n >= geo_nd)
		h->whole = true;
}

static bool hyb_hold_same(struct hyb_hold *a, struct hyb_hold *b)
{
	unsigned int i;

	if (a->nr != b->nr || a->small != b->small)
		return false;
	for (i = 0; i < a->nr; i++)
		if (a->k[i].stripe != b->k[i].stripe || a->k[i].n != b->k[i].n)
			return false;
	return true;
}

/*
 * hold_lock held.  Alone in a stripe is always fine: who fills one by itself has been cut in two before.
 * Nobody goes before those that wait for the same stripe already.
 */
static bool hold_fits(struct hyb_hold *h)
{
	unsigned int i;

	for (i = 0; i < h->nr; i++) {
		struct hyb_held *o, *k = &h->k[i];
		unsigned int busy = 0;
		bool small = h->small;

		list_for_each_entry(o, hold_list(k->stripe), node) {
			if (o->stripe != k->stripe)
				continue;
			if (o->waits) {
				if (o != k)
					return false;
				break;
			}
			busy += o->n;
			small |= o->h->small;
		}
		if (busy && small && busy + k->n >= geo_nd)
			return false;
	}
	return true;
}

/* true: go.  false: with <done> or <work> it is waiting, and that says when; h may be gone by now */
static bool hyb_hold_start(struct hyb_hold *h, struct completion *done, struct work_struct *work)
{
	unsigned long flags;
	unsigned int i;
	bool ok;

	if (!h->nr)
		return true;
	spin_lock_irqsave(&hold_lock, flags);
	ok = hold_fits(h);
	h->done = done;
	h->work = work;
	for (i = 0; i < h->nr && (ok || done || work); i++) {
		h->k[i].waits = !ok;
		if (ok)
			list_add(&h->k[i].node, hold_list(h->k[i].stripe));
		else
			list_add_tail(&h->k[i].node, hold_list(h->k[i].stripe));
	}
	spin_unlock_irqrestore(&hold_lock, flags);
	return ok;
}

/* hold_lock held: some of this stripe has ended; the first ones that wait for it, as many as can go */
static void hold_wake(u64 stripe)
{
	struct list_head *l = hold_list(stripe);
	struct hyb_held *o;
	struct hyb_hold *w;
	unsigned int i;

again:
	list_for_each_entry(o, l, node) {
		if (!o->waits || o->stripe != stripe)
			continue;
		w = o->h;
		if (!hold_fits(w))	/* the end of what is in its way comes here again */
			return;
		for (i = 0; i < w->nr; i++) {
			w->k[i].waits = 0;
			list_move(&w->k[i].node, hold_list(w->k[i].stripe));
		}
		if (w->work)
			queue_work(hyb_kick_wq, w->work);
		else
			complete(w->done);
		goto again;
	}
}

/* any context: its I/O has ended */
static void hyb_hold_end(struct hyb_hold *h)
{
	unsigned long flags;
	unsigned int i;

	if (!h->nr)
		return;
	spin_lock_irqsave(&hold_lock, flags);
	for (i = 0; i < h->nr; i++)
		list_del(&h->k[i].node);
	for (i = 0; i < h->nr; i++)
		hold_wake(h->k[i].stripe);
	spin_unlock_irqrestore(&hold_lock, flags);
}

static int hyb_map(struct inode *inode, struct ext4_map_blocks *map, ext4_lblk_t l, ext4_lblk_t end);

/* is this block in a small extent, so perhaps of our own placing? */
static bool hyb_small_extent(struct inode *inode, ext4_lblk_t l)
{
	struct extent_status es;

	return !ext4_es_lookup_extent(inode, l, NULL, &es) || es.es_len < HYB_CHUNK;
}

/* the blocks that are overwritten; < 0: not to be had without waiting */
static int hyb_hold_look(struct hyb_hold *h, struct inode *inode, ext4_lblk_t l, ext4_lblk_t end, bool nowait)
{
	unsigned int i, rowb = geo_nd * HYB_CHUNK;
	struct ext4_map_blocks map;
	struct extent_status es;
	ext4_lblk_t first = l;

	h->nr = 0;
	h->small = h->whole = false;
	h->rows = true;
	for (; l < end; l += map.m_len) {
		if (nowait) {
			if (!ext4_es_lookup_extent(inode, l, NULL, &es))
				return -EAGAIN;
			map.m_len = min(es.es_lblk + es.es_len, end) - l;
			map.m_pblk = ext4_es_pblock(&es) + (l - es.es_lblk);
			if (!ext4_es_is_written(&es))
				continue;
		} else if (hyb_map(inode, &map, l, end) <= 0) {
			continue;		/* new, or an error that the write will meet as well */
		}
		if (!h->small)
			h->small = hyb_small_extent(inode, l);
		if (map.m_pblk % rowb || map.m_len % rowb)
			h->rows = false;
		for (i = 0; i < map.m_len; i++) {
			if (!h->whole)
				h->fit = l + i - first;
			hyb_hold_add(h, map.m_pblk + i);
		}
	}
	return 0;
}

/*
 * Would it fill a stripe by itself?  In large extents too, as hyb_inplace(): one that is just short of a
 * row, or lies across two, may be of our own placing.  Whole rows go as they are, as without us, but
 * <part>: not if the first or last block is not written whole.
 */
static bool hyb_hold_cut(struct hyb_hold *h, bool part)
{
	return h->whole && (part || !h->rows);
}

/*
 * A write that goes the usual way, and what it overwrites.  0: go, and hyb_hold_end() after it; > 0: it
 * would fill a stripe by itself, so in pieces, the first one so many blocks long; < 0: an error.  A move
 * of the same blocks by another write between this and the lookup of the write itself is not seen: two
 * writes of one block at once.
 */
static int hyb_hold_iocb(struct hyb_hold *h, struct kiocb *iocb, struct iov_iter *iter)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	bool nowait = iocb->ki_flags & IOCB_NOWAIT, same;
	gfp_t gfp = nowait ? GFP_NOWAIT : GFP_NOFS | __GFP_NOFAIL;
	ext4_lblk_t l = iocb->ki_pos >> PAGE_SHIFT;
	ext4_lblk_t end = (iocb->ki_pos + iov_iter_count(iter) + PAGE_SIZE - 1) >> PAGE_SHIFT;
	bool part = !PAGE_ALIGNED(iocb->ki_pos | iov_iter_count(iter));
	unsigned int fit, rowb;
	struct hyb_hold now;
	int ret;

	hyb_hold_init(h, 0, 0);
	if (iov_iter_rw(iter) != WRITE || !READ_ONCE(hyb_split) || end <= l ||
	    !ext4_test_inode_flag(inode, EXT4_INODE_EXTENTS))
		return 0;
	if (smp_load_acquire(&hyb_sb) != inode->i_sb && !(READ_ONCE(hyb_on) && hyb_bind(inode->i_sb)))
		return 0;
	rowb = geo_nd * HYB_CHUNK;		/* known from hyb_bind() on */
	if (iov_iter_count(iter) > (size_t)rowb << PAGE_SHIFT)	/* has whole rows in any file */
		return 0;
	/* <part> can be one block more: the last one is not written whole, so it fills nothing */
	end = l + min(end - l, rowb);
	ret = hyb_hold_init(h, end - l, gfp);
	if (ret)
		return ret;
	ret = hyb_hold_look(h, inode, l, end, nowait);
	/* others may wait for this write: it should not have to wait for its program's memory then */
	if (!ret && h->nr && user_backed_iter(iter))
		fault_in_iov_iter_readable(iter, iov_iter_count(iter));
	while (!ret && !hyb_hold_cut(h, part)) {
		DECLARE_COMPLETION_ONSTACK(done);

		if (hyb_hold_start(h, nowait ? NULL : &done, NULL))
			return 0;
		ret = -EAGAIN;
		if (nowait)
			break;
		STAT(S_HELD, 1);
		wait_for_completion_io(&done);
		/* it may have moved meanwhile */
		hyb_hold_init(&now, end - l, gfp);
		ret = hyb_hold_look(&now, inode, l, end, false);
		same = hyb_hold_same(&now, h);
		hyb_hold_free(&now);
		if (same)
			return 0;
		hyb_hold_end(h);
		ret = hyb_hold_look(h, inode, l, end, false);
	}
	fit = h->fit;
	hyb_hold_free(h);
	if (!ret)
		ret = nowait ? -EAGAIN : fit;
	return ret;
}

struct hyb_aio {
	struct kiocb iocb;
	struct kiocb *orig;
	struct hyb_hold hold;
	int idx;
};

static void hyb_aio_complete(struct kiocb *iocb, long ret)
{
	struct hyb_aio *a = container_of(iocb, struct hyb_aio, iocb);
	struct kiocb *orig = a->orig;

	hyb_hold_end(&a->hold);
	hyb_hold_free(&a->hold);
	srcu_up_read(&hyb_srcu, a->idx);
	orig->ki_pos = iocb->ki_pos;
	kfree(a);
	orig->ki_complete(orig, ret);
}

static ssize_t hyb_dio(struct kiocb *iocb, struct iov_iter *iter, const struct iomap_ops *ops,
		       const struct iomap_dio_ops *dops, unsigned int flags, unsigned int *fit);
static bool hyb_nearly_full(struct super_block *sb);

/*
 * One after another, each as long as it can be without filling a stripe: hyb_dio() says so for all that is
 * left, and writes nothing if that is less.  From the piece on that reaches the end of the file all at
 * once: there is little left to overwrite, and the end of the first write that makes the file longer takes
 * the inode off the orphan list.
 */
static ssize_t hyb_dio_pieces(struct kiocb *iocb, struct iov_iter *iter, const struct iomap_ops *ops,
			      const struct iomap_dio_ops *dops, unsigned int flags)
{
	loff_t size = i_size_read(file_inode(iocb->ki_filp));
	unsigned int fit = geo_nd * HYB_CHUNK;
	ssize_t ret = 0, done = 0;

	while (iov_iter_count(iter)) {
		size_t left = iov_iter_count(iter), gone;
		size_t n = min_t(size_t, left, ((size_t)fit << PAGE_SHIFT) - offset_in_page(iocb->ki_pos));
		unsigned int was = fit;

		if (iocb->ki_pos + n >= size)
			n = left;
		iov_iter_truncate(iter, n);
		ret = hyb_dio(iocb, iter, ops, dops, flags | IOMAP_DIO_FORCE_WAIT, &fit);
		gone = n - iov_iter_count(iter);
		iov_iter_reexpand(iter, left - gone);
		if (fit < was)
			continue;
		fit = geo_nd * HYB_CHUNK;
		if (ret > 0)
			done += ret;
		if (ret == (ssize_t)n)
			continue;
		/* the caller may go on through the page cache: from ki_pos, with what belongs there */
		if (gone > max_t(ssize_t, ret, 0))
			iov_iter_revert(iter, gone - max_t(ssize_t, ret, 0));
		break;
	}
	return ret < 0 && (ret != -ENOTBLK || !done) ? ret : done;
}

static ssize_t hyb_dio(struct kiocb *iocb, struct iov_iter *iter, const struct iomap_ops *ops,
		       const struct iomap_dio_ops *dops, unsigned int flags, unsigned int *fit)
{
	struct super_block *sb = file_inode(iocb->ki_filp)->i_sb;
	void *mark = iov_iter_rw(iter) == WRITE && smp_load_acquire(&hyb_sb) == sb ? &hyb_srcu : NULL;
	bool nowait = iocb->ki_flags & IOCB_NOWAIT;
	size_t len = iov_iter_count(iter);
	struct hyb_aio *a;
	struct hyb_hold hold;
	int idx, tries = 0;
	ssize_t ret;

	/* only who waits for the end can always start again if there is no space */
	if (mark && !nowait && ops != &ext4_iomap_overwrite_ops && hyb_nearly_full(sb))
		flags |= IOMAP_DIO_FORCE_WAIT;
again:
	a = NULL;
	if (!is_sync_kiocb(iocb) && !(flags & IOMAP_DIO_FORCE_WAIT)) {
		a = kmalloc(sizeof(*a), nowait ? GFP_NOWAIT : GFP_KERNEL);
		if (!a)
			return nowait ? -EAGAIN : -ENOMEM;
	}
	ret = hyb_hold_iocb(a ? &a->hold : &hold, iocb, iter);
	if (ret < 0) {
		kfree(a);
		return ret;
	}
	if (ret && !fit) {
		kfree(a);
		STAT(S_SPLIT, 1);
		return hyb_dio_pieces(iocb, iter, ops, dops, flags);
	}
	/* a piece: shorter.  Not shorter: what fills a stripe is behind the end of the file */
	if (ret && ret < *fit) {
		kfree(a);
		*fit = ret;
		return 0;
	}
	if (!a) {
		idx = srcu_read_lock(&hyb_srcu);
		ret = iomap_dio_rw(iocb, iter, ops, dops, flags, mark, 0);
		srcu_read_unlock(&hyb_srcu, idx);
		hyb_hold_end(&hold);
		hyb_hold_free(&hold);
	} else {
		kiocb_clone(&a->iocb, iocb, iocb->ki_filp);
		a->iocb.ki_flags &= ~(IOCB_HIPRI | IOCB_DIO_CALLER_COMP);
		a->iocb.ki_complete = hyb_aio_complete;
		a->orig = iocb;
		a->idx = srcu_down_read(&hyb_srcu);
		ret = iomap_dio_rw(&a->iocb, iter, ops, dops, flags, mark, 0);
		if (ret == -EIOCBQUEUED)
			return ret;			/* a may be gone */
		srcu_up_read(&hyb_srcu, a->idx);
		hyb_hold_end(&a->hold);
		hyb_hold_free(&a->hold);
		iocb->ki_pos = a->iocb.ki_pos;
		kfree(a);
	}
	/*
	 * Freed blocks may have waited for this very reader.  Out of it now: a commit, wait for them, and
	 * once more from the start.  What has been written of it is written again.
	 */
	if (ret == -ENOSPC && mark && !nowait && ext4_should_retry_alloc(sb, &tries)) {
		ext4_hyb_wait_free(sb, 10 * HZ);
		iov_iter_revert(iter, len - iov_iter_count(iter));
		flags |= IOMAP_DIO_FORCE_WAIT;
		goto again;
	}
	return ret;
}

/*
 * iomap_dio_rw() as an SRCU reader from the lookup to the end of the I/O; an overwrite never as a whole
 * stripe, unless it is one of whole rows
 */
ssize_t ext4_hyb_dio_rw(struct kiocb *iocb, struct iov_iter *iter, const struct iomap_ops *ops,
			const struct iomap_dio_ops *dops, unsigned int flags)
{
	return hyb_dio(iocb, iter, ops, dops, flags, NULL);
}

/* ---- space: free stripes ---- */
struct hyb_ext {
	ext4_fsblk_t pblk;
	unsigned int len;
};

static DEFINE_MUTEX(space_lock);
static struct {
	struct super_block *sb;
	ext4_fsblk_t row;		/* the open row, */
	u32 mask;			/* and its stripes that are reserved and not given out */
	ext4_fsblk_t next, next_whole;
	ext4_fsblk_t next_any;
	unsigned long fail, fail_min, fail_whole, fail_any;	/* nothing found: do not look again before */
} sp;

static void hyb_space_lock(struct super_block *sb)
{
	mutex_lock(&space_lock);
	if (sp.sb != sb) {
		memset(&sp, 0, sizeof(sp));
		sp.sb = sb;
	}
}

/*
 * These blocks are ours now.  They may have held metadata: a buffer of the block device that is still
 * being written back must not land on our data.  Once is enough, nobody else gets the blocks meanwhile.
 */
static void hyb_clean(struct super_block *sb, ext4_fsblk_t row, u32 mask)
{
	int c, o, l;

	if (mask == ~0U) {
		clean_bdev_aliases(sb->s_bdev, row, geo_nd * HYB_CHUNK);
		return;
	}
	for (o = 0; o < HYB_CHUNK; o += l + 1) {
		for (l = 0; o + l < HYB_CHUNK && (mask >> (o + l) & 1); l++)
			;
		for (c = 0; l && c < geo_nd; c++)	/* not what is in use between them */
			clean_bdev_aliases(sb->s_bdev, row + c * HYB_CHUNK + o, l);
	}
}

static u32 hyb_open(struct super_block *sb, ext4_fsblk_t *next, unsigned long *fail,
		    int min, ext4_fsblk_t *row)
{
	u32 mask;

	if (*fail && time_before(jiffies, *fail))
		return 0;
	mask = ext4_mb_take_stripes(sb, *next, geo_nd, geo_unit, min, row);
	*fail = mask ? 0 : (jiffies + HZ / 10) | 1;
	if (mask) {
		hyb_clean(sb, *row, mask);
		*next = *row + geo_nd * HYB_CHUNK;
		STAT(S_OPEN, 1);
		if (mask != ~0U)
			STAT(S_OPEN_USED, 1);
	}
	return mask;
}

/*
 * Blocks that can really be had now: not those that are counted as free but promised to
 * cached writes, freed and waiting for a commit or a grace period, or taken by us.
 */
static s64 hyb_avail(struct super_block *sb)
{
	struct ext4_sb_info *sbi = EXT4_SB(sb);
	s64 gone = atomic_read(&sbi->s_mb_free_pending) + atomic64_read(&ext4_mb_taken), ret;

	smp_rmb();	/* before the free ones, see ext4_mb_use_reserved() */
	ret = percpu_counter_read_positive(&sbi->s_freeclusters_counter) -
	      percpu_counter_read_positive(&sbi->s_dirtyclusters_counter) - gone;
	if (ret < 2 * EXT4_FREECLUSTERS_WATERMARK)	/* the quick numbers are not good enough */
		ret = percpu_counter_sum_positive(&sbi->s_freeclusters_counter) -
		      percpu_counter_sum_positive(&sbi->s_dirtyclusters_counter) - gone;
	return ret;
}

/* for root and for the filesystem */
static s64 hyb_kept(struct super_block *sb)
{
	return ext4_r_blocks_count(EXT4_SB(sb)->s_es) + atomic64_read(&EXT4_SB(sb)->s_resv_clusters);
}

static bool hyb_nearly_full(struct super_block *sb)
{
	return hyb_avail(sb) - hyb_kept(sb) < EXT4_FREECLUSTERS_WATERMARK + 64 * HYB_MAX;
}

static atomic64_t hyb_coming;		/* blocks of the new data that is on its way */

static bool hyb_low_space(struct super_block *sb)
{
	struct ext4_sb_info *sbi = EXT4_SB(sb);

	return hyb_avail(sb) - atomic64_read(&hyb_coming) <
	       max_t(s64, hyb_kept(sb), div_u64(ext4_blocks_count(sbi->s_es) * hyb_reserve_pct, 100));
}

static void hyb_unspace(struct super_block *sb, ext4_fsblk_t base, int s);

/* up to <want> stripes, one after another, that nobody else gets; how many, 0 = no space */
static int hyb_space(struct super_block *sb, int want, ext4_fsblk_t *base)
{
	int off, len = 0, best = 0, best_off = 0;
	ext4_fsblk_t row;

	hyb_space_lock(sb);
	if (sp.mask) {
		struct ext4_group_info *grp = ext4_get_group_info(sb, ext4_get_group_number(sb, sp.row));

		if (unlikely(!grp || EXT4_MB_GRP_BBITMAP_CORRUPT(grp)))	/* found since: no more from here */
			for (; sp.mask; sp.mask &= sp.mask - 1)
				hyb_unspace(sb, sp.row + __ffs(sp.mask), 1);
	}
	if (hyb_low_space(sb))		/* under the lock: many at once must not pass it together */
		goto out;
	if (want == HYB_CHUNK && hyb_open(sb, &sp.next_whole, &sp.fail_whole, HYB_CHUNK, &row)) {
		*base = row;
		best = want;
		goto out;
	}
	if (!sp.mask) {
		sp.mask = hyb_open(sb, &sp.next, &sp.fail_min, clamp(hyb_row_min, 1, HYB_CHUNK),
				   &sp.row);
		if (!sp.mask)
			sp.mask = hyb_open(sb, &sp.next, &sp.fail, 1, &sp.row);
	}
	/* the first run that is long enough, else the longest */
	for (off = 0; off < HYB_CHUNK && best < want; off += len + 1) {
		for (len = 0; off + len < HYB_CHUNK && (sp.mask >> (off + len) & 1); len++)
			;
		if (len > best) {
			best = min(len, want);
			best_off = off;
		}
	}
	if (best) {
		*base = sp.row + best_off;
		sp.mask &= ~(GENMASK(best - 1, 0) << best_off);
	}
out:
	mutex_unlock(&space_lock);
	return best;
}

static void hyb_unspace(struct super_block *sb, ext4_fsblk_t base, int s)
{
	int c;

	for (c = 0; c < geo_nd; c++)
		ext4_mb_unreserve(sb, base + c * HYB_CHUNK, s);
}

/* space is short: the open row goes back, for anybody */
static void hyb_close_row(struct super_block *sb)
{
	if (!READ_ONCE(sp.mask))
		return;
	hyb_space_lock(sb);
	for (; sp.mask; sp.mask &= sp.mask - 1)
		hyb_unspace(sb, sp.row + __ffs(sp.mask), 1);
	mutex_unlock(&space_lock);
}

/* ext4 is about to say "no space": what we only hold for a moment comes first */
void ext4_hyb_give_back(struct super_block *sb)
{
	int i;

	/* with a handle open a commit waits for us: no locks, no waiting */
	if (READ_ONCE(hyb_sb) != sb || journal_current_handle())
		return;
	hyb_close_row(sb);
	/* padding is back when its write ends; under a steady load some is always on its way */
	for (i = 0; i < 10 && atomic64_read(&ext4_mb_taken); i++)
		usleep_range(500, 1000);
}

/* ---- requests ---- */
struct hyb_req {
	struct list_head list;
	struct inode *inode;
	struct kiocb *iocb;
	ext4_lblk_t lblk;
	unsigned int n;
	struct page **pages;
	int idx;			/* SRCU: since the lookup of old[] */
	bool async, cow, irq;
	bool moved;			/* the old blocks are (being) freed, even if an error came later */
	const struct cred *cred;	/* who sent it, if async */
	bool usual;			/* no space, nothing has changed: the usual way */
	bool queued;			/* a partial stripe: counted in bq.busy */
	u8 step;			/* in place, whole stripes: 1 = all but the last chunk, 2 = that one */
	bool small;			/* it overwrites blocks in small extents: count them, see hyb_hold */
	struct hyb_hold hold;
	bool fresh;			/* new data in it, or a new end of the file: no place of its own */
	unsigned int resv;		/* blocks it adds to the file: reserved in the quota by the writer */
	unsigned int coming;		/* counted in hyb_coming */
	int err;
	atomic_t left;
	struct hyb_ext *old, *new;
	int nold, nnew;
	struct hyb_ext old1[2], new1[8];
	struct page *page1;
	struct completion done;
	struct work_struct work;
};

struct hyb_batch {
	struct list_head reqs;
	struct super_block *sb;
	unsigned int blocks, pad;
	bool queued;
	bool crowd;			/* more than one write */
	int nruns;
	struct hyb_ext run[HYB_CHUNK];	/* base, stripes */
	atomic_t left;
	blk_status_t status;
	struct work_struct work;
};

static struct {
	spinlock_t lock;
	struct list_head pending;
	unsigned int blocks;		/* of the pending ones */
	unsigned int busy;		/* blocks of partial-stripe writes on their way, both ways */
	int inflight;			/* batches of such writes */
	int crowds;			/* those with more than one */
} bq = { .lock = __SPIN_LOCK_UNLOCKED(bq.lock), .pending = LIST_HEAD_INIT(bq.pending) };

static void hyb_kick_fn(struct work_struct *w);
static DECLARE_WORK(hyb_kick, hyb_kick_fn);

static bool hyb_within(unsigned int blocks, u64 pct)
{
	unsigned int q = geo_nd * geo_unit, pad = roundup(blocks, q) - blocks;

	return pad * 100ULL <= blocks * pct;
}

/* <blocks> of partial-stripe writes have ended: somebody may be waiting for that */
static void hyb_unbusy(unsigned int blocks, struct hyb_batch *b)
{
	unsigned long flags;
	bool kick;

	spin_lock_irqsave(&bq.lock, flags);
	bq.busy -= blocks;
	if (b) {
		bq.inflight--;
		bq.crowds -= b->crowd;
	}
	kick = !list_empty(&bq.pending);
	spin_unlock_irqrestore(&bq.lock, flags);
	if (kick)
		queue_work(hyb_kick_wq, &hyb_kick);
}

/* i_data_sem held: how many extents map these blocks now, and how many of the blocks */
static int hyb_extents(struct inode *inode, ext4_lblk_t l, unsigned int n, unsigned int *mapped)
{
	ext4_lblk_t end = l + n;
	int cnt = 0;

	for (*mapped = 0; l < end; ) {
		struct ext4_ext_path *path = ext4_find_extent(inode, l, NULL, EXT4_EX_NOFAIL);
		struct ext4_extent *ex;
		ext4_lblk_t e, first, next;

		if (IS_ERR(path))
			return PTR_ERR(path);
		ex = path[ext_depth(inode)].p_ext;
		next = ext4_ext_next_allocated_block(path);
		first = ex ? le32_to_cpu(ex->ee_block) : next;
		if (l < first) {			/* a hole before the first extent */
			e = first;
		} else if (ex && l < first + ext4_ext_get_actual_len(ex)) {
			e = first + ext4_ext_get_actual_len(ex);
			*mapped += min(e, end) - l;
			cnt++;
		} else {				/* a hole after it */
			e = next;
		}
		ext4_free_ext_path(path);
		if (WARN_ON_ONCE(e <= l))
			return -EFSCORRUPTED;
		l = e;
	}
	return cnt;
}

/* the extents of q go to its new place, the old blocks are freed; one transaction */
static int hyb_switch(struct hyb_req *q)
{
	struct inode *inode = q->inode;
	struct super_block *sb = inode->i_sb;
	unsigned int oldext, nold = q->nold, mapped, charged = 0;
	loff_t end = (loff_t)(q->lblk + q->n) << PAGE_SHIFT;
	int err = q->err, err2, i = 0;
	bool undone = false;
	handle_t *handle;
	ext4_lblk_t l;
	tid_t tid;

	if (err)
		goto unreserve;
again:
	oldext = min_t(unsigned int, nold * 2 + 8, q->n);
	/* the groups of the new and old places: bitmap + descriptor; tree: a split at both ends; inode */
	handle = ext4_journal_start_with_revoke(inode, EXT4_HT_MAP_BLOCKS,
				2 * min(oldext + q->nnew, ext4_get_groups_count(sb)) +
				4 * (ext_depth(inode) + 2) + q->nnew / 64 + 24,
				ext4_free_metadata_revoke_credits(sb, 8));
	if (IS_ERR(handle)) {
		err = PTR_ERR(handle);
		goto unreserve;
	}
	tid = handle->h_transaction->t_tid;
	down_write(&EXT4_I(inode)->i_data_sem);
	/* others may have split the range since the lookup: too few credits would mean a hole for a moment */
	err = hyb_extents(inode, q->lblk, q->n, &mapped);
	if (err > (int)oldext) {
		nold = err;
		up_write(&EXT4_I(inode)->i_data_sem);
		ext4_journal_stop(handle);
		STAT(S_AGAIN, 1);
		goto again;
	}
	err = min(err, 0);
	/* blocks for the tree: find out now, not when the old extents are gone */
	if (!err && (hyb_avail(sb) < 4 * (ext_depth(inode) + 2) + q->nnew / 64 + 24 ||
		     (unlikely(hyb_test_err & 8) && get_random_u32_below(16) == 0)))
		err = -ENOSPC;
	if (!err) {
		unsigned int grow = min(q->n - mapped, q->resv);

		if (grow)
			dquot_claim_block(inode, grow);
		q->resv -= grow;
		if (grow < q->n)		/* as many old ones are given back below */
			dquot_alloc_block_nofail(inode, q->n - grow);
		charged = q->n;
	}
	for (i = 0; !err && i < q->nnew; i++) {
		if (unlikely(hyb_test_err & 128) && get_random_u32_below(4) == 0)
			err = -EFSCORRUPTED;
		else
			err = ext4_mb_use_reserved(handle, inode, q->new[i].pblk, q->new[i].len);
		if (err) {
			/* the group has been found corrupt since; nothing has changed: the usual way */
			if (!is_handle_aborted(handle))
				err = -ENOSPC;
			break;
		}
		charged -= q->new[i].len;
	}
	if (err) {
		int k;

		for (k = 0; k < i; k++)
			ext4_free_blocks(handle, inode, NULL, q->new[k].pblk, q->new[k].len, 0);
		if (charged)
			dquot_free_block(inode, charged);
		up_write(&EXT4_I(inode)->i_data_sem);
		ext4_journal_stop(handle);
		goto unreserve;
	}

	/* before anybody can see the new blocks: a synced write into them must commit this */
	ext4_update_inode_fsync_trans(handle, inode, 1);
	/* the journal may be on another device: the commit flushes this one first */
	err = ext4_jbd2_inode_add_wait(handle, inode, (loff_t)q->lblk << PAGE_SHIFT,
				       (loff_t)q->n << PAGE_SHIFT);
	WARN_ON_ONCE(err && !is_handle_aborted(handle));	/* aborted: the next steps say so */
	q->moved = true;
	err = 0;
	if (mapped) {
		ext4_es_remove_extent(inode, q->lblk, q->n);
		ext4_discard_preallocations(inode);
		err = ext4_ext_remove_space(inode, q->lblk, q->lblk + q->n - 1);
	}
	for (i = 0, l = q->lblk; i < q->nnew && !err; l += q->new[i++].len) {
		struct ext4_ext_path *path;
		struct ext4_extent ex = {};

		ex.ee_block = cpu_to_le32(l);
		ex.ee_len = cpu_to_le16(q->new[i].len);
		ext4_ext_store_pblock(&ex, q->new[i].pblk);
		if (unlikely(hyb_test_err & 8) && !mapped && get_random_u32_below(16) == 0) {
			err = -ENOSPC;
			break;
		}
		path = ext4_find_extent(inode, l, NULL, EXT4_EX_NOFAIL | EXT4_EX_NOCACHE);
		if (!IS_ERR(path))
			path = ext4_ext_insert_extent(handle, inode, path, &ex,
						      EXT4_GET_BLOCKS_METADATA_NOFAIL);
		if (IS_ERR(path)) {
			err = PTR_ERR(path);
			break;
		}
		ext4_free_ext_path(path);
	}
	if (err && !mapped) {	/* nothing was there before: as it was, and only this write fails */
		struct extent_status es;

		undone = !i || !ext4_ext_remove_space(inode, q->lblk, l - 1);
		/* a cached write that waits for its block (delayed) keeps its reservation */
		while (l-- > q->lblk)
			if (ext4_es_lookup_extent(inode, l, NULL, &es) && ext4_es_is_written(&es))
				ext4_es_remove_extent(inode, l, 1);
		q->moved = false;
		for (; i < q->nnew; i++)
			ext4_free_blocks(handle, inode, NULL, q->new[i].pblk, q->new[i].len, 0);
	}
	if (!err) {
		/* also gives back what a cached write has reserved for these blocks */
		for (i = 0, l = q->lblk; i < q->nnew; l += q->new[i++].len)
			ext4_es_insert_extent(inode, l, q->new[i].len, q->new[i].pblk,
					      EXTENT_STATUS_WRITTEN, false);
		/* others that set the size: see ext4_hyb_size_wait() */
		if (end > i_size_read(inode))
			i_size_write(inode, end);
		if (end > EXT4_I(inode)->i_disksize)
			WRITE_ONCE(EXT4_I(inode)->i_disksize, end);
	}
	up_write(&EXT4_I(inode)->i_data_sem);
	if (handle->h_transaction && handle->h_transaction->t_tid != tid) {
		STAT(S_RESTART, 1);	/* too few credits: split over two transactions */
		pr_warn_once("ext4 hybrid: transaction restarted\n");
	}
	if (err && !undone) {
		/* the old extents may be gone: the filesystem needs a check */
		ext4_std_error(sb, err);
	} else if (err) {
		q->usual = err == -ENOSPC;
	} else {
		err = ext4_mark_inode_dirty(handle, inode);
		if (unlikely(hyb_test_err & 2) && get_random_u32_below(16) == 0)
			err = -EIO;
	}
	err2 = ext4_journal_stop(handle);
	STAT(S_COW, 1);
	STAT(S_COW_BLK, q->n);
	STAT(S_NEWEXT, q->nnew);
	STAT(S_OLDEXT, q->nold);
	STAT(S_NEW_BLK, q->n - mapped);
	return err ?: err2;

unreserve:
	q->usual = err == -ENOSPC;	/* nothing has changed */
	for (; i < q->nnew; i++)
		ext4_mb_unreserve(sb, q->new[i].pblk, q->new[i].len);
	return err;
}

static void hyb_free_req(struct hyb_req *q)
{
	if (q->pages != &q->page1)
		kvfree(q->pages);
	if (q->old != q->old1)
		kfree(q->old);
	if (q->new != q->new1)
		kfree(q->new);
	put_cred(q->cred);
	kfree(q);
}

/* folio locked: this buffer goes where its block is now; i_rwsem may be gone, as for writeback */
static void hyb_remap_bh(struct inode *inode, ext4_lblk_t l, struct buffer_head *bh)
{
	struct ext4_map_blocks map = { .m_lblk = l, .m_len = 1 };
	int ret = ext4_map_blocks(NULL, inode, &map, EXT4_GET_BLOCKS_IO_SUBMIT |
				  EXT4_EX_NOCACHE | EXT4_EX_NOFAIL);

	if (unlikely(hyb_test_err & 1) && get_random_u32_below(4) == 0)
		ret = -EIO;
	clear_buffer_unwritten(bh);	/* a preallocated block has become a written one */
	if (ret == 1 && (map.m_flags & EXT4_MAP_MAPPED)) {
		bh->b_blocknr = map.m_pblk;
		return;
	}
	clear_buffer_mapped(bh);
	mapping_set_error(inode->i_mapping, ret < 0 ? ret : -EIO);
}

/*
 * The extents have moved, but a page of the range that is dirty (mmap or a buffered write came in
 * between) stays cached, and its buffers still point at the old blocks.  Point them at the new ones:
 * the old blocks are freed only after our SRCU section, so no writeback can go to somebody else's.
 * Without an answer the buffer loses its place, and with it the cached data: an error for the next
 * fsync, but never a write into a block that is not ours.  Whose data wins is open, as for any
 * direct and cached write of one block at once.
 */
static void hyb_remap_cached(struct hyb_req *q)
{
	struct address_space *mapping = q->inode->i_mapping;
	pgoff_t index = q->lblk, end = q->lblk + q->n - 1;
	struct folio_batch fbatch;
	unsigned int i;

	folio_batch_init(&fbatch);
	while (filemap_get_folios(mapping, &index, end, &fbatch)) {
		for (i = 0; i < folio_batch_count(&fbatch); i++) {
			struct folio *folio = fbatch.folios[i];
			struct buffer_head *head, *bh;
			ext4_lblk_t l = folio->index;

			folio_lock(folio);
			head = folio->mapping == mapping ? folio_buffers(folio) : NULL;
			if (head) {
				folio_wait_writeback(folio);
				bh = head;
				do {
					/* delayed: finds its block when it is written back */
					if (l >= q->lblk && l <= end && buffer_mapped(bh) &&
					    !buffer_delay(bh))
						hyb_remap_bh(q->inode, l, bh);
					l++;
					bh = bh->b_this_page;
				} while (bh != head);
			}
			folio_unlock(folio);
		}
		folio_batch_release(&fbatch);
		cond_resched();
	}
}

/*
 * A write that has found no space, and that its program does not wait for: again, from the start,
 * the way it would have gone without us.  With the rights of who sent it, not of a worker.
 */
static void hyb_usual_work(struct work_struct *w)
{
	struct hyb_req *q = container_of(w, struct hyb_req, work);
	struct bio_vec *bv = kvmalloc_array(q->n, sizeof(*bv), GFP_KERNEL | __GFP_NOFAIL);
	struct kiocb *iocb = q->iocb, k;
	const struct cred *old = override_creds(q->cred);
	struct iov_iter iter;
	unsigned int i;
	ssize_t ret;

	for (i = 0; i < q->n; i++)
		bvec_set_page(&bv[i], q->pages[i], PAGE_SIZE, 0);
	iov_iter_bvec(&iter, ITER_SOURCE, bv, q->n, (size_t)q->n << PAGE_SHIFT);
	init_sync_kiocb(&k, iocb->ki_filp);
	k.ki_flags = iocb->ki_flags & (IOCB_DIRECT | IOCB_DSYNC | IOCB_SYNC);	/* no NOWAIT */
	k.ki_pos = (loff_t)q->lblk << PAGE_SHIFT;
	ret = iocb->ki_filp->f_op->write_iter(&k, &iter);	/* not a user's memory: not for us */
	revert_creds(old);
	if (ret > 0)
		iocb->ki_pos = k.ki_pos;
	kvfree(bv);
	unpin_user_pages(q->pages, q->n);
	hyb_free_req(q);
	iocb->ki_complete(iocb, ret);
}

/*
 * The data is on disk (or not: q->err).  Process context when a transaction, a sync or cached pages
 * need it.  Returns the bytes, an error, or 0: nothing has changed, write it the usual way.
 */
static ssize_t hyb_end(struct hyb_req *q)
{
	struct inode *inode = q->inode;
	struct kiocb *iocb = q->iocb;
	size_t len = (size_t)q->n << PAGE_SHIFT;
	bool async = q->async;
	ssize_t ret;

	if (q->cow) {
		if (unlikely(hyb_test_err & 16))
			msleep(1500);
		q->err = hyb_switch(q);
	}
	if (!q->irq && inode->i_mapping->nrpages &&
	    invalidate_inode_pages2_range(inode->i_mapping, q->lblk, q->lblk + q->n - 1) &&
	    q->moved) {
		if (unlikely(hyb_test_err & 4))
			msleep(2);
		hyb_remap_cached(q);
		/*
		 * Clean now: written to the old block since, or never dirty.  The disk has our data, so
		 * the cache must not keep other.  Dirty: goes to the new block, stays.
		 */
		invalidate_inode_pages2_range(inode->i_mapping, q->lblk, q->lblk + q->n - 1);
	}
	if (q->resv)
		dquot_release_reservation_block(inode, q->resv);
	atomic64_sub(q->coming, &hyb_coming);
	srcu_up_read(&hyb_srcu, q->idx);
	if (q->usual) {
		STAT(S_USUAL, 1);
		hyb_close_row(inode->i_sb);	/* that way must find what we keep for later */
		if (async) {
			/* not under our dio count: it takes i_rwsem, whose holder may wait for that */
			INIT_WORK(&q->work, hyb_usual_work);
			inode_dio_end(inode);
			queue_work(hyb_usual_wq, &q->work);
			return -EIOCBQUEUED;
		}
		ret = 0;
	} else {
		if (q->err)
			STAT(S_ERR, 1);
		ret = q->err ?: len;
	}
	unpin_user_pages(q->pages, q->n);
	hyb_free_req(q);
	if (ret > 0)
		iocb->ki_pos += len;
	inode_dio_end(inode);
	if (ret > 0 && iocb_is_dsync(iocb))
		ret = generic_write_sync(iocb, ret);
	if (async)
		iocb->ki_complete(iocb, ret);
	return ret;
}

static void hyb_end_work(struct work_struct *w)
{
	hyb_end(container_of(w, struct hyb_req, work));
}

/* any context; q is gone afterwards */
static void hyb_data_done(struct hyb_req *q)
{
	if (!q->async)
		complete(&q->done);
	else if (q->cow || iocb_is_dsync(q->iocb) || q->inode->i_mapping->nrpages)
		queue_work(hyb_wq, &q->work);
	else {
		q->irq = true;		/* pages cached from here on: as iomap, too late to matter */
		hyb_end(q);
	}
}

/* ---- in place ---- */
static void hyb_inplace_step2(struct work_struct *w);
static bool hyb_whole_stripe(struct hyb_req *q);

static void hyb_inplace_put(struct hyb_req *q)
{
	if (!atomic_dec_and_test(&q->left))
		return;
	hyb_hold_end(&q->hold);
	hyb_hold_free(&q->hold);
	if (q->step == 1 && !q->err) {
		INIT_WORK(&q->work, hyb_inplace_step2);
		queue_work(hyb_kick_wq, &q->work);
		return;
	}
	if (q->queued)
		hyb_unbusy(q->n, NULL);
	hyb_data_done(q);
}

static void hyb_inplace_endio(struct bio *bio)
{
	struct hyb_req *q = bio->bi_private;

	if (bio->bi_status)
		WRITE_ONCE(q->err, blk_status_to_errno(bio->bi_status));
	bio_put(bio);
	hyb_inplace_put(q);
}

static struct bio *hyb_bio(struct super_block *sb, ext4_fsblk_t pblk, unsigned int n,
			   bio_end_io_t *fn, void *priv)
{
	struct bio *bio = bio_alloc(sb->s_bdev, n, REQ_OP_WRITE | REQ_SYNC | REQ_IDLE, GFP_NOFS);

	bio->bi_iter.bi_sector = pblk << (sb->s_blocksize_bits - 9);
	bio->bi_private = priv;
	bio->bi_end_io = fn;
	return bio;
}

static void hyb_place(struct hyb_req *q, ext4_fsblk_t pblk);

/* new data and no free stripe: any free blocks, near each other if possible; false = not enough */
static bool hyb_elsewhere(struct hyb_req *q)
{
	struct super_block *sb = q->inode->i_sb;
	unsigned int left = q->n, len, k;
	ext4_fsblk_t pblk;

	hyb_space_lock(sb);
	while (left) {
		len = 0;
		if (hyb_avail(sb) < left + atomic64_read(&EXT4_SB(sb)->s_resv_clusters))
			break;		/* what is left is promised to others */
		if (!sp.fail_any || !time_before(jiffies, sp.fail_any)) {
			len = ext4_mb_take_blocks(sb, sp.next_any, left, false, &pblk);
			sp.fail_any = len || left == 1 ? 0 : (jiffies + HZ / 10) | 1;
		}
		if (!len)
			len = ext4_mb_take_blocks(sb, sp.next_any, left, true, &pblk);
		if (!len)
			break;
		clean_bdev_aliases(sb->s_bdev, pblk, len);
		sp.next_any = pblk + len;
		for (k = 0; k < len; k++)
			hyb_place(q, pblk + k);
		left -= len;
	}
	mutex_unlock(&space_lock);
	STAT(S_NEW_ANY, 1);
	return !left;
}

static bool hyb_this_step(struct hyb_req *q, ext4_fsblk_t pblk)
{
	bool last = pblk % (geo_nd * HYB_CHUNK) >= (geo_nd - 1) * HYB_CHUNK;

	return !q->step || last == (q->step == 2);
}

/* what of q goes now, see q->step; the last put may free q */
static void hyb_inplace_go(struct hyb_req *q)
{
	const struct hyb_ext *ext = q->cow ? q->new : q->old;
	unsigned int i, k, pg = 0, n = q->cow ? q->nnew : q->nold;
	struct blk_plug plug;

	INIT_WORK(&q->work, hyb_end_work);
	atomic_set(&q->left, 1);
	blk_start_plug(&plug);
	for (i = 0; i < n; i++) {
		struct bio *bio = NULL;

		for (k = 0; k < ext[i].len; k++, pg++) {
			ext4_fsblk_t pblk = ext[i].pblk + k;

			if (!hyb_this_step(q, pblk)) {
				if (bio)
					submit_bio(bio);
				bio = NULL;
				continue;
			}
			if (!bio) {
				bio = hyb_bio(q->inode->i_sb, pblk, ext[i].len - k,
					      hyb_inplace_endio, q);
				atomic_inc(&q->left);
			}
			__bio_add_page(bio, q->pages[pg], PAGE_SIZE, 0);
		}
		if (bio)
			submit_bio(bio);
	}
	blk_finish_plug(&plug);
	hyb_inplace_put(q);
}

static void hyb_inplace_granted(struct work_struct *w)
{
	hyb_inplace_go(container_of(w, struct hyb_req, work));
}

/* never sleeps for others: the sender of all small writes comes here */
static void hyb_inplace_send(struct hyb_req *q)
{
	const struct hyb_ext *ext = q->cow ? q->new : q->old;
	unsigned int i, k, n = q->cow ? q->nnew : q->nold;

	/* new data beside old in a stripe counts too: together they could fill it */
	if (READ_ONCE(hyb_split)) {
		hyb_hold_init(&q->hold, q->n, GFP_NOFS | __GFP_NOFAIL);
		q->hold.small = q->small || q->cow;
		for (i = 0; i < n; i++)
			for (k = 0; k < ext[i].len; k++)
				if (hyb_this_step(q, ext[i].pblk + k))
					hyb_hold_add(&q->hold, ext[i].pblk + k);
	}
	INIT_WORK(&q->work, hyb_inplace_granted);
	if (hyb_hold_start(&q->hold, NULL, &q->work))
		hyb_inplace_go(q);
	else
		STAT(S_HELD, 1);	/* q may be gone */
}

static void hyb_inplace_step2(struct work_struct *w)
{
	struct hyb_req *q = container_of(w, struct hyb_req, work);

	q->step = 2;
	hyb_inplace_send(q);
}

static void hyb_inplace(struct hyb_req *q)
{
	q->cow = q->fresh;
	if (q->fresh && !hyb_elsewhere(q)) {
		q->err = -ENOSPC;
		atomic_set(&q->left, 1);
		hyb_inplace_put(q);
		return;
	}
	/*
	 * md keeps no record of a stripe that is overwritten whole: a cut in the middle, with a member
	 * missing, would cost the old data too.  In two steps both are partial stripes, and stashed.
	 */
	if (!q->fresh && READ_ONCE(hyb_split) && hyb_whole_stripe(q)) {
		q->step = 1;
		STAT(S_SPLIT, 1);
	}
	hyb_inplace_send(q);
}

/* ---- copy-on-write batches ---- */
static void hyb_batch_work(struct work_struct *w)
{
	struct hyb_batch *b = container_of(w, struct hyb_batch, work);
	unsigned int i = b->blocks, r, s;

	/* cells are counted run by run, chunk by chunk: the padding is the last ones */
	for (r = 0; r < b->nruns; i -= min(i, s * geo_nd), r++) {
		s = b->run[r].len;
		while (i < s * geo_nd) {
			ext4_mb_unreserve(b->sb, b->run[r].pblk + i / s * HYB_CHUNK + i % s, s - i % s);
			i += s - i % s;
		}
	}
	kfree(b);
}

static void hyb_batch_put(struct hyb_batch *b)
{
	struct hyb_req *q, *t;
	LIST_HEAD(reqs);
	int err;

	if (!atomic_dec_and_test(&b->left))
		return;
	if (b->queued)
		hyb_unbusy(b->blocks, b);
	list_splice(&b->reqs, &reqs);
	err = blk_status_to_errno(b->status);
	/* before the writers go on: an unmount flushes this work, it must be queued by then */
	if (b->pad)
		queue_work(hyb_wq, &b->work);
	else
		kfree(b);
	list_for_each_entry_safe(q, t, &reqs, list) {
		q->err = err;
		hyb_data_done(q);
	}
}

static void hyb_batch_endio(struct bio *bio)
{
	struct hyb_batch *b = bio->bi_private;

	if (bio->bi_status)
		b->status = bio->bi_status;
	bio_put(bio);
	hyb_batch_put(b);
}

/* one block of q goes to <pblk> */
static void hyb_place(struct hyb_req *q, ext4_fsblk_t pblk)
{
	struct hyb_ext *e = q->nnew ? &q->new[q->nnew - 1] : NULL;

	if (e && e->pblk + e->len == pblk) {
		/* never over the end of a block group: each group has its own bitmap */
		if (pblk % EXT4_BLOCKS_PER_GROUP(q->inode->i_sb)) {
			e->len++;
			return;
		}
		STAT(S_GROUP_END, 1);
	}
	if (q->nnew == ARRAY_SIZE(q->new1) && q->new == q->new1) {
		q->new = kmalloc_array(q->n, sizeof(*q->new), GFP_NOFS | __GFP_NOFAIL);
		memcpy(q->new, q->new1, sizeof(q->new1));
	}
	q->new[q->nnew].pblk = pblk;
	q->new[q->nnew++].len = 1;
}

static void hyb_batch_inplace(struct hyb_batch *b, int why)
{
	struct hyb_req *q, *t;

	if (b->queued) {	/* each write ends on its own now */
		spin_lock_irq(&bq.lock);
		bq.inflight--;
		bq.crowds -= b->crowd;
		spin_unlock_irq(&bq.lock);
	}
	list_for_each_entry_safe(q, t, &b->reqs, list) {
		STAT(why, 1);
		if (why == S_INP_PAD)
			STAT(S_INP_PAD_BLK, q->n);
		hyb_inplace(q);
	}
	kfree(b);
}

static void hyb_batch_cow(struct hyb_batch *b)
{
	unsigned int unit = geo_unit, need, s, c, k, i = 0, r;
	struct super_block *sb = b->sb;
	struct blk_plug plug;
	struct hyb_req *q;

	need = DIV_ROUND_UP(b->blocks, geo_nd * unit) * unit;
	b->pad = need * geo_nd - b->blocks;
	b->nruns = 0;
	while (need) {
		s = hyb_space(sb, need, &b->run[b->nruns].pblk);
		if (!s)
			break;
		b->run[b->nruns++].len = s;
		need -= s;
	}
	if (need) {
		while (b->nruns--)
			hyb_unspace(sb, b->run[b->nruns].pblk, b->run[b->nruns].len);
		hyb_batch_inplace(b, S_INP_SPACE);
		return;
	}
	STAT(S_BATCH, 1);
	STAT(S_STRIPE, (b->blocks + b->pad) / geo_nd);
	STAT(S_PAD_BLK, b->pad);

	INIT_WORK(&b->work, hyb_batch_work);
	atomic_set(&b->left, 1);
	b->status = 0;
	q = list_first_entry(&b->reqs, struct hyb_req, list);
	blk_start_plug(&plug);
	for (r = 0; r < b->nruns; r++) {
		bool whole = b->run[r].len == HYB_CHUNK;	/* one bio */
		struct bio *bio = NULL;

		s = b->run[r].len;
		for (c = 0; c < geo_nd; c++) {
			ext4_fsblk_t pblk = b->run[r].pblk + c * HYB_CHUNK;

			if (!bio)
				bio = hyb_bio(sb, pblk, whole ? s * geo_nd : s, hyb_batch_endio, b);
			for (k = 0; k < s; k++) {
				struct page *pg = ZERO_PAGE(0);

				if (&q->list != &b->reqs) {
					hyb_place(q, pblk + k);
					pg = q->pages[i++];
					if (i == q->n) {
						q = list_next_entry(q, list);
						i = 0;
					}
				}
				__bio_add_page(bio, pg, PAGE_SIZE, 0);
			}
			if (whole && c < geo_nd - 1)
				continue;
			atomic_inc(&b->left);
			submit_bio(bio);
			bio = NULL;
		}
	}
	blk_finish_plug(&plug);
	hyb_batch_put(b);
}

enum { P_NONE, P_COW, P_INPLACE };

/*
 * bq.lock held.  What of the waiting writes goes now, and how.  P_NONE only when nothing
 * waits or a partial-stripe write is on its way: its end comes here again.
 */
static int hyb_pick(struct hyb_batch *b)
{
	unsigned int sum = 0, best = 0, qn = geo_nd * geo_unit;
	uint pct = READ_ONCE(hyb_pad_pct);	/* once: two answers here could leave a write waiting for nobody */
	struct hyb_req *q, *t;
	int how = P_COW;
	bool within;

	if (list_empty(&bq.pending))
		return P_NONE;
	list_for_each_entry(q, &bq.pending, list) {
		if (sum + q->n > geo_nd * HYB_CHUNK)
			break;
		sum += q->n;
		if (sum % qn == 0)
			best = sum;
	}
	within = hyb_within(sum, pct);
	if (!best && within &&
	    (bq.inflight < hyb_batches || sum >= hyb_gather * qn || !bq.busy ||
	     /* two writers would only take turns, each alone in its stripe */
	     (hyb_lone && bq.inflight == 1 && !bq.crowds)))
		best = sum;
	/* too few blocks, with those on their way too, to become a batch: nobody to wait for */
	if (!best && !within && (!bq.busy || !hyb_within(min(sum + bq.busy, qn), pct))) {
		best = sum;
		how = P_INPLACE;
	}
	if (!best)
		return P_NONE;
	INIT_LIST_HEAD(&b->reqs);
	b->sb = list_first_entry(&bq.pending, struct hyb_req, list)->inode->i_sb;
	b->blocks = best;
	b->queued = true;
	bq.blocks -= best;
	bq.busy += best;
	bq.inflight++;
	list_for_each_entry_safe(q, t, &bq.pending, list) {
		if (!best)
			break;
		best -= q->n;
		list_move_tail(&q->list, &b->reqs);
	}
	b->crowd = !list_is_singular(&b->reqs);
	bq.crowds += b->crowd;
	return how;
}

static void hyb_run_queue(void)
{
	struct hyb_batch *b = NULL;
	int how;

	for (;;) {
		if (!b)
			b = kmalloc(sizeof(*b), GFP_NOFS | __GFP_NOFAIL);
		spin_lock_irq(&bq.lock);
		how = hyb_pick(b);
		spin_unlock_irq(&bq.lock);
		if (how == P_NONE)
			break;
		if (how == P_COW)
			hyb_batch_cow(b);
		else
			hyb_batch_inplace(b, S_INP_PAD);
		b = NULL;
	}
	kfree(b);
}

static void hyb_kick_fn(struct work_struct *w)
{
	hyb_run_queue();
}

static void hyb_submit(struct hyb_req *q)
{
	if (q->n % (geo_nd * geo_unit) == 0) {	/* whole stripes of its own */
		struct hyb_batch *b = kmalloc(sizeof(*b), GFP_NOFS | __GFP_NOFAIL);

		INIT_LIST_HEAD(&b->reqs);
		list_add(&q->list, &b->reqs);
		b->sb = q->inode->i_sb;
		b->blocks = q->n;
		b->queued = false;
		hyb_batch_cow(b);
		return;
	}
	q->queued = true;
	spin_lock_irq(&bq.lock);
	list_add_tail(&q->list, &bq.pending);
	bq.blocks += q->n;
	if (bq.busy)
		STAT(S_WAIT, 1);
	spin_unlock_irq(&bq.lock);
	hyb_run_queue();
}

/* the blocks from l on: > 0: mapped and written, 0: new data goes there, < 0: error */
static int hyb_map(struct inode *inode, struct ext4_map_blocks *map, ext4_lblk_t l, ext4_lblk_t end)
{
	int ret;

	memset(map, 0, sizeof(*map));
	map->m_lblk = l;
	map->m_len = end - l;
	ret = ext4_map_blocks(NULL, inode, map, 0);
	map->m_len = clamp(map->m_len, 1U, end - l);
	if (ret > 0 && (!(map->m_flags & EXT4_MAP_MAPPED) || (map->m_flags & EXT4_MAP_UNWRITTEN)))
		ret = 0;
	return ret;
}

static bool hyb_grows(struct inode *inode, ext4_lblk_t end)
{
	loff_t pos = (loff_t)end << PAGE_SHIFT;

	return pos > i_size_read(inode) || pos > READ_ONCE(EXT4_I(inode)->i_disksize);
}

/* nothing new in it: only blocks that are written already, inside the file */
static bool hyb_overwrite(struct inode *inode, ext4_lblk_t l, ext4_lblk_t end)
{
	struct ext4_map_blocks map;

	if (hyb_grows(inode, end))
		return false;
	for (; l < end; l += map.m_len)
		if (hyb_map(inode, &map, l, end) <= 0)
			return false;
	return true;
}

static bool hyb_has(struct hyb_req *q, ext4_fsblk_t b)
{
	unsigned int i;

	for (i = 0; i < q->nold; i++)
		if (b >= q->old[i].pblk && b < q->old[i].pblk + q->old[i].len)
			return true;
	return false;
}

/*
 * Would it overwrite a whole stripe where it is?  Small writes get there by our own placing.  md
 * keeps no record of a whole stripe, so after a cut in the middle and with a member missing the
 * old data, which was safe, could not be read any more, nor the new.
 */
static bool hyb_whole_stripe(struct hyb_req *q)
{
	unsigned int i, j, c;

	for (i = 0; i < q->nold; i++)
		for (j = 0; j < q->old[i].len; j++) {
			ext4_fsblk_t b = q->old[i].pblk + j;

			if (b % (geo_nd * HYB_CHUNK) >= HYB_CHUNK)
				continue;	/* only from the first chunk */
			for (c = 1; c < geo_nd && hyb_has(q, b + c * HYB_CHUNK); c++)
				;
			if (c == geo_nd)
				return true;
		}
	return false;
}

/* the blocks of q as they are now; 1 = not for us: whole rows, synced, or no space for new data */
static int hyb_lookup(struct hyb_req *q)
{
	unsigned int rowb = geo_nd * HYB_CHUNK;
	ext4_lblk_t l = q->lblk, end = l + q->n;
	bool rows = true;

	q->fresh = hyb_grows(q->inode, end);
	while (l < end) {
		struct ext4_map_blocks map;
		int err = hyb_map(q->inode, &map, l, end);

		if (err < 0)
			return err;
		if (!err) {
			q->fresh = true;
			if (!(map.m_flags & EXT4_MAP_UNWRITTEN))
				q->resv += map.m_len;
			l += map.m_len;
			continue;
		}
		if (q->nold == ARRAY_SIZE(q->old1) && q->old == q->old1) {
			q->old = kmalloc_array(q->n, sizeof(*q->old), GFP_KERNEL);
			if (!q->old) {
				q->old = q->old1;
				return -ENOMEM;
			}
			memcpy(q->old, q->old1, sizeof(q->old1));
		}
		if (map.m_pblk % rowb || map.m_len % rowb)
			rows = false;
		if (!q->small)
			q->small = hyb_small_extent(q->inode, l);
		q->old[q->nold].pblk = map.m_pblk;
		q->old[q->nold++].len = map.m_len;
		l += map.m_len;
	}
	if (q->fresh) {
		/* whole rows of the file: the allocator puts them on whole rows of the array */
		rows = q->lblk % rowb == 0 && q->n % rowb == 0;
		if (!READ_ONCE(hyb_new) || rows) {
			STAT(rows ? S_INP_ROW : S_SKIP, 1);
			return 1;
		}
		/* counted first, then looked: many at once must not all find the same space */
		atomic64_add(q->n, &hyb_coming);
		if (hyb_low_space(q->inode->i_sb)) {
			atomic64_sub(q->n, &hyb_coming);
			hyb_close_row(q->inode->i_sb);
			STAT(S_INP_SPACE, 1);
			return 1;
		}
		q->coming = q->n;
		STAT(S_NEW, 1);
		return 0;
	}
	if (rows) {
		STAT(S_INP_ROW, 1);
		return 1;
	}
	if (iocb_is_dsync(q->iocb) && !hyb_sync) {
		if (!hyb_whole_stripe(q)) {
			STAT(S_INP_SYNC, 1);
			return 1;
		}
		STAT(S_SYNC_COW, 1);
	}
	return 0;
}

/* for the promises to others: blocks that are taken, but still counted as free */
s64 ext4_hyb_taken(struct super_block *sb)
{
	return READ_ONCE(hyb_sb) == sb ? atomic64_read(&ext4_mb_taken) : 0;
}

/* the exact numbers, for the last answer: taken blocks count as dirty, and once */
void ext4_hyb_exact(struct super_block *sb, s64 *free, s64 *dirty)
{
	struct ext4_sb_info *sbi = EXT4_SB(sb);
	bool ours = READ_ONCE(hyb_sb) == sb;

	if (ours)
		write_lock(&ext4_mb_use_lock);
	*free = percpu_counter_sum_positive(&sbi->s_freeclusters_counter);
	*dirty = percpu_counter_sum_positive(&sbi->s_dirtyclusters_counter);
	if (ours) {
		*dirty += atomic64_read(&ext4_mb_taken);
		write_unlock(&ext4_mb_use_lock);
	}
}

/* without a lock: could this write be for us? */
bool ext4_hyb_wants(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	size_t len = iov_iter_count(from);

	if (!READ_ONCE(hyb_on))
		return false;
	if (!len || !IS_ALIGNED(iocb->ki_pos | len | iov_iter_alignment(from), PAGE_SIZE) ||
	    (iocb->ki_flags & (IOCB_ATOMIC | IOCB_APPEND)) || !user_backed_iter(from) ||
	    IS_ENCRYPTED(inode) || !ext4_test_inode_flag(inode, EXT4_INODE_EXTENTS) ||
	    ext4_has_inline_data(inode) || !ext4_should_order_data(inode) ||
	    !EXT4_I(inode)->jinode || !hyb_bind(inode->i_sb) ||
	    len >> PAGE_SHIFT > geo_nd * HYB_CHUNK) {
		STAT(S_SKIP, 1);
		return false;
	}
	return true;
}

/*
 * i_rwsem is held exclusive, by somebody who is going to look at the size of the file and to
 * change it: writes past the end that are on their way do that without the lock.
 */
void ext4_hyb_size_wait(struct inode *inode)
{
	if (READ_ONCE(hyb_sb) == inode->i_sb)
		inode_dio_wait(inode);
}

/*
 * Returns the bytes written, -EIOCBQUEUED, an error, or 0: write it the usual way.
 * i_rwsem is held, shared is enough.  Two writes of the same block at once: either may win.
 */
ssize_t ext4_hyb_write(struct kiocb *iocb, struct iov_iter *from)
{
	struct inode *inode = file_inode(iocb->ki_filp);
	size_t len = iov_iter_count(from);
	unsigned int n = len >> PAGE_SHIFT, got = 0;
	ext4_lblk_t lblk = iocb->ki_pos >> PAGE_SHIFT;
	struct hyb_req *q;
	ssize_t ret;
	int err;

	if (!ext4_hyb_wants(iocb, from))	/* again: the checks may have cut the length */
		return 0;
	if (iocb->ki_flags & IOCB_NOWAIT)
		return -EAGAIN;		/* io_uring comes again from where it may wait */
	/* new data needs a commit either way, an overwrite only if it moves; the big ones: hyb_lookup() */
	if (iocb_is_dsync(iocb) && !hyb_sync && n < geo_nd &&
	    hyb_overwrite(inode, lblk, lblk + n)) {
		STAT(S_INP_SYNC, 1);
		return 0;
	}
	q = kzalloc(sizeof(*q), GFP_KERNEL);
	if (!q)
		return -ENOMEM;
	q->inode = inode;
	q->iocb = iocb;
	q->lblk = lblk;
	q->n = n;
	q->old = q->old1;
	q->new = q->new1;
	hyb_hold_init(&q->hold, 0, 0);
	q->cow = true;
	q->async = !is_sync_kiocb(iocb);
	if (q->async)
		q->cred = get_current_cred();
	q->pages = n == 1 ? &q->page1 : kvmalloc_array(n, sizeof(*q->pages), GFP_KERNEL);
	init_completion(&q->done);
	INIT_WORK(&q->work, hyb_end_work);
	if (!q->pages) {
		put_cred(q->cred);
		kfree(q);
		return -ENOMEM;
	}
	/* pinned first: a page fault must not wait for a commit or hold up the frees */
	while (got < n) {
		struct page **pp = q->pages + got;
		size_t off;
		ssize_t b = iov_iter_extract_pages(from, &pp, (size_t)(n - got) << PAGE_SHIFT,
						   n - got, 0, &off);

		if (b <= 0) {
			err = b ?: -EFAULT;
			goto out;
		}
		got += b >> PAGE_SHIFT;
	}
	err = kiocb_invalidate_pages(iocb, len);
	if (err) {
		err = 1;		/* the usual way: iomap goes on as buffered I/O */
		goto out;
	}
	q->idx = srcu_down_read(&hyb_srcu);
	err = hyb_lookup(q);
	/* here, not in the switch: a worker does that, and the quota lets workers do anything */
	if (!err && q->resv)
		err = dquot_reserve_block(inode, q->resv);
	if (err) {
		atomic64_sub(q->coming, &hyb_coming);
		srcu_up_read(&hyb_srcu, q->idx);
		goto out;
	}
	if (hyb_test_hold_ms && n % (geo_nd * geo_unit) && get_random_u32_below(4) == 0)
		msleep(hyb_test_hold_ms);
	inode_dio_begin(inode);
	if (q->async) {
		hyb_submit(q);
		return -EIOCBQUEUED;
	}
	hyb_submit(q);
	wait_for_completion_io(&q->done);
	ret = hyb_end(q);
	if (!ret)
		iov_iter_revert(from, len);
	return ret;

out:
	iov_iter_revert(from, (size_t)got << PAGE_SHIFT);
	unpin_user_pages(q->pages, got);
	hyb_free_req(q);
	return err > 0 ? 0 : err;
}

/* ext4_put_super(), the journal is gone: nothing may be on its way to the allocator any more */
void ext4_hyb_umount(struct super_block *sb)
{
	if (READ_ONCE(hyb_sb) != sb)
		return;		/* never bound: nothing of it is anywhere here */
	srcu_barrier(&hyb_srcu);
	flush_workqueue(hyb_wq);
	mutex_lock(&space_lock);
	if (sp.sb == sb)
		memset(&sp, 0, sizeof(sp));	/* the reservations go with the buddy cache */
	mutex_unlock(&space_lock);
	mutex_lock(&hyb_bind_lock);
	if (hyb_sb == sb) {
		ext4_mb_unpin(sb);
		atomic64_set(&ext4_mb_taken, 0);	/* the rest of the open row */
		WRITE_ONCE(hyb_sb, NULL);
	}
	mutex_unlock(&hyb_bind_lock);
}

int __init ext4_hyb_init(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(hold_tab); i++)
		INIT_LIST_HEAD(&hold_tab[i]);
	hyb_wq = alloc_workqueue("ext4-hyb", WQ_MEM_RECLAIM | WQ_UNBOUND, 0);
	hyb_kick_wq = alloc_workqueue("ext4-hyb-kick", WQ_MEM_RECLAIM | WQ_UNBOUND | WQ_HIGHPRI, 0);
	hyb_usual_wq = alloc_workqueue("ext4-hyb-usual", WQ_UNBOUND, 0);
	if (hyb_wq && hyb_kick_wq && hyb_usual_wq)
		return 0;
	ext4_hyb_exit();
	return -ENOMEM;
}

void ext4_hyb_exit(void)
{
	srcu_barrier(&hyb_srcu);
	if (hyb_wq)
		destroy_workqueue(hyb_wq);
	if (hyb_kick_wq)
		destroy_workqueue(hyb_kick_wq);
	if (hyb_usual_wq)
		destroy_workqueue(hyb_usual_wq);
}
