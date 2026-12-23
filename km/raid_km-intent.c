// SPDX-License-Identifier: GPL-2.0
/*
 * raidkm intent log: a lean record of the stripes that may be torn, for a
 * dirty start with m members missing (two dark racks).
 *
 * Every write or discard bio gets one entry (array sector, length, seq) in
 * an open buffer.  The buffer goes out as one unit to every current log
 * device (FUA), one unit in flight at a time (self-clocking group commit).
 * When a unit is on every current device, every seq up to its last is
 * durable.  A stripe's member writes wait for its seq (ops_run_io holds
 * them; the stripe parks on conf->il_list until raid5d moves it back); the
 * direct row path waits in the submitter before its member writes.
 *
 * Release: an entry is dead once its bio has returned (the clone's end_io
 * is wrapped) and, with a volatile member cache, a member flush that started
 * after that has completed.  The floor (every seq below it is dead) rides in
 * every unit header; a unit's ring space is reused only once all its entries
 * are dead.
 *
 * Devices: mdadm --intent-log writes a header on each (array UUID, the log's
 * nonce, its index) and hands the list to the kernel at assembly (module
 * parameter intent_log, per array).  Which devices are current, and of which
 * log, is on the members' lost list (raidkm_lost_il_set): a device that
 * misses a unit -- absent at start, or a failed write -- stops being current
 * there before the write counts; with none left the log goes off and writes
 * go on without it.  A start trusts the log only from a current device.
 *
 * Recovery (a dirty start): every live entry's stripes are listed for the
 * missing members and settled (raidkm_il_list); the ranges stay in the held
 * block until md has resynced every member.  Then every other row is known
 * consistent, so a start with m members missing is allowed.
 *
 * Not supported: reshape (refused), REQ_NOWAIT (the entry's mempool and the
 * row-path wait may sleep), a declustered layout.
 *
 * Design: notes/md-kmec/intent-log-design-2026-11-29.md
 */
#include <linux/blkdev.h>
#include <linux/module.h>
#include <linux/crc32c.h>
#include <linux/workqueue.h>
#include <linux/mempool.h>
#include <linux/vmalloc.h>
#include <linux/sort.h>
#include <linux/delay.h>
#include <linux/hex.h>
#include "md.h"
#include "raid_km.h"
#include "raid_km_intent.h"
#include "raid_km_lost.h"

/*
 * The log devices of each array, by array UUID: mdadm --assemble/--create
 * writes "<uuid>=<dev>,<dev>,..." before it starts the array ("<uuid>=" drops
 * the entry).  The UUID is the superblock's set_uuid as 32 hex digits
 * (':' and '-' are ignored).  Reading lists the entries.
 *
 * An entry stays after the start, and after the array was stopped: a refused
 * start may be tried again with mdadm --run, which sends the devices again
 * only when mdadm.conf names them.  A new array in a full table takes the
 * entry of the array that started the longest time ago (a running array does
 * not need its entry), or, when none did, the one refused the longest time
 * ago.  One whose start has not been tried yet is never taken: that array
 * would start without its log.
 */
#define RK_IL_CFGS	32
static struct rk_il_cfg {
	u8	uuid[16];
	char	*devs;		/* kmalloc'ed; NULL = slot free */
	u64	tried;		/* rk_il_cfg_clock at the last start; 0 = none since it was given */
	bool	ran;		/* that start succeeded */
} rk_il_cfg[RK_IL_CFGS];
static u64 rk_il_cfg_clock;
static DEFINE_MUTEX(rk_il_cfg_lock);

static int rk_il_parse_uuid(const char *s, const char *end, u8 *uuid)
{
	int n = 0;

	for (; s < end; s++) {
		int v;

		if (*s == ':' || *s == '-' || *s == '.')
			continue;
		v = hex_to_bin(*s);
		if (v < 0 || n >= 32)
			return -EINVAL;
		if (n & 1)
			uuid[n / 2] |= v;
		else
			uuid[n / 2] = v << 4;
		n++;
	}
	return n == 32 ? 0 : -EINVAL;
}

static int rk_il_cfg_set(const char *val, const struct kernel_param *kp)
{
	const char *eq = strchr(val, '=');
	u8 uuid[16];
	char *devs;
	int i, free = -1, old = -1, ret;

	if (!eq || rk_il_parse_uuid(val, eq, uuid))
		return -EINVAL;
	/* sysfs cuts a write at one page: never store half a list */
	if (strlen(val) >= PAGE_SIZE - 1)
		return -E2BIG;
	devs = kstrdup(eq + 1, GFP_KERNEL);
	if (!devs)
		return -ENOMEM;
	strim(devs);
	mutex_lock(&rk_il_cfg_lock);
	for (i = 0; i < RK_IL_CFGS; i++) {
		if (rk_il_cfg[i].devs && !memcmp(rk_il_cfg[i].uuid, uuid, 16))
			break;
		if (free < 0 && !rk_il_cfg[i].devs)
			free = i;
		if (rk_il_cfg[i].devs && rk_il_cfg[i].tried &&
		    (old < 0 || rk_il_cfg[i].ran > rk_il_cfg[old].ran ||
		     (rk_il_cfg[i].ran == rk_il_cfg[old].ran &&
		      rk_il_cfg[i].tried < rk_il_cfg[old].tried)))
			old = i;
	}
	ret = 0;
	if (i == RK_IL_CFGS) {
		if (!devs[0])
			goto out;		/* nothing to drop */
		if (free < 0 && old >= 0) {
			free = old;
			if (!rk_il_cfg[old].ran)
				pr_warn("raidkm: intent log: the devices given for array %16phN, whose start failed, are dropped for another array\n",
					rk_il_cfg[old].uuid);
		}
		if (free < 0) {
			pr_warn("raidkm: intent log: devices given for %d arrays still to start; \"<uuid>=\" to the intent_log parameter drops one\n",
				RK_IL_CFGS);
			ret = -ENOSPC;
			goto out;
		}
		i = free;
	}
	memcpy(rk_il_cfg[i].uuid, uuid, 16);
	rk_il_cfg[i].tried = 0;
	rk_il_cfg[i].ran = false;
	kfree(rk_il_cfg[i].devs);
	rk_il_cfg[i].devs = NULL;
	if (devs[0]) {
		rk_il_cfg[i].devs = devs;
		devs = NULL;		/* the slot's now */
	}
out:
	mutex_unlock(&rk_il_cfg_lock);
	kfree(devs);
	return ret;
}

static int rk_il_cfg_get(char *buf, const struct kernel_param *kp)
{
	int i, n = 0;

	mutex_lock(&rk_il_cfg_lock);
	for (i = 0; i < RK_IL_CFGS; i++)
		if (rk_il_cfg[i].devs) {
			/* one page: an entry that does not fit is named, its
			 * list left out */
			if (n + 40 + strlen(rk_il_cfg[i].devs) >
			    PAGE_SIZE - 40 * RK_IL_CFGS)
				n += scnprintf(buf + n, PAGE_SIZE - n, "%16phN=...\n",
					       rk_il_cfg[i].uuid);
			else
				n += scnprintf(buf + n, PAGE_SIZE - n, "%16phN=%s\n",
					       rk_il_cfg[i].uuid,
					       rk_il_cfg[i].devs);
		}
	mutex_unlock(&rk_il_cfg_lock);
	return n;
}

/* module unload (or a failed load), the parameter's file gone */
static void rk_il_cfg_free(void *arg)
{
	int i;

	for (i = 0; i < RK_IL_CFGS; i++) {
		kfree(rk_il_cfg[i].devs);
		rk_il_cfg[i].devs = NULL;
	}
}

static const struct kernel_param_ops rk_il_cfg_ops = {
	.set = rk_il_cfg_set,
	.get = rk_il_cfg_get,
	.free = rk_il_cfg_free,
};
module_param_cb(intent_log, &rk_il_cfg_ops, NULL, 0644);
MODULE_PARM_DESC(intent_log,
		 "intent log devices per array: <uuid>=<dev>,<dev>,... (written by mdadm --intent-log)");

/* a copy of the array's device list (kfree it); NULL = none, or ERR_PTR */
static char *rk_il_cfg_find(const u8 *uuid)
{
	char *devs = NULL;
	int i;

	mutex_lock(&rk_il_cfg_lock);
	for (i = 0; i < RK_IL_CFGS; i++)
		if (rk_il_cfg[i].devs && !memcmp(rk_il_cfg[i].uuid, uuid, 16)) {
			devs = kstrdup(rk_il_cfg[i].devs, GFP_KERNEL);
			if (!devs)
				devs = ERR_PTR(-ENOMEM);
			break;
		}
	mutex_unlock(&rk_il_cfg_lock);
	return devs;
}

/* a start of the array was tried (@ok: and succeeded): its entry may go to
 * another array from now on */
void raidkm_il_start_done(struct mddev *mddev, bool ok)
{
	int i;

	mutex_lock(&rk_il_cfg_lock);
	for (i = 0; i < RK_IL_CFGS; i++)
		if (rk_il_cfg[i].devs &&
		    !memcmp(rk_il_cfg[i].uuid, mddev->uuid, 16)) {
			rk_il_cfg[i].tried = ++rk_il_cfg_clock;
			rk_il_cfg[i].ran = ok;
			break;
		}
	mutex_unlock(&rk_il_cfg_lock);
}

static unsigned int il_flush_ms = 50;
module_param(il_flush_ms, uint, 0644);
MODULE_PARM_DESC(il_flush_ms,
		 "intent log: flush members with a volatile cache this often while writing (release rule), 0 = never");

#define RK_IL_MAGIC	0x4c494b52	/* "RKIL" */
#define RK_IL_NPG	16
/* m + 1 devices in different racks (or servers): any m may be dark and one
 * is left.  A set of them is a u32 (rk_il_sbmask, the lost header). */
#define RK_IL_MAXDEV	(RAIDKM_MAX_M + 1)
static_assert(RK_IL_MAXDEV <= 32);
#define RK_IL_WSHIFT	8		/* seqs per release window: 256 */
#define RK_IL_NWIN	4096		/* windows in flight at most */
#define RK_IL_UQ	65536		/* units in the ring at most */
#define RK_IL_MIN_RING	(4ULL << 11)	/* sectors: 4 MiB (tests); use 64+ MiB */
/* the held block: a dirty start's live ranges, kept out of the ring until
 * md has resynced every member.  Two slots (A/B by gen) before the ring. */
#define RK_IL_HMAGIC	0x484b4952	/* "RIKH" */
#define RK_IL_HSLOT	256		/* pages per slot */
/* each device: its header (one page, written by mdadm), the held block's
 * two slots, then the ring */
#define RK_IL_SBMAGIC	0x53494b52	/* "RKIS" */
#define RK_IL_SB	((sector_t)1 << (PAGE_SHIFT - 9))
#define RK_IL_HSLOT0(slot) (RK_IL_SB + ((sector_t)(slot) * RK_IL_HSLOT << (PAGE_SHIFT - 9)))
#define RK_IL_HBASE	RK_IL_HSLOT0(2)

/* the device header, as mdadm writes it (mdadm/super1.c) */
struct rk_il_sb {
	__le32	magic;
	__le32	version;	/* 1 */
	__u8	uuid[16];	/* the array's set_uuid */
	__le32	nonce;		/* this log: every unit and held block carries it */
	__le32	idx;		/* 0..ndev-1 */
	__le32	ndev;
	__le32	pad;
	__le64	nsect;		/* the device's size when written */
	__le32	pad2;
	__le32	crc;		/* crc32c over this header, crc = 0 */
};

struct rk_il_hh {
	__le32	magic;
	__le32	id;
	__le64	gen;
	__le32	nr;
	__le32	dcrc;		/* over the ranges */
	__le32	crc;		/* over this header, crc = 0 */
	__le32	pad;
};

struct rk_il_hr {
	__le64	sector;
	__le32	sectors;
	__le32	pad;
};

#define RK_IL_HCAP	((RK_IL_HSLOT * PAGE_SIZE - sizeof(struct rk_il_hh)) / \
			 sizeof(struct rk_il_hr))

struct rk_il_hdr {
	__le32	magic;
	__le32	id;
	__le64	useq;
	__le64	first;
	__le64	last;
	__le64	floor;		/* every seq below it is dead */
	__le32	nent;
	__le32	dcrc;		/* over the entries */
	__le32	crc;		/* over this header, crc = 0 */
	__le32	pad;
};

struct rk_il_ent {
	__le64	sector;
	__le32	sectors;
	__le32	seqlo;
};

#define RK_IL_E0	((PAGE_SIZE - sizeof(struct rk_il_hdr)) / sizeof(struct rk_il_ent))
#define RK_IL_EP	(PAGE_SIZE / sizeof(struct rk_il_ent))
#define RK_IL_CAP	(RK_IL_E0 + (RK_IL_NPG - 1) * RK_IL_EP)

struct rk_il_buf {
	struct page	*pg[RK_IL_NPG];
	unsigned int	nent;
	u64		first, last;
};

struct rk_il {
	struct r5conf		*conf;
	spinlock_t		lock;
	u64			next;		/* last seq handed out */
	atomic64_t		durable;	/* every seq <= this is on disk */
	struct rk_il_buf	buf[2];
	int			open;		/* buffer taking entries */
	int			out;		/* buffer in flight */
	bool			busy;		/* a unit is in flight (or due) */
	bool			inflight;	/* a unit is out: no second one (lock) */
	sector_t		out_at;		/* the unit in flight: position, pages */
	unsigned int		out_npg;
	atomic_t		okc;		/* its copies that landed */
	struct file		*f[RK_IL_MAXDEV];
	int			ndev;
	u32			didx[RK_IL_MAXDEV];	/* each one's header index */
	u32			sb_ndev;	/* devices the log was made with */
	u64			sb_nsect;	/* the log's size on each (header) */
	/* not trusted at a dirty start: the log becomes current only once
	 * md has resynced every row (the crash before it is not in it) */
	bool			current_after_sync;
	u32			cur;		/* current devices, written to (bit per f[]) */
	u32			scan;		/* devices the start reads (bit per f[]) */
	atomic_t		uerr;		/* the unit in flight failed on these */
	bool			off;		/* no device left: no logging */
	/* off with the mask not saved, every member failed: nothing may be
	 * written to a member any more (a later start trusts the log) */
	bool			dead;
	struct work_struct	err_work;	/* a device dropped: on disk first */
	struct rk_il_dio {
		struct rk_il	*il;
		int		d;
	}			dio[RK_IL_MAXDEV];
	sector_t		nsect;		/* smallest device */
	sector_t		pos;
	u64			useq;
	u32			id;		/* the log's nonce */
	atomic_t		pending;
	wait_queue_head_t	wq;
	struct work_struct	submit_work;
	struct delayed_work	flush_work;
	bool			wc;		/* a member has a volatile cache */
	bool			stopping;
	atomic_t		wrote;
	atomic64_t		units, ents, pages, parks, waits, errs, flushes;

	/* release (all under lock but the counters) */
	atomic_t		win[RK_IL_NWIN]; /* bios not yet returned, per window */
	u64			fwin;		/* oldest window that may be live */
	u64			floor;		/* every seq < floor has returned */
	u64			ffloor;		/* ... and a member flush after that completed */
	u64			fl_snap;	/* floor when the flush in flight started */
	atomic_t		fl_pending;
	bool			room_wait;	/* the next unit waits for ring space */
	struct rk_il_uq {
		sector_t	pos;
		u64		last;
		unsigned int	npg;
	}			*uq;		/* units in the ring, oldest first */
	unsigned int		uq_head, uq_n;
	mempool_t		*trk_pool;
	atomic64_t		room_waits;

	/* recovery: the live entries the scan found (array sectors) */
	struct rk_il_range {
		sector_t	sector;
		unsigned int	sectors;
	}			*live;
	unsigned long		nlive, live_cap;
	bool			found;		/* a unit of this array was on a device */
	bool			keep;		/* the log on disk is not ours to end: no
						 * close unit (read-only start) */
	/* a dirty start's live ranges stay in the held block until md has
	 * resynced every member */
	bool			hold_on;
	u64			hgen;
	struct work_struct	release_work;
	/* a read-only dirty start: the held block and the settle wait for the
	 * first write (raidkm_il_note) */
	bool			ro_pending;
	struct work_struct	rw_work;
};

struct rk_il_trk {
	bio_end_io_t		*end_io;
	void			*private;
	struct rk_il		*il;
	u64			seq;
};

static struct rk_il_ent *rk_il_ent(struct rk_il_buf *b, unsigned int n)
{
	if (n < RK_IL_E0)
		return (struct rk_il_ent *)((char *)page_address(b->pg[0]) +
					    sizeof(struct rk_il_hdr)) + n;
	n -= RK_IL_E0;
	return (struct rk_il_ent *)page_address(b->pg[1 + n / RK_IL_EP]) +
	       n % RK_IL_EP;
}

static unsigned int rk_il_npages(unsigned int nent)
{
	if (nent <= RK_IL_E0)
		return 1;
	return 1 + DIV_ROUND_UP(nent - RK_IL_E0, RK_IL_EP);
}

/* the release floor: every seq below it has returned (lock held) */
static void rk_il_floor_locked(struct rk_il *il)
{
	u64 last = il->next >> RK_IL_WSHIFT;

	while (il->fwin <= last &&
	       !atomic_read(&il->win[il->fwin % RK_IL_NWIN])) {
		if (il->fwin == last) {
			/* every seq handed out so far has returned */
			il->floor = max(il->floor, il->next + 1);
			return;
		}
		il->fwin++;
	}
	il->floor = max(il->floor, il->fwin << RK_IL_WSHIFT);
}

/* the floor a unit may carry and reuse space by */
static u64 rk_il_relfloor_locked(struct rk_il *il)
{
	return il->wc ? il->ffloor : il->floor;
}

/* the old entries die once md has resynced every member: their torn
 * stripes are whole again (lock held) */
static void rk_il_hold_check_locked(struct rk_il *il)
{
	struct mddev *mddev = il->conf->mddev;

	if (il->hold_on && READ_ONCE(mddev->recovery_cp) == MaxSector &&
	    !READ_ONCE(mddev->degraded) &&
	    !test_bit(MD_RECOVERY_RUNNING, &mddev->recovery) &&
	    !READ_ONCE(il->stopping)) {
		il->hold_on = false;
		queue_work(system_wq, &il->release_work);
	}
}

static void rk_il_done(struct rk_il *il, u64 seq)
{
	atomic_dec(&il->win[(seq >> RK_IL_WSHIFT) % RK_IL_NWIN]);
	/* pairs with rk_il_submit_fn: it publishes room_wait, then reads
	 * the windows again -- one of us sees the other */
	smp_mb__after_atomic();
	if (unlikely(READ_ONCE(il->room_wait))) {
		if (il->wc)	/* space comes back with the next member flush */
			mod_delayed_work(system_wq, &il->flush_work, 0);
		else
			queue_work(system_highpri_wq, &il->submit_work);
	}
}

static void rk_il_bio_end(struct bio *bio)
{
	struct rk_il_trk *t = bio->bi_private;
	struct rk_il *il = t->il;
	u64 seq = t->seq;

	bio->bi_end_io = t->end_io;
	bio->bi_private = t->private;
	mempool_free(t, il->trk_pool);
	rk_il_done(il, seq);
	bio->bi_end_io(bio);
}

/* the entry @seq dies when @bio (md's clone of the write) returns */
void raidkm_il_track(struct r5conf *conf, struct bio *bio, u64 seq)
{
	struct rk_il *il = conf->il;
	struct rk_il_trk *t;

	if (!seq)
		return;			/* the log is off */
	t = mempool_alloc(il->trk_pool, GFP_NOIO);
	t->end_io = bio->bi_end_io;
	t->private = bio->bi_private;
	t->il = il;
	t->seq = seq;
	bio->bi_private = t;
	bio->bi_end_io = rk_il_bio_end;
}

/* room for @need sectors in the ring: the position, or -1 (lock held) */
static sector_t rk_il_room_locked(struct rk_il *il, sector_t need)
{
	u64 rel = rk_il_relfloor_locked(il);
	sector_t head, tail = il->pos;

	while (il->uq_n && il->uq[il->uq_head].last < rel) {
		il->uq_head = (il->uq_head + 1) % RK_IL_UQ;
		il->uq_n--;
	}
	if (!il->uq_n)
		return tail + need <= il->nsect ? tail : 0;
	if (il->uq_n == RK_IL_UQ)
		return (sector_t)-1;
	head = il->uq[il->uq_head].pos;
	if (tail > head)	/* live: [head, tail) */
		return tail + need <= il->nsect ? tail :
		       (need <= head ? 0 : (sector_t)-1);
	/* wrapped, live: [head, end) + [0, tail) */
	return tail + need <= head ? tail : (sector_t)-1;
}

/* the CRC over a unit's @nent entries, in the pages from its header's */
static u32 rk_il_ent_crc(struct page **pg, unsigned int nent)
{
	unsigned int done = 0, k = 0;
	u32 c = 0;

	while (done < nent) {
		unsigned int cap = k ? RK_IL_EP : RK_IL_E0;
		unsigned int nn = min(nent - done, cap);
		char *base = (char *)page_address(pg[k]) +
			     (k ? 0 : sizeof(struct rk_il_hdr));

		c = crc32c(c, base, nn * sizeof(struct rk_il_ent));
		done += nn;
		k++;
	}
	return c;
}

static void rk_il_endio(struct bio *bio);

/* the unit in flight (buf[out]) to every device */
static void rk_il_unit_done(struct rk_il *il);

static void rk_il_issue(struct rk_il *il)
{
	struct rk_il_buf *b = &il->buf[il->out];
	unsigned int i, d;

	u32 cur = READ_ONCE(il->cur);	/* once: a drop may change it */

	/* never with no device: a drop to none happens with a unit in
	 * flight and turns the log off before the next one -- but if it
	 * did, the unit would wait for ever: count it written, log off */
	if (WARN_ON_ONCE(!cur)) {
		WRITE_ONCE(il->off, true);
		rk_il_unit_done(il);
		return;
	}
	atomic_set(&il->okc, 0);
	atomic_set(&il->uerr, 0);
	atomic_set(&il->pending, hweight32(cur));
	for (d = 0; d < il->ndev; d++) {
		struct bio *bio;

		if (!(cur & BIT(d)))
			continue;
		bio = bio_alloc(file_bdev(il->f[d]), il->out_npg,
				REQ_OP_WRITE | REQ_SYNC | REQ_FUA, GFP_NOIO);
		bio->bi_iter.bi_sector = RK_IL_HBASE + il->out_at;
		bio->bi_private = &il->dio[d];
		bio->bi_end_io = rk_il_endio;
		for (i = 0; i < il->out_npg; i++)
			__bio_add_page(bio, b->pg[i], PAGE_SIZE, 0);
		submit_bio(bio);
	}
}

/* the unit in flight is on every live device: its seqs are durable */
static void rk_il_unit_done(struct rk_il *il)
{
	struct rk_il_buf *b = &il->buf[il->out];
	unsigned long fl;

	/* one unit in flight at a time and seqs go out in order: every seq
	 * up to this unit's last is now on a device.  No device left: the
	 * log is off and nothing waits for it any more. */
	atomic64_set_release(&il->durable, READ_ONCE(il->off) ? U64_MAX : b->last);
	b->nent = 0;
	b->first = b->last = 0;
	/* parked stripes: raid5d moves the ones now due back.  Pairs with
	 * do_release_stripe(): it parks, then re-reads durable; we publish
	 * durable, then look at the list -- one of us sees the other. */
	smp_mb();
	if (!list_empty_careful(&il->conf->il_list))
		md_wakeup_thread(il->conf->mddev->thread);

	/* the last touch of il, under its lock: raidkm_il_free takes it
	 * before freeing */
	spin_lock_irqsave(&il->lock, fl);
	il->inflight = false;
	if (il->buf[il->open].nent)
		queue_work(system_highpri_wq, &il->submit_work);
	else
		il->busy = false;
	wake_up_all(&il->wq);
	spin_unlock_irqrestore(&il->lock, fl);
}

/* the header indexes of the devices in @live (bits per f[]) */
static u32 rk_il_sbmask(struct rk_il *il, u32 live)
{
	u32 m = 0;
	int d;

	for (d = 0; d < il->ndev; d++)
		if (live & BIT(d))
			m |= BIT(il->didx[d]);
	return m;
}

/* the mask the members' lost list should hold for @cur (raidkm_lost_il_set):
 * none while a log not trusted at a dirty start waits for md's resync */
static u32 rk_il_ondisk(struct rk_il *il, u32 cur)
{
	return il->current_after_sync ? 0 : rk_il_sbmask(il, cur);
}

/* @bad stop being current: on the members first (@sync; else with the
 * first write), then here.  Only ever clears bits, under the lock: a
 * device that missed a write never comes back within a run. */
static int rk_il_drop(struct rk_il *il, u32 bad, bool sync)
{
	u32 live;
	int ret;

	spin_lock_irq(&il->lock);
	live = il->cur & ~bad;
	spin_unlock_irq(&il->lock);
	ret = raidkm_lost_il_set(il->conf, il->id, rk_il_ondisk(il, live), !sync);
	if (ret)
		return ret;
	spin_lock_irq(&il->lock);
	il->cur &= ~bad;
	live = il->cur;
	spin_unlock_irq(&il->lock);
	if (!live)
		WRITE_ONCE(il->off, true);
	return 0;
}

static unsigned int il_test_dead_ms;
module_param(il_test_dead_ms, uint, 0644);
MODULE_PARM_DESC(il_test_dead_ms,
		 "TESTING ONLY: wait this long between finding every member failed and letting the waiting writes go (a test brings the devices back meanwhile)");

/* no member left to write to: the array is gone (a host that lost every
 * path), and a write that went on now could reach no disk */
static bool rk_il_no_members(struct r5conf *conf)
{
	int i;

	for (i = 0; i < conf->raid_disks; i++) {
		struct md_rdev *rd = READ_ONCE(conf->disks[i].rdev);
		struct md_rdev *rr = READ_ONCE(conf->disks[i].replacement);

		if ((rd && !test_bit(Faulty, &rd->flags)) ||
		    (rr && !test_bit(Faulty, &rr->flags)))
			return false;
	}
	return true;
}

/*
 * A unit failed on some devices.  They miss it, so they stop being
 * current -- on the members' lost list before the unit counts as written
 * (a start that found only them would trust a log without it), also when
 * stopping.  None left: the log goes off (current on none), and writes go
 * on without it.
 */
static void rk_il_err_fn(struct work_struct *work)
{
	struct rk_il *il = container_of(work, struct rk_il, err_work);
	struct r5conf *conf = il->conf;
	u32 bad = atomic_read(&il->uerr);

	pr_err("md/raid:%s: intent log: device(s) 0x%x failed a write: %s\n",
	       mdname(conf->mddev), rk_il_sbmask(il, bad),
	       (READ_ONCE(il->cur) & ~bad) ? "dropped from the log" :
	       "no log device left, the log is off (a dirty start with more than half of m members missing will be refused)");
	while (rk_il_drop(il, bad, true)) {
		/* not recorded, so a later start still trusts the log -- and
		 * may: the writes it misses reached no member */
		if (rk_il_no_members(conf)) {
			pr_err("md/raid:%s: intent log: every member failed, the log is off\n",
			       mdname(conf->mddev));
			if (il_test_dead_ms)
				msleep(il_test_dead_ms);
			spin_lock_irq(&il->lock);
			il->cur = 0;
			spin_unlock_irq(&il->lock);
			/* before the waiters go: the stripes find the members
			 * Faulty (ops_run_io), the row path picked its members
			 * before it waited and looks here */
			smp_store_release(&il->dead, true);
			WRITE_ONCE(il->off, true);
			break;
		}
		pr_err_ratelimited("md/raid:%s: intent log: cannot record the dropped device on the members; writes wait\n",
				   mdname(conf->mddev));
		msleep(1000);
	}
	rk_il_unit_done(il);
}

static void rk_il_endio(struct bio *bio)
{
	struct rk_il_dio *dio = bio->bi_private;
	struct rk_il *il = dio->il;

	if (bio->bi_status) {
		atomic64_inc(&il->errs);
		atomic_or(BIT(dio->d), &il->uerr);
	} else {
		atomic_inc(&il->okc);
	}
	bio_put(bio);
	if (!atomic_dec_and_test(&il->pending))
		return;
	if (atomic_read(&il->uerr)) {
		queue_work(system_long_wq, &il->err_work);
		return;
	}
	rk_il_unit_done(il);
}

static void rk_il_submit_fn(struct work_struct *work)
{
	struct rk_il *il = container_of(work, struct rk_il, submit_work);
	struct rk_il_buf *b;
	struct rk_il_hdr *h;
	unsigned int npg;
	sector_t need;

	sector_t at;
	u64 floor;

	spin_lock_irq(&il->lock);
	/* one unit out at a time: a kick that raced with the one now in
	 * flight is done by its completion */
	if (il->inflight) {
		spin_unlock_irq(&il->lock);
		return;
	}
	b = &il->buf[il->open];
	if (b->nent && READ_ONCE(il->off)) {
		b->nent = 0;		/* log off: its entries need no unit */
		b->first = b->last = 0;
	}
	if (!b->nent) {
		il->busy = false;
		il->room_wait = false;
		wake_up_all(&il->wq);
		spin_unlock_irq(&il->lock);
		return;
	}
	npg = rk_il_npages(b->nent);
	need = (sector_t)npg << (PAGE_SHIFT - 9);
	rk_il_floor_locked(il);
	rk_il_hold_check_locked(il);
	at = rk_il_room_locked(il, need);
	if (at == (sector_t)-1) {
		/* say we wait, then look again: a bio returning in between
		 * either sees room_wait or its window count is read here
		 * (rk_il_done) */
		if (!il->room_wait)
			atomic64_inc(&il->room_waits);
		WRITE_ONCE(il->room_wait, true);
		smp_mb();
		rk_il_floor_locked(il);
		at = rk_il_room_locked(il, need);
	}
	if (at == (sector_t)-1) {
		/* a returning bio (or, volatile caches, the next member
		 * flush) frees space and requeues us; busy stays set */
		spin_unlock_irq(&il->lock);
		/* volatile caches: space comes back with a flush -- now */
		if (il->wc && !READ_ONCE(il->stopping))
			mod_delayed_work(system_wq, &il->flush_work, 0);
		return;
	}
	il->room_wait = false;
	floor = rk_il_relfloor_locked(il);
	/* under the lock: the next unit may be placed before we return */
	il->pos = at + need;
	{
		struct rk_il_uq *u = &il->uq[(il->uq_head + il->uq_n) % RK_IL_UQ];

		u->pos = at;
		u->npg = npg;
		u->last = b->last;
		il->uq_n++;
	}
	/* the other buffer is idle and empty: the unit before was done */
	il->out = il->open;
	il->open ^= 1;
	il->inflight = true;
	il->out_at = at;
	il->out_npg = npg;
	spin_unlock_irq(&il->lock);
	wake_up_all(&il->wq);	/* room again for writers that found it full */

	h = page_address(b->pg[0]);
	h->magic = cpu_to_le32(RK_IL_MAGIC);
	h->id = cpu_to_le32(il->id);
	h->useq = cpu_to_le64(++il->useq);
	h->first = cpu_to_le64(b->first);
	h->last = cpu_to_le64(b->last);
	h->floor = cpu_to_le64(floor);
	h->nent = cpu_to_le32(b->nent);
	h->dcrc = cpu_to_le32(rk_il_ent_crc(b->pg, b->nent));
	h->pad = 0;
	h->crc = 0;
	h->crc = cpu_to_le32(crc32c(0, h, sizeof(*h)));

	atomic64_inc(&il->units);
	atomic64_add(b->nent, &il->ents);
	atomic64_add(npg, &il->pages);
	rk_il_issue(il);
}

u64 raidkm_il_note(struct r5conf *conf, sector_t sector, unsigned int sectors)
{
	struct rk_il *il = conf->il;
	struct rk_il_buf *b;
	struct rk_il_ent *e;
	unsigned long fl;
	bool kick = false;
	u64 seq;

	if (READ_ONCE(il->off))
		return 0;		/* no log device left: nothing to wait for */
	/* the first write after a read-only dirty start: from a worker
	 * (its I/O would sit on current->bio_list here) */
	if (unlikely(READ_ONCE(il->ro_pending))) {
		queue_work(system_wq, &il->rw_work);
		wait_event(il->wq, !READ_ONCE(il->ro_pending));
	}

	for (;;) {
		spin_lock_irqsave(&il->lock, fl);
		b = &il->buf[il->open];
		if (((il->next + 1) >> RK_IL_WSHIFT) - il->fwin >= RK_IL_NWIN - 1)
			rk_il_floor_locked(il);
		if (b->nent < RK_IL_CAP &&
		    ((il->next + 1) >> RK_IL_WSHIFT) - il->fwin < RK_IL_NWIN - 1)
			break;
		spin_unlock_irqrestore(&il->lock, fl);
		atomic64_inc(&il->waits);
		/* a full buffer empties when its unit goes; a span of 1M
		 * seqs in flight would need a returning bio (not woken: poll) */
		wait_event_timeout(il->wq,
			READ_ONCE(il->buf[READ_ONCE(il->open)].nent) < RK_IL_CAP,
			HZ / 100);
	}
	seq = ++il->next;
	atomic_inc(&il->win[(seq >> RK_IL_WSHIFT) % RK_IL_NWIN]);
	e = rk_il_ent(b, b->nent++);
	e->sector = cpu_to_le64(sector);
	e->sectors = cpu_to_le32(sectors);
	e->seqlo = cpu_to_le32((u32)seq);
	if (!b->first)
		b->first = seq;
	b->last = seq;
	if (!il->busy) {
		il->busy = true;
		kick = true;
	}
	spin_unlock_irqrestore(&il->lock, fl);
	/* never from here: inside md's make_request a bio would sit on
	 * current->bio_list (and the row path waits for this unit) */
	if (kick)
		queue_work(system_highpri_wq, &il->submit_work);
	if (il->wc && !atomic_read(&il->wrote))
		atomic_set(&il->wrote, 1);
	return seq;
}

u64 raidkm_il_durable(struct r5conf *conf)
{
	return atomic64_read_acquire(&conf->il->durable);
}

/* after raidkm_il_wait(): no member may be written */
bool raidkm_il_dead(struct r5conf *conf)
{
	return smp_load_acquire(&conf->il->dead);
}

void raidkm_il_wait(struct r5conf *conf, u64 seq)
{
	struct rk_il *il = conf->il;

	if (atomic64_read_acquire(&il->durable) >= seq)
		return;
	atomic64_inc(&il->waits);
	wait_event(il->wq, atomic64_read_acquire(&il->durable) >= seq);
}

/* the start may trust the log (il->found = trusted, raidkm_il_init): the
 * members' lost list names this log, and a present device was current
 * through the last session -- so every write since the log was last made
 * current is in it.  A log the lost list never recorded (new, re-made,
 * or out of date) is not trusted, units or not. */
bool raidkm_il_start_ok(struct r5conf *conf)
{
	return conf->il && conf->il->found;
}

/* a whole resync ended: a log not trusted at the start is current now */
void raidkm_il_resynced(struct r5conf *conf)
{
	struct rk_il *il = conf->il;

	if (!il || !il->current_after_sync || READ_ONCE(il->off))
		return;
	if (raidkm_lost_il_set(conf, il->id, rk_il_sbmask(il, READ_ONCE(il->cur)),
			       false))
		return;		/* stays not current; the next resync tries again */
	il->current_after_sync = false;
	pr_info("md/raid:%s: intent log: resync done, the log is current\n",
		mdname(conf->mddev));
}

/* the live ranges, for raidkm_il_list(); then dropped */
unsigned long raidkm_il_live(struct r5conf *conf, unsigned long i,
			     sector_t *sector, unsigned int *sectors)
{
	struct rk_il *il = conf->il;

	if (!il || i >= il->nlive)
		return 0;
	*sector = il->live[i].sector;
	*sectors = il->live[i].sectors;
	return il->nlive - i;
}

void raidkm_il_live_done(struct r5conf *conf)
{
	struct rk_il *il = conf->il;

	kvfree(il->live);
	il->live = NULL;
	il->nlive = il->live_cap = 0;
}

void raidkm_il_count_park(struct r5conf *conf)
{
	atomic64_inc(&conf->il->parks);
}

/* release rule with volatile member caches: an entry may only die after a
 * flush that completed after its writes.  The prototype has no release,
 * but pays the flushes, so the cost is measured. */
struct rk_il_fl {
	struct rk_il	*il;
	struct md_rdev	*rdev;
};

static void rk_il_flush_endio(struct bio *bio)
{
	struct rk_il_fl *f = bio->bi_private;
	struct rk_il *il = f->il;

	unsigned long fl;

	rdev_dec_pending(f->rdev, f->rdev->mddev);
	kfree(f);
	bio_put(bio);
	/* the count drops under the lock: raidkm_il_free takes it before
	 * freeing, so this is the last touch of il */
	spin_lock_irqsave(&il->lock, fl);
	if (atomic_dec_and_test(&il->fl_pending)) {
		il->ffloor = max(il->ffloor, il->fl_snap);
		if (il->room_wait)
			queue_work(system_highpri_wq, &il->submit_work);
		wake_up_all(&il->wq);
	}
	spin_unlock_irqrestore(&il->lock, fl);
}

static void rk_il_flush_fn(struct work_struct *work)
{
	struct rk_il *il = container_of(to_delayed_work(work), struct rk_il,
					flush_work);
	struct r5conf *conf = il->conf;
	bool go;
	int i;

	spin_lock_irq(&il->lock);
	rk_il_floor_locked(il);
	rk_il_hold_check_locked(il);
	/* one flush in flight at a time; one is due after writes, or while
	 * returned entries still wait for it */
	go = !atomic_read(&il->fl_pending) &&
	     (atomic_xchg(&il->wrote, 0) || il->ffloor < il->floor);
	if (go) {
		il->fl_snap = il->floor;
		atomic_set(&il->fl_pending, 1);	/* ours, dropped below */
	}
	spin_unlock_irq(&il->lock);
	if (go) {
		atomic64_inc(&il->flushes);
		for (i = 0; i < conf->raid_disks; i++) {
			struct md_rdev *rdev;
			struct rk_il_fl *f;
			struct bio *bio;

			rcu_read_lock();
			rdev = rcu_dereference(conf->disks[i].rdev);
			if (rdev && !test_bit(Faulty, &rdev->flags))
				atomic_inc(&rdev->nr_pending);
			else
				rdev = NULL;
			rcu_read_unlock();
			if (!rdev)
				continue;
			f = kmalloc(sizeof(*f), GFP_NOIO | __GFP_NOFAIL);
			f->il = il;
			f->rdev = rdev;
			bio = bio_alloc(rdev->bdev, 0,
					REQ_OP_WRITE | REQ_PREFLUSH, GFP_NOIO);
			bio->bi_private = f;
			bio->bi_end_io = rk_il_flush_endio;
			atomic_inc(&il->fl_pending);
			submit_bio(bio);
		}
		/* our reference: the last completion publishes ffloor */
		spin_lock_irq(&il->lock);
		if (atomic_dec_and_test(&il->fl_pending)) {
			il->ffloor = max(il->ffloor, il->fl_snap);
			if (il->room_wait)
				queue_work(system_highpri_wq, &il->submit_work);
			wake_up_all(&il->wq);
		}
		spin_unlock_irq(&il->lock);
	}
	if (!READ_ONCE(il->stopping) && READ_ONCE(il_flush_ms))
		schedule_delayed_work(&il->flush_work,
				      msecs_to_jiffies(READ_ONCE(il_flush_ms)));
}

static int rk_il_rw(struct block_device *bdev, sector_t sector,
		    struct page **pg, unsigned int n, blk_opf_t op)
{
	struct bio *bio = bio_alloc(bdev, n, op, GFP_KERNEL);
	unsigned int i;
	int ret;

	bio->bi_iter.bi_sector = sector;
	for (i = 0; i < n; i++)
		__bio_add_page(bio, pg[i], PAGE_SIZE, 0);
	ret = submit_bio_wait(bio);
	bio_put(bio);
	return ret;
}

static bool rk_il_hdr_ok(struct rk_il *il, struct rk_il_hdr *h)
{
	struct rk_il_hdr c = *h;

	if (le32_to_cpu(h->magic) != RK_IL_MAGIC ||
	    le32_to_cpu(h->id) != il->id ||
	    le32_to_cpu(h->nent) > RK_IL_CAP)
		return false;
	c.crc = 0;
	return crc32c(0, &c, sizeof(c)) == le32_to_cpu(h->crc);
}

#define RK_IL_SCAN_PG	256		/* read the ring 1 MiB at a time */

static int rk_il_live_add(struct rk_il *il, sector_t sector,
			  unsigned int sectors);

struct rk_il_su {
	u64		useq, last;
	sector_t	pos;
	unsigned int	npg;
};

static int rk_il_su_cmp(const void *a, const void *b)
{
	const struct rk_il_su *x = a, *y = b;

	return x->useq < y->useq ? -1 : x->useq > y->useq;
}

/*
 * Recovery: read every device's ring, find the units of this array, and
 * collect the live entries -- seq >= the highest floor any unit carries --
 * from every device's copy (a unit is taken once, by its useq).  A unit is
 * read whole (the window moves to its header when it would be cut); one
 * whose entries do not match their CRC was torn by the crash, so it never
 * landed on every device and none of its writes went out: skipped.  Any
 * read or allocation failure fails the start.
 */
static int rk_il_scan(struct rk_il *il)
{
	struct r5conf *conf = il->conf;
	struct page **pg = kcalloc(RK_IL_SCAN_PG, sizeof(*pg), GFP_KERNEL);
	u64 maxfloor = 0, maxseq = 0, live = 0, livesect = 0, nunits = 0;
	u64 maxuseq = 0, torn = 0, out_of_range = 0;
	sector_t lim = (sector_t)conf->mddev->dev_sectors *
		       (conf->raid_disks - conf->m);
	struct rk_il_su *su = vmalloc(sizeof(*su) * RK_IL_UQ);
	struct xarray seen;
	unsigned int nsu = 0;
	int d, i, ret = 0;

	xa_init(&seen);
	if (!pg || !su) {
		ret = -ENOMEM;
		goto out;
	}
	for (i = 0; i < RK_IL_SCAN_PG; i++) {
		pg[i] = alloc_page(GFP_KERNEL);
		if (!pg[i]) {
			ret = -ENOMEM;
			goto out;
		}
	}
	/* pass 1: floor and newest seq over every device (headers only) */
	for (d = 0; d < il->ndev; d++) {
		struct block_device *bdev = file_bdev(il->f[d]);
		sector_t s;

		if (!(il->scan & BIT(d)))
			continue;

		for (s = 0; s < il->nsect; s += RK_IL_SCAN_PG << (PAGE_SHIFT - 9)) {
			unsigned int n = min_t(sector_t, RK_IL_SCAN_PG,
					       (il->nsect - s) >> (PAGE_SHIFT - 9));

			ret = rk_il_rw(bdev, RK_IL_HBASE + s, pg, n, REQ_OP_READ);
			if (ret)
				goto out;
			for (i = 0; i < n; i++) {
				struct rk_il_hdr *h = page_address(pg[i]);

				if (!rk_il_hdr_ok(il, h))
					continue;
				nunits++;
				maxfloor = max(maxfloor, le64_to_cpu(h->floor));
				maxseq = max(maxseq, le64_to_cpu(h->last));
				maxuseq = max(maxuseq, le64_to_cpu(h->useq));
			}
		}
	}
	/* pass 2: the live entries, every device, every unit once */
	for (d = 0; d < il->ndev; d++) {
		struct block_device *bdev = file_bdev(il->f[d]);
		sector_t s = 0;

		if (!(il->scan & BIT(d)))
			continue;

		while (s < il->nsect) {
			unsigned int n = min_t(sector_t, RK_IL_SCAN_PG,
					       (il->nsect - s) >> (PAGE_SHIFT - 9));

			ret = rk_il_rw(bdev, RK_IL_HBASE + s, pg, n, REQ_OP_READ);
			if (ret)
				goto out;
			for (i = 0; i < n; ) {
				struct rk_il_hdr *h = page_address(pg[i]);
				unsigned int np, ne, j;
				struct rk_il_buf b;
				u64 first, useq;

				if (!rk_il_hdr_ok(il, h)) {
					i++;
					continue;
				}
				ne = le32_to_cpu(h->nent);
				np = ne ? rk_il_npages(ne) : 1;
				if (i + np > n && i) {
					break;	/* read again from this header */
				} else if (i + np > n) {
					i++;	/* cannot be whole: not a unit */
					continue;
				}
				useq = le64_to_cpu(h->useq);
				if (xa_load(&seen, useq)) {
					i += np;
					continue;
				}
				if (ne && rk_il_ent_crc(pg + i, ne) !=
				    le32_to_cpu(h->dcrc)) {
					torn++;
					i++;
					continue;
				}
				ret = xa_err(xa_store(&seen, useq, xa_mk_value(1),
						      GFP_KERNEL));
				if (ret)
					goto out;
				if (nsu < RK_IL_UQ) {
					su[nsu].useq = useq;
					su[nsu].last = le64_to_cpu(h->last);
					su[nsu].pos = s + ((sector_t)i << (PAGE_SHIFT - 9));
					su[nsu].npg = np;
					nsu++;
				}
				first = le64_to_cpu(h->first);
				for (j = 0; j < np; j++)
					b.pg[j] = pg[i + j];
				for (j = 0; j < ne; j++) {
					struct rk_il_ent *e = rk_il_ent(&b, j);
					sector_t es = le64_to_cpu(e->sector);
					unsigned int el = le32_to_cpu(e->sectors);

					if (first + j < maxfloor)
						continue;
					if (!el || es >= lim || el > lim - es) {
						out_of_range++;
						continue;
					}
					live++;
					livesect += el;
					ret = rk_il_live_add(il, es, el);
					if (ret)
						goto out;
				}
				i += np;
			}
			s += (sector_t)i << (PAGE_SHIFT - 9);
		}
	}
out:
	for (i = 0; pg && i < RK_IL_SCAN_PG; i++)
		if (pg[i])
			__free_page(pg[i]);
	kfree(pg);
	xa_destroy(&seen);
	if (ret) {
		vfree(su);
		pr_err("md/raid:%s: intent log scan failed (%d): not started\n",
		       mdname(conf->mddev), ret);
		return ret;
	}
	il->found = nunits > 0;
	il->next = maxseq;
	il->floor = il->ffloor = maxseq + 1;
	il->fwin = (maxseq + 1) >> RK_IL_WSHIFT;
	il->useq = maxuseq;
	/* continue after the newest unit (the live ranges are moved to the
	 * held block, so the ring may be reused from here) */
	if (nsu) {
		sort(su, nsu, sizeof(*su), rk_il_su_cmp, NULL);
		il->pos = su[nsu - 1].pos +
			  ((sector_t)su[nsu - 1].npg << (PAGE_SHIFT - 9));
		if (il->pos >= il->nsect)
			il->pos = 0;
	}
	vfree(su);
	pr_info("md/raid:%s: intent log scan: %llu unit copies, floor %llu, newest %llu, live entries %llu (%llu sectors), torn units %llu, bad entries %llu\n",
		mdname(conf->mddev), nunits, maxfloor, maxseq, live, livesect,
		torn, out_of_range);
	return 0;
}

static int rk_il_live_add(struct rk_il *il, sector_t sector,
			  unsigned int sectors)
{
	if (il->nlive == il->live_cap) {
		unsigned long c = max(1024UL, il->live_cap * 2);
		struct rk_il_range *nr = kvrealloc(il->live, sizeof(*nr) * c,
						   GFP_KERNEL);

		if (!nr)
			return -ENOMEM;
		il->live = nr;
		il->live_cap = c;
	}
	il->live[il->nlive].sector = sector;
	il->live[il->nlive].sectors = sectors;
	il->nlive++;
	return 0;
}

static struct page **rk_il_hpages(void)
{
	struct page **pg = kcalloc(RK_IL_HSLOT, sizeof(*pg), GFP_KERNEL);
	int i;

	for (i = 0; pg && i < RK_IL_HSLOT; i++) {
		pg[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!pg[i]) {
			while (i--)
				__free_page(pg[i]);
			kfree(pg);
			return NULL;
		}
	}
	return pg;
}

static void rk_il_hpages_free(struct page **pg)
{
	int i;

	for (i = 0; pg && i < RK_IL_HSLOT; i++)
		__free_page(pg[i]);
	kfree(pg);
}

static struct rk_il_hr *rk_il_hr(struct page **pg, unsigned int n)
{
	size_t off = sizeof(struct rk_il_hh) + (size_t)n * sizeof(struct rk_il_hr);

	return (struct rk_il_hr *)((char *)page_address(pg[off / PAGE_SIZE]) +
				   off % PAGE_SIZE);
}

static u32 rk_il_hdcrc(struct page **pg, unsigned int nr)
{
	size_t len = sizeof(struct rk_il_hh) + (size_t)nr * sizeof(struct rk_il_hr);
	size_t off = sizeof(struct rk_il_hh);
	u32 c = 0;

	while (off < len) {
		size_t l = min(len - off, PAGE_SIZE - off % PAGE_SIZE);

		c = crc32c(c, (char *)page_address(pg[off / PAGE_SIZE]) +
			   off % PAGE_SIZE, l);
		off += l;
	}
	return c;
}

/* the held block's ranges join il->live; the newest gen is remembered */
static int rk_il_held_load(struct rk_il *il)
{
	struct page **pg = rk_il_hpages(), **best = NULL;
	u64 bgen = 0;
	int d, slot, ret = 0;
	unsigned int i, nr;

	if (!pg)
		return -ENOMEM;
	for (d = 0; d < il->ndev && !ret; d++)
		for (slot = 0; slot < 2; slot++) {
			struct rk_il_hh *h, c;

			if (!(il->scan & BIT(d)) ||
			    rk_il_rw(file_bdev(il->f[d]), RK_IL_HSLOT0(slot),
				     pg, RK_IL_HSLOT, REQ_OP_READ))
				continue;
			h = page_address(pg[0]);
			c = *h;
			c.crc = 0;
			if (le32_to_cpu(h->magic) != RK_IL_HMAGIC ||
			    le32_to_cpu(h->id) != il->id ||
			    le32_to_cpu(h->nr) > RK_IL_HCAP ||
			    crc32c(0, &c, sizeof(c)) != le32_to_cpu(h->crc) ||
			    rk_il_hdcrc(pg, le32_to_cpu(h->nr)) !=
			    le32_to_cpu(h->dcrc) ||
			    (best && le64_to_cpu(h->gen) <= bgen))
				continue;
			bgen = le64_to_cpu(h->gen);
			if (!best) {
				best = rk_il_hpages();
				if (!best) {
					ret = -ENOMEM;
					break;
				}
			}
			for (i = 0; i < RK_IL_HSLOT; i++)
				memcpy(page_address(best[i]),
				       page_address(pg[i]), PAGE_SIZE);
		}
	if (best) {
		nr = le32_to_cpu(((struct rk_il_hh *)page_address(best[0]))->nr);
		il->hgen = bgen;
		for (i = 0; i < nr && !ret; i++)
			ret = rk_il_live_add(il,
					     le64_to_cpu(rk_il_hr(best, i)->sector),
					     le32_to_cpu(rk_il_hr(best, i)->sectors));
		if (nr)
			pr_info("md/raid:%s: intent log: held block gen %llu: %u ranges of an earlier crash\n",
				mdname(il->conf->mddev), bgen, nr);
	}
	rk_il_hpages_free(best);
	rk_il_hpages_free(pg);
	return ret;
}

/* write the held block (gen + 1) with @nr ranges of il->live, every device */
static int rk_il_held_write(struct rk_il *il, unsigned int nr)
{
	struct page **pg = rk_il_hpages();
	struct rk_il_hh *h;
	unsigned int i, np;
	u64 gen = il->hgen + 1;
	int d, ret = 0;
	u32 good = 0, cur;

	if (!pg)
		return -ENOMEM;
	h = page_address(pg[0]);
	for (i = 0; i < nr; i++) {
		rk_il_hr(pg, i)->sector = cpu_to_le64(il->live[i].sector);
		rk_il_hr(pg, i)->sectors = cpu_to_le32(il->live[i].sectors);
	}
	h->magic = cpu_to_le32(RK_IL_HMAGIC);
	h->id = cpu_to_le32(il->id);
	h->gen = cpu_to_le64(gen);
	h->nr = cpu_to_le32(nr);
	h->dcrc = cpu_to_le32(rk_il_hdcrc(pg, nr));
	h->crc = 0;
	h->crc = cpu_to_le32(crc32c(0, h, sizeof(*h)));
	np = DIV_ROUND_UP(sizeof(*h) + (size_t)nr * sizeof(struct rk_il_hr),
			  PAGE_SIZE);
	cur = READ_ONCE(il->cur);
	for (d = 0; d < il->ndev; d++) {
		if (!(cur & BIT(d)))
			continue;
		if (!rk_il_rw(file_bdev(il->f[d]), RK_IL_HSLOT0(gen & 1),
			      pg, np, REQ_OP_WRITE | REQ_SYNC | REQ_FUA))
			good |= BIT(d);
	}
	/* a device that missed it stops being current (at start: with the
	 * first write; running: now) */
	if (good && good != cur &&
	    rk_il_drop(il, cur & ~good, il->conf->il != NULL))
		good = 0;
	if (good)
		il->hgen = gen;
	else
		ret = -EIO;
	rk_il_hpages_free(pg);
	return ret;
}

/* a read-only dirty start went read-write: keep the crash's live ranges
 * in the held block and settle their stripes before the first write */
static void rk_il_rw_fn(struct work_struct *work)
{
	struct rk_il *il = container_of(work, struct rk_il, rw_work);
	int ret;

	/* once: every first writer queues it, and queue_work() on a running
	 * item queues it again -- a second run would find the ranges gone
	 * (nlive 0) and publish an empty held block */
	if (!READ_ONCE(il->ro_pending))
		return;
	ret = il->nlive > RK_IL_HCAP ? -ENOSPC : rk_il_held_write(il, il->nlive);
	if (!ret) {
		il->hold_on = true;
		il->keep = false;
		ret = raidkm_il_list(il->conf);
	}
	if (ret) {
		/* the next start with more than m/2 missing must not trust the log */
		il->found = false;
		pr_err("md/raid:%s: intent log: could not keep the last crash's ranges (%d)\n",
		       mdname(il->conf->mddev), ret);
	}
	WRITE_ONCE(il->ro_pending, false);
	wake_up_all(&il->wq);
}

static void rk_il_release_fn(struct work_struct *work)
{
	struct rk_il *il = container_of(work, struct rk_il, release_work);

	if (!rk_il_held_write(il, 0))
		pr_info("md/raid:%s: intent log: resync done, the earlier crash's ranges are released\n",
			mdname(il->conf->mddev));
}

/* clean stop: one header-only unit says every entry is dead */
static void rk_il_close_unit(struct rk_il *il)
{
	struct r5conf *conf = il->conf;
	struct rk_il_hdr *h;
	struct page *pg;
	sector_t at;
	u64 floor;
	int d, i;

	/* read-only: nothing was written, and the entries a dirty start
	 * found are still live for the next start */
	if (il->keep || conf->mddev->ro || READ_ONCE(il->off))
		return;

	if (il->wc)
		for (i = 0; i < conf->raid_disks; i++) {
			struct md_rdev *rdev = conf->disks[i].rdev;

			if (rdev && !test_bit(Faulty, &rdev->flags))
				blkdev_issue_flush(rdev->bdev);
		}

	spin_lock_irq(&il->lock);
	rk_il_floor_locked(il);
	rk_il_hold_check_locked(il);
	il->ffloor = il->floor;		/* flushed above */
	floor = rk_il_relfloor_locked(il);	/* held: the old entries stay */
	at = rk_il_room_locked(il, PAGE_SIZE >> 9);
	spin_unlock_irq(&il->lock);
	if (at == (sector_t)-1)
		return;			/* full: the next start lists more */
	pg = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!pg)
		return;
	h = page_address(pg);
	h->magic = cpu_to_le32(RK_IL_MAGIC);
	h->id = cpu_to_le32(il->id);
	h->useq = cpu_to_le64(++il->useq);
	h->first = cpu_to_le64(il->next + 1);
	h->last = cpu_to_le64(il->next);
	h->floor = cpu_to_le64(floor);
	h->nent = 0;
	h->dcrc = 0;
	h->pad = 0;
	h->crc = 0;
	h->crc = cpu_to_le32(crc32c(0, h, sizeof(*h)));
	for (d = 0; d < il->ndev; d++)
		if ((il->cur & BIT(d)) &&
		    rk_il_rw(file_bdev(il->f[d]), RK_IL_HBASE + at, &pg, 1,
			     REQ_OP_WRITE | REQ_SYNC | REQ_FUA))
			atomic64_inc(&il->errs);
	__free_page(pg);
}

static void rk_il_close(struct rk_il *il)
{
	int i, j;

	for (i = 0; i < il->ndev; i++)
		fput(il->f[i]);
	mempool_destroy(il->trk_pool);
	vfree(il->uq);
	kvfree(il->live);
	for (j = 0; j < 2; j++)
		for (i = 0; i < RK_IL_NPG; i++)
			if (il->buf[j].pg[i])
				__free_page(il->buf[j].pg[i]);
	kfree(il);
}

/* the array runs without its log: no device is current any more */
static int rk_il_untrust(struct r5conf *conf, const char *why)
{
	u32 nonce, mask;

	if (!conf->lost)
		return 0;
	raidkm_lost_il_get(conf, &nonce, &mask);
	if (!mask)
		return 0;
	pr_warn("md/raid:%s: intent log: %s: running without it; until the log is current again a dirty start with more than half of m members missing is refused\n",
		mdname(conf->mddev), why);
	return raidkm_lost_il_set(conf, nonce, 0, true);
}

/* open @path and check its header against this array: 0, or -errno */
static int rk_il_open_dev(struct rk_il *il, const char *path, struct page *pg)
{
	struct mddev *mddev = il->conf->mddev;
	struct rk_il_sb *sb = page_address(pg), c;
	struct file *f;
	u32 idx;
	int d, ret;

	if (il->ndev == RK_IL_MAXDEV)
		return -E2BIG;
	f = bdev_file_open_by_path(path, BLK_OPEN_READ | BLK_OPEN_WRITE |
				   BLK_OPEN_EXCL, il, NULL);
	if (IS_ERR(f))
		return PTR_ERR(f);
	ret = rk_il_rw(file_bdev(f), 0, &pg, 1, REQ_OP_READ);
	if (ret)
		goto bad;
	c = *sb;
	c.crc = 0;
	ret = -EINVAL;
	if (le32_to_cpu(sb->magic) != RK_IL_SBMAGIC ||
	    le32_to_cpu(sb->version) != 1 ||
	    crc32c(0, &c, sizeof(c)) != le32_to_cpu(sb->crc) ||
	    memcmp(sb->uuid, mddev->uuid, 16) ||
	    le32_to_cpu(sb->ndev) > RK_IL_MAXDEV ||
	    le32_to_cpu(sb->idx) >= le32_to_cpu(sb->ndev) || !sb->nonce)
		goto bad;		/* not a log device of this array */
	idx = le32_to_cpu(sb->idx);
	if (il->ndev && le32_to_cpu(sb->nonce) != il->id)
		goto bad;		/* another log of this array */
	for (d = 0; d < il->ndev; d++)
		if (il->didx[d] == idx)
			goto bad;	/* the same device twice */
	if (il->ndev && le64_to_cpu(sb->nsect) != il->sb_nsect)
		goto bad;		/* headers of different logs */
	if (le64_to_cpu(sb->nsect) > bdev_nr_sectors(file_bdev(f)))
		goto bad;		/* smaller than the log it says it holds */
	il->sb_nsect = le64_to_cpu(sb->nsect);
	il->id = le32_to_cpu(sb->nonce);
	il->sb_ndev = le32_to_cpu(sb->ndev);
	il->didx[il->ndev] = idx;
	il->dio[il->ndev].il = il;
	il->dio[il->ndev].d = il->ndev;
	il->f[il->ndev++] = f;
	/* the log's size from its header (the smallest device when it was
	 * made): the same ring whichever devices are present */
	il->nsect = round_down(il->sb_nsect, PAGE_SIZE >> 9);
	return 0;
bad:
	fput(f);
	return ret;
}

int raidkm_il_init(struct r5conf *conf)
{
	struct mddev *mddev = conf->mddev;
	struct rk_il *il;
	char *buf, *p, *tok;
	struct page *sbpg;
	u32 lnonce = 0, lmask = 0;
	/* bit 17 is part of the declustered g field: no intent log there */
	bool dcl = raidkm_layout_is_dcl(mddev->new_layout);
	bool trusted, has_bit = conf->level == RAID_KM_LEVEL && !dcl &&
		(mddev->new_layout & RAIDKM_LAYOUT_INTENT);
	int i, j, d, ret = 0;

	buf = rk_il_cfg_find(mddev->uuid);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	if (!buf || !*skip_spaces(buf)) {
		kfree(buf);
		return has_bit ? rk_il_untrust(conf, "no log devices given") : 0;
	}
	if (dcl || conf->dcl) {
		pr_warn("md/raid:%s: intent log: not supported with a declustered layout, devices ignored\n",
			mdname(mddev));
		kfree(buf);
		return 0;
	}
	if (!conf->lost) {
		pr_err("md/raid:%s: intent log: needs the lost list (--lost-list)\n",
		       mdname(mddev));
		kfree(buf);
		return -EINVAL;
	}
	il = kzalloc(sizeof(*il), GFP_KERNEL);
	sbpg = alloc_page(GFP_KERNEL);
	if (!il || !sbpg) {
		kfree(il);
		if (sbpg)
			__free_page(sbpg);
		kfree(buf);
		return -ENOMEM;
	}
	il->conf = conf;
	spin_lock_init(&il->lock);
	init_waitqueue_head(&il->wq);
	INIT_WORK(&il->submit_work, rk_il_submit_fn);
	INIT_DELAYED_WORK(&il->flush_work, rk_il_flush_fn);
	INIT_WORK(&il->release_work, rk_il_release_fn);
	INIT_WORK(&il->rw_work, rk_il_rw_fn);
	INIT_WORK(&il->err_work, rk_il_err_fn);
	il->nsect = MaxSector;
	il->floor = il->ffloor = 1;
	il->uq = vzalloc(sizeof(*il->uq) * RK_IL_UQ);
	il->trk_pool = mempool_create_kmalloc_pool(256, sizeof(struct rk_il_trk));
	if (!il->uq || !il->trk_pool) {
		ret = -ENOMEM;
		goto fail;
	}
	if (mddev->reshape_position != MaxSector) {
		pr_err("md/raid:%s: intent log: not supported during a reshape\n",
		       mdname(mddev));
		ret = -EINVAL;
		goto fail;
	}
	for (j = 0; j < 2; j++)
		for (i = 0; i < RK_IL_NPG; i++) {
			il->buf[j].pg[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
			if (!il->buf[j].pg[i]) {
				ret = -ENOMEM;
				goto fail;
			}
		}

	/* every listed device that is this array's log; the others are
	 * left out (a dark rack's device is simply not there) */
	p = strim(buf);
	while ((tok = strsep(&p, ", \n")) != NULL) {
		int r;

		if (!*tok)
			continue;
		r = rk_il_open_dev(il, tok, sbpg);
		if (r)
			pr_warn("md/raid:%s: intent log device %s: %s (%d), left out\n",
				mdname(mddev), tok,
				r == -EINVAL ? "not a log device of this array" :
				"cannot open", r);
	}
	if (!il->ndev || il->nsect <= RK_IL_HBASE + RK_IL_MIN_RING) {
		ret = rk_il_untrust(conf, il->ndev ? "log devices too small" :
				    "no usable log device");
		goto fail_soft;
	}
	il->nsect -= RK_IL_HBASE;	/* the header and the held block's slots */
	il->cur = BIT(il->ndev) - 1;

	/* trust the log only from a device that was current through the
	 * last session (the members' lost list says which) */
	raidkm_lost_il_get(conf, &lnonce, &lmask);
	trusted = lnonce == il->id && (lmask & rk_il_sbmask(il, il->cur));
	for (d = 0; d < il->ndev; d++)
		if (!trusted || (lmask & BIT(il->didx[d])))
			il->scan |= BIT(d);

	for (i = 0; i < conf->raid_disks; i++) {
		struct md_rdev *rdev = conf->disks[i].rdev;

		if (rdev && bdev_write_cache(rdev->bdev))
			il->wc = true;
	}
	ret = rk_il_scan(il);
	if (ret)
		goto fail;
	if (rk_il_held_load(il))
		trusted = false;
	il->found = trusted;
	if (!trusted && lmask)
		pr_warn("md/raid:%s: intent log: no device present was current (log 0x%x, current 0x%x): not trusted for this start\n",
			mdname(mddev), il->id, lmask);
	if (il->nlive) {
		if (mddev->ro) {
			/* nothing written now: the held block and the settle
			 * come with the first write (rk_il_rw_fn) */
			il->keep = true;
			il->ro_pending = true;
		} else if (il->nlive > RK_IL_HCAP || rk_il_held_write(il, il->nlive)) {
			pr_err("md/raid:%s: intent log: cannot keep %lu live ranges\n",
			       mdname(mddev), il->nlive);
			ret = -ENOSPC;
			goto fail;
		} else {
			il->hold_on = true;
		}
	}
	/* from here every write is on every device present: they are the
	 * current ones -- on the members before the first write.  Not when
	 * the log was not trusted and the array is dirty: the torn stripes of
	 * the crash before are not in it, so it is current only once md has
	 * resynced (raidkm_il_resynced) */
	if (!trusted && (mddev->recovery_cp != MaxSector ||
			 conf->lost->dirty_cp != MaxSector)) {
		il->current_after_sync = true;
		ret = raidkm_lost_il_set(conf, il->id, 0, true);
	} else {
		ret = raidkm_lost_il_set(conf, il->id,
					 rk_il_sbmask(il, il->cur), true);
	}
	if (ret) {
		pr_err("md/raid:%s: intent log: cannot record its devices (%d)\n",
		       mdname(mddev), ret);
		goto fail;
	}
	conf->il = il;
	if (il->wc && il_flush_ms)
		schedule_delayed_work(&il->flush_work,
				      msecs_to_jiffies(il_flush_ms));
	pr_info("md/raid:%s: intent log 0x%x on %d of %u devices%s%s\n",
		mdname(mddev), il->id, il->ndev, il->sb_ndev,
		trusted ? "" : " (not trusted for this start)",
		il->wc ? ", member flushes every il_flush_ms" : "");
	__free_page(sbpg);
	kfree(buf);
	return 0;
fail_soft:
	/* no usable device: the array runs without the log */
fail:
	rk_il_close(il);
	__free_page(sbpg);
	kfree(buf);
	return ret;
}

void raidkm_il_free(struct r5conf *conf)
{
	struct rk_il *il = conf->il;

	if (!il)
		return;
	WRITE_ONCE(il->stopping, true);
	cancel_delayed_work_sync(&il->flush_work);
	flush_work(&il->release_work);
	flush_work(&il->rw_work);
	flush_work(&il->err_work);
	/* a member flush of ours may still be out: it touches il */
	wait_event(il->wq, !atomic_read(&il->fl_pending));
	/* every write has returned: a unit held back for ring space (volatile
	 * caches wait for a flush) goes once this flush lets the floor up */
	if (il->wc) {
		struct r5conf *c = il->conf;
		int i;

		for (i = 0; i < c->raid_disks; i++) {
			struct md_rdev *rdev = c->disks[i].rdev;

			if (rdev && !test_bit(Faulty, &rdev->flags))
				blkdev_issue_flush(rdev->bdev);
		}
		spin_lock_irq(&il->lock);
		rk_il_floor_locked(il);
		il->ffloor = il->floor;
		spin_unlock_irq(&il->lock);
	}
	if (READ_ONCE(il->room_wait))
		queue_work(system_highpri_wq, &il->submit_work);
	wait_event(il->wq, !READ_ONCE(il->busy));
	flush_work(&il->submit_work);
	/* a submit that read stopping == false before it was set may have
	 * queued these again: once more, now that submit is done */
	cancel_delayed_work_sync(&il->flush_work);
	flush_work(&il->release_work);
	flush_work(&il->err_work);
	wait_event(il->wq, !atomic_read(&il->fl_pending));
	rk_il_close_unit(il);
	/* every completion's last touch of il is under its lock */
	spin_lock_irq(&il->lock);
	spin_unlock_irq(&il->lock);
	pr_info("md/raid:%s: intent log: units %lld entries %lld pages %lld parks %lld waits %lld flushes %lld room_waits %lld errors %lld; next %llu floor %llu ffloor %llu units live %u\n",
		mdname(conf->mddev), atomic64_read(&il->units),
		atomic64_read(&il->ents), atomic64_read(&il->pages),
		atomic64_read(&il->parks), atomic64_read(&il->waits),
		atomic64_read(&il->flushes), atomic64_read(&il->room_waits),
		atomic64_read(&il->errs), il->next, il->floor, il->ffloor,
		il->uq_n);
	conf->il = NULL;
	rk_il_close(il);
}
