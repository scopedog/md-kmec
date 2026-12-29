/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _RAID5_H
#define _RAID5_H

#include <linux/raid/xor.h>
#include <linux/dmaengine.h>
#include <linux/local_lock.h>
#include <linux/log2.h>

#include "raid_km_reshape.h"

/*
 * md core API that differs by kernel: the compat shim (force-included) may
 * define these; the defaults are the 6.12-era md core's own calls.  7.0
 * (compat-ubuntu2604.h) dropped md_done_sync()'s ok argument, the resize
 * init argument and mddev->recovery_disabled.
 */
#ifndef raidkm_md_done_sync
#define raidkm_md_done_sync(mddev, sectors, ok)				\
	md_done_sync((mddev), (sectors), (ok))
#endif
#ifndef raidkm_bitmap_resize
#define raidkm_bitmap_resize(mddev, blocks, chunksize, init)		\
	(mddev)->bitmap_ops->resize((mddev), (blocks), (chunksize), (init))
#endif
#ifndef raidkm_recovery_disabled_snapshot
#define raidkm_recovery_disabled_snapshot(conf, mddev)			\
	((conf)->recovery_disabled = (mddev)->recovery_disabled)
#define raidkm_recovery_disabled_init(conf, mddev)			\
	((conf)->recovery_disabled = (mddev)->recovery_disabled - 1)
#define raidkm_recovery_can_remove(mddev, conf)				\
	((mddev)->recovery_disabled != (conf)->recovery_disabled)
#define raidkm_recovery_add_busy(mddev, conf)				\
	((mddev)->recovery_disabled == (conf)->recovery_disabled)
#endif
#include "raid_km_dcl.h"	/* struct dcl_geom: the declustered dual-geometry
				 * stripe keys below deref conf->prev_dcl */

/*
 * md personality level for raid_km.  Chosen to not collide with
 * stock raid4 (4), raid5 (5), raid6 (6), or the prototype kmec (70).
 */
#define RAID_KM_LEVEL	71

/*
 * "Wants raid6-style P+Q math" predicate.  Until the k+m
 * generalization replaces raid6_call with ISA-L EC primitives,
 * raid_km arrays at level 71 use the same XOR-based math as raid6.
 * Use this whenever a check like `level == 6` is asking "do we
 * have a Q parity disk / do raid6 math?" rather than "is this the
 * raid6 personality specifically?".
 */
static inline bool is_raid6_math(int level)
{
	return level == 6 || level == RAID_KM_LEVEL;
}

/*
 * raid_km redesign: maximum m supported by this build.  Dispatch by m:
 *   m == 2          raid6_call P+Q hardware (byte-identical to ISA-L)
 *   3 <= m <= 3     ISA-L ec_encode_data_* over a Vandermonde RS matrix
 *                   (gf_gen_rs_matrix) — keeps the m=2 raid6 equivalence
 *                   and is MDS at these small k+m
 *   4 <= m          ISA-L ec_encode_data_* over a Cauchy matrix
 *                   (gf_gen_cauchy1_matrix) — guaranteed MDS where
 *                   Vandermonde's k x k submatrices can go singular
 * Above RAIDKM_MAX_M is rejected at create time.  Capped so k + m stays
 * within RAIDKM_MAX_STRIPE_DISKS.
 */
#define RAIDKM_MAX_M	16	/* parity cap; kept small by design — it sizes the
				 * per-stripe [RAIDKM_MAX_M] arrays (ppl_pages in
				 * struct stripe_head, failed_num in stripe_head_state) */
#define RAIDKM_VANDERMONDE_MAX_M	3

/*
 * raid_km redesign: layout selector packed into mddev->layout.
 *
 * For raidkm (level 71) mddev->layout does NOT hold an ALGORITHM_* value
 * (those are raid5/6 specific); instead the low byte carries the parity
 * count m and one high bit selects the parity-placement layout:
 *
 *   bits [7:0]  m, the parity count (2..RAIDKM_MAX_M)
 *   bit  8      RAIDKM_LAYOUT_ROTATING — clear: fixed PARITY_N (the dedicated-
 *               parity layout, RAID4-style, with the cheap add-a-parity grow);
 *               set: rotating parity (generalized left-symmetric) that spreads
 *               parity and read traffic across all disks.
 *   bit  9      RAIDKM_LAYOUT_CSUM — native per-block CRC-32C integrity: the
 *               array carries a reserved checksum region (mdadm --integrity) so
 *               CRCs persist across assemble.  This is the on-disk enable; md's
 *               core never interprets the layout word, so it needs no md-core
 *               support (P1b).
 *   bit  10     RAIDKM_LAYOUT_DCL — declustered parity: stripes of width
 *               g = k+m scattered over the N-disk pool by a balanced
 *               permutation, with distributed spare columns.  g rides in
 *               bits [23:16], the spare-column count in bits [30:24]
 *               (<= 127 keeps the int layout word positive); nbase and the
 *               64-bit permutation seed live in the on-disk rkdcl metadata
 *               block at data_offset + data_size.  See raid_km_dcl.h and
 *               notes/declustered-parity-design.md.  Fully implemented: I/O,
 *               rebuild-from-distributed-spare and pool reshape.  Note the row
 *               carries k = g - m data columns regardless of N, which is what
 *               raid5_stripe_data_disks() reports as io_opt.
 *
 *   bit  11     RAIDKM_LAYOUT_ROWMAP — row state map: a tail reserve on every
 *               member (mdadm --row-map) holding a 2-bit state per row, so
 *               rebuild, resync and check skip rows that hold no data.  See
 *               raid_km_rowmap.h.
 *
 *   bit  12     RAIDKM_LAYOUT_SNAP — native snapshots (mdadm --snapshots=<pct>,
 *               needs the row map): a second tail reserve after the row map
 *               holds the snapshot metadata, and the array exports only the
 *               origin rows; the rest is the reserve.  See raid_km_snap.h.
 *
 * Stored verbatim in the superblock layout field, so the choice persists
 * across assemble.  A plain `--layout=m` (no high bits) is PARITY_N, keeping
 * every existing array bit-for-bit compatible.
 */
#define RAIDKM_LAYOUT_M_MASK	0x00ff
#define RAIDKM_LAYOUT_ROTATING	0x0100
#define RAIDKM_LAYOUT_CSUM	0x0200
#define RAIDKM_LAYOUT_DCL	0x0400
#define RAIDKM_LAYOUT_ROWMAP	0x0800
#define RAIDKM_LAYOUT_SNAP	0x1000
#define RAIDKM_LAYOUT_LOST	0x2000
#define RAIDKM_LAYOUT_STASH	0x4000	/* lost list stash mode (needs LOST) */
#define RAIDKM_LAYOUT_STASH_META 0x8000	/* the stash for metadata writes only */
/* write records (needs STASH, never with DCL, whose fields share bits 16-30):
 * every write leaves a stash record, so a dirty start may miss m members */
#define RAIDKM_LAYOUT_STASH_REC	0x00010000
/* intent log (needs LOST, never with DCL): its devices are given at assembly
 * (mdadm --intent-log, md/raid_km-intent.c) */
#define RAIDKM_LAYOUT_INTENT	0x00020000
#define RAIDKM_LAYOUT_DCL_G(l)	(((l) >> 16) & 0xff)
#define RAIDKM_LAYOUT_DCL_S(l)	(((l) >> 24) & 0x7f)
/* bits [30:16] carry g and the spare-column count, valid ONLY with DCL set */
#define RAIDKM_LAYOUT_DCL_FIELDS 0x7fff0000
/* bits that carry meaning; anything else set is rejected at create time */
#define RAIDKM_LAYOUT_KNOWN	(RAIDKM_LAYOUT_M_MASK | RAIDKM_LAYOUT_ROTATING | \
				 RAIDKM_LAYOUT_CSUM | RAIDKM_LAYOUT_ROWMAP | \
				 RAIDKM_LAYOUT_SNAP | RAIDKM_LAYOUT_LOST | \
				 RAIDKM_LAYOUT_STASH | RAIDKM_LAYOUT_STASH_META | \
				 RAIDKM_LAYOUT_STASH_REC | RAIDKM_LAYOUT_INTENT)

static inline int raidkm_layout_m(int layout)
{
	return layout & RAIDKM_LAYOUT_M_MASK;
}
static inline bool raidkm_layout_is_rotating(int layout)
{
	return !!(layout & RAIDKM_LAYOUT_ROTATING);
}
static inline bool raidkm_layout_has_csum(int layout)
{
	return !!(layout & RAIDKM_LAYOUT_CSUM);
}
static inline bool raidkm_layout_is_dcl(int layout)
{
	return !!(layout & RAIDKM_LAYOUT_DCL);
}

/*
 * The stripe unit md/stripe_size last took is kept across assembly in each
 * member's v1 superblock, in new_level: md writes that field only while a
 * reshape runs (super_1_sync) and reads it only with
 * MD_FEATURE_RESHAPE_ACTIVE, and a reshape needs 4 KiB, so nothing kept is
 * overwritten; md's compare of members at assembly leaves it out (the unit
 * is no part of the array's identity), so a member that missed a change
 * still assembles.  Tagged: the level a past reshape left there reads as
 * 4 KiB, and so does every superblock an older module or mdadm wrote.  An
 * older module ignores it and starts at 4 KiB.  Low byte: log2(unit / 4 KiB).
 */
#define RAIDKM_SB_UNIT_TAG	0x524b5500	/* "RKU" */
#define RAIDKM_SB_UNIT_TAGMASK	0xffffff00

/*
 * Upper bound on disks per stripe (k data + m parity) for raidkm.  Set to the
 * GF(2^8) Reed-Solomon field limit: ISA-L needs k + m <= 255 distinct generator
 * points (Vandermonde for m <= 3, Cauchy for m >= 4), so this is the widest an
 * MDS code over one byte can stripe.  Sizes the per-cpu decode scratch and the
 * heap working arrays in the synchronous ISA-L paths (the large temporaries are
 * off-stack: per-cpu under conf->percpu->lock, or kmalloc'd on the rare
 * reshape/geometry paths).
 */
#define RAIDKM_MAX_STRIPE_DISKS	255

/*
 *
 * Each stripe contains one buffer per device.  Each buffer can be in
 * one of a number of states stored in "flags".  Changes between
 * these states happen *almost* exclusively under the protection of the
 * STRIPE_ACTIVE flag.  Some very specific changes can happen in bi_end_io, and
 * these are not protected by STRIPE_ACTIVE.
 *
 * The flag bits that are used to represent these states are:
 *   R5_UPTODATE and R5_LOCKED
 *
 * State Empty == !UPTODATE, !LOCK
 *        We have no data, and there is no active request
 * State Want == !UPTODATE, LOCK
 *        A read request is being submitted for this block
 * State Dirty == UPTODATE, LOCK
 *        Some new data is in this buffer, and it is being written out
 * State Clean == UPTODATE, !LOCK
 *        We have valid data which is the same as on disc
 *
 * The possible state transitions are:
 *
 *  Empty -> Want   - on read or write to get old data for  parity calc
 *  Empty -> Dirty  - on compute_parity to satisfy write/sync request.
 *  Empty -> Clean  - on compute_block when computing a block for failed drive
 *  Want  -> Empty  - on failed read
 *  Want  -> Clean  - on successful completion of read request
 *  Dirty -> Clean  - on successful completion of write request
 *  Dirty -> Clean  - on failed write
 *  Clean -> Dirty  - on compute_parity to satisfy write/sync (RECONSTRUCT or RMW)
 *
 * The Want->Empty, Want->Clean, Dirty->Clean, transitions
 * all happen in b_end_io at interrupt time.
 * Each sets the Uptodate bit before releasing the Lock bit.
 * This leaves one multi-stage transition:
 *    Want->Dirty->Clean
 * This is safe because thinking that a Clean buffer is actually dirty
 * will at worst delay some action, and the stripe will be scheduled
 * for attention after the transition is complete.
 *
 * There is one possibility that is not covered by these states.  That
 * is if one drive has failed and there is a spare being rebuilt.  We
 * can't distinguish between a clean block that has been generated
 * from parity calculations, and a clean block that has been
 * successfully written to the spare ( or to parity when resyncing).
 * To distinguish these states we have a stripe bit STRIPE_INSYNC that
 * is set whenever a write is scheduled to the spare, or to the parity
 * disc if there is no spare.  A sync request clears this bit, and
 * when we find it set with no buffers locked, we know the sync is
 * complete.
 *
 * Buffers for the md device that arrive via make_request are attached
 * to the appropriate stripe in one of two lists linked on b_reqnext.
 * One list (bh_read) for read requests, one (bh_write) for write.
 * There should never be more than one buffer on the two lists
 * together, but we are not guaranteed of that so we allow for more.
 *
 * If a buffer is on the read list when the associated cache buffer is
 * Uptodate, the data is copied into the read buffer and it's b_end_io
 * routine is called.  This may happen in the end_request routine only
 * if the buffer has just successfully been read.  end_request should
 * remove the buffers from the list and then set the Uptodate bit on
 * the buffer.  Other threads may do this only if they first check
 * that the Uptodate bit is set.  Once they have checked that they may
 * take buffers off the read queue.
 *
 * When a buffer on the write list is committed for write it is copied
 * into the cache buffer, which is then marked dirty, and moved onto a
 * third list, the written list (bh_written).  Once both the parity
 * block and the cached buffer are successfully written, any buffer on
 * a written list can be returned with b_end_io.
 *
 * The write list and read list both act as fifos.  The read list,
 * write list and written list are protected by the device_lock.
 * The device_lock is only for list manipulations and will only be
 * held for a very short time.  It can be claimed from interrupts.
 *
 *
 * Stripes in the stripe cache can be on one of two lists (or on
 * neither).  The "inactive_list" contains stripes which are not
 * currently being used for any request.  They can freely be reused
 * for another stripe.  The "handle_list" contains stripes that need
 * to be handled in some way.  Both of these are fifo queues.  Each
 * stripe is also (potentially) linked to a hash bucket in the hash
 * table so that it can be found by sector number.  Stripes that are
 * not hashed must be on the inactive_list, and will normally be at
 * the front.  All stripes start life this way.
 *
 * The inactive_list, handle_list and hash bucket lists are all protected by the
 * device_lock.  (raidkm: the inactive lists and hash buckets by the hash
 * locks; a worker group's handle lists by their lane locks, struct r5lane.
 * A count that drops to 0 drops under device_lock, or under the stripe's
 * hash lock when the stripe goes straight to a lane (rk_release_fast):
 * find_get_stripe() holds the hash lock and takes device_lock, so it never
 * sees a count of 0 off every list.)
 *  - stripes have a reference counter. If count==0, they are on a list.
 *  - If a stripe might need handling, STRIPE_HANDLE is set.
 *  - When refcount reaches zero, then if STRIPE_HANDLE it is put on
 *    handle_list else inactive_list
 *
 * This, combined with the fact that STRIPE_HANDLE is only ever
 * cleared while a stripe has a non-zero count means that if the
 * refcount is 0 and STRIPE_HANDLE is set, then it is on the
 * handle_list and if recount is 0 and STRIPE_HANDLE is not set, then
 * the stripe is on inactive_list.
 *
 * The possible transitions are:
 *  activate an unhashed/inactive stripe (get_active_stripe())
 *     lockdev check-hash unlink-stripe cnt++ clean-stripe hash-stripe unlockdev
 *  activate a hashed, possibly active stripe (get_active_stripe())
 *     lockdev check-hash if(!cnt++)unlink-stripe unlockdev
 *  attach a request to an active stripe (add_stripe_bh())
 *     lockdev attach-buffer unlockdev
 *  handle a stripe (handle_stripe())
 *     setSTRIPE_ACTIVE,  clrSTRIPE_HANDLE ...
 *		(lockdev check-buffers unlockdev) ..
 *		change-state ..
 *		record io/ops needed clearSTRIPE_ACTIVE schedule io/ops
 *  release an active stripe (release_stripe())
 *     lockdev if (!--cnt) { if  STRIPE_HANDLE, add to handle_list else add to inactive-list } unlockdev
 *
 * The refcount counts each thread that have activated the stripe,
 * plus raid5d if it is handling it, plus one for each active request
 * on a cached buffer, and plus one if the stripe is undergoing stripe
 * operations.
 *
 * The stripe operations are:
 * -copying data between the stripe cache and user application buffers
 * -computing blocks to save a disk access, or to recover a missing block
 * -updating the parity on a write operation (reconstruct write and
 *  read-modify-write)
 * -checking parity correctness
 * -running i/o to disk
 * These operations are carried out by raid5_run_ops which uses the async_tx
 * api to (optionally) offload operations to dedicated hardware engines.
 * When requesting an operation handle_stripe sets the pending bit for the
 * operation and increments the count.  raid5_run_ops is then run whenever
 * the count is non-zero.
 * There are some critical dependencies between the operations that prevent some
 * from being requested while another is in flight.
 * 1/ Parity check operations destroy the in cache version of the parity block,
 *    so we prevent parity dependent operations like writes and compute_blocks
 *    from starting while a check is in progress.  Some dma engines can perform
 *    the check without damaging the parity block, in these cases the parity
 *    block is re-marked up to date (assuming the check was successful) and is
 *    not re-read from disk.
 * 2/ When a write operation is requested we immediately lock the affected
 *    blocks, and mark them as not up to date.  This causes new read requests
 *    to be held off, as well as parity checks and compute block operations.
 * 3/ Once a compute block operation has been requested handle_stripe treats
 *    that block as if it is up to date.  raid5_run_ops guaruntees that any
 *    operation that is dependent on the compute block result is initiated after
 *    the compute block completes.
 */

/*
 * Operations state - intermediate states that are visible outside of
 *   STRIPE_ACTIVE.
 * In general _idle indicates nothing is running, _run indicates a data
 * processing operation is active, and _result means the data processing result
 * is stable and can be acted upon.  For simple operations like biofill and
 * compute that only have an _idle and _run state they are indicated with
 * sh->state flags (STRIPE_BIOFILL_RUN and STRIPE_COMPUTE_RUN)
 */
/**
 * enum check_states - handles syncing / repairing a stripe
 * @check_state_idle - check operations are quiesced
 * @check_state_run - check operation is running
 * @check_state_result - set outside lock when check result is valid
 * @check_state_compute_run - check failed and we are repairing
 * @check_state_compute_result - set outside lock when compute result is valid
 */
enum check_states {
	check_state_idle = 0,
	check_state_run, /* xor parity check */
	check_state_run_q, /* q-parity check */
	check_state_run_pq, /* pq dual parity check */
	check_state_check_result,
	check_state_compute_run, /* parity repair */
	check_state_compute_result,
};

/**
 * enum reconstruct_states - handles writing or expanding a stripe
 */
enum reconstruct_states {
	reconstruct_state_idle = 0,
	reconstruct_state_prexor_drain_run,	/* prexor-write */
	reconstruct_state_drain_run,		/* write */
	reconstruct_state_run,			/* expand */
	reconstruct_state_prexor_drain_result,
	reconstruct_state_drain_result,
	reconstruct_state_result,
};

/* Native-checksum demand-paged region cache (defined in raid_km.c). */
struct raidkm_csum_cache;

#define DEFAULT_STRIPE_SIZE	4096
/* 4 KiB pieces in the largest stripe unit (RK_STRIPE_SIZE_MAX / 4096) */
#define RK_SH_PIECES_MAX	4

struct stripe_head {
	/*
	 * Hot fields: accessed on every stripe operation.
	 * Kept in cache line 0 (offsets 0-63) so a single cache line fetch
	 * covers the lock, state, sector, and geometry.
	 */
	atomic_t		count;		/* nr of active thread/requests */
	unsigned long		state;		/* state flags */
	spinlock_t		stripe_lock;
	int			disks;		/* disks in stripe */
	sector_t		sector;		/* sector of this row */
	short			pd_idx;		/* parity disk index */
	short			qd_idx;		/* 'Q' disk index for raid6 */
	short			ddf_layout;	/* use DDF ordering to calculate Q */
	short			hash_lock_index;
	int			cpu;
	int			bm_seq;		/* sequence number for bitmap flushes */
	u64			il_seq;		/* intent log: newest entry of its writes (raid_km-intent.c) */
	struct r5conf		*raid_conf;
	struct r5lane		*lane;		/* on its lists (STRIPE_ON_LANE): lane->lock */

	/*
	 * Warm fields: accessed during stripe processing but not on every
	 * lookup.
	 */
	short			generation;	/* increments with every reshape */
	short			dcl_group;	/* declustered: which group of the
						 * row this stripe is — part of the
						 * stripe identity, since all groups
						 * of a row share one device sector
						 * (D3).  Always 0 on non-declustered
						 * arrays. */
	unsigned short		sub_off, sub_len; /* STRIPE_SUBIO: the byte
						 * range of each block in use */
	unsigned long		rk_wr_jif;	/* jiffies a write was last
						 * added (rk_subio_seq_neighbour) */
	atomic_t		row_wpending;	/* row layer: member writes of this
						 * stripe still out (+1 guard while
						 * ops_run_io is issuing them) */
	int			overwrite_disks; /* total overwrite disks in stripe,
						  * this is only checked when stripe
						  * has STRIPE_BATCH_READY
						  */
	enum check_states	check_state;
	enum reconstruct_states reconstruct_state;
	struct stripe_head	*batch_head; /* protected by stripe lock */
	spinlock_t		batch_lock; /* only header's lock is useful */
	struct list_head	batch_list; /* protected by head's batch lock*/
	unsigned long		delayed_since;	/* jiffies when parked on
						 * delayed_list (age bound) */
	struct list_head	csum_list;  /* native csum: queued for deferred
					     * verify (raidkm_csum_cache.vstripes) */
	struct list_head	lost_list;  /* lost list: its complete writes wait
					     * for a save (raidkm_lost_ack_wait) */

	/**
	 * struct stripe_operations
	 * @target - STRIPE_OP_COMPUTE_BLK target
	 * @target2 - 2nd compute target in the raid6 case
	 * @zero_sum_result - P and Q verification flags
	 * @request - async service request flags for raid_run_ops
	 */
	struct stripe_operations {
		int		     target, target2;
		enum sum_check_flags zero_sum_result;
	} ops;

	/*
	 * Cold fields: hash/list management and journal/log.
	 * Pushed past the hot cache lines so handle_stripe doesn't
	 * evict useful data loading these.
	 */
	struct hlist_node	hash;
	struct list_head	lru;	      /* inactive_list or handle_list */
	struct llist_node	release_list;

	union {
		struct r5l_io_unit	*log_io;
		struct ppl_io_unit	*ppl_io;
		struct rk_stash_sst	*stash_st;	/* stash mode (no log) */
	};

	struct list_head	log_list;
	sector_t		log_start; /* first meta block on the journal */
	struct list_head	r5c; /* for r5c_cache->stripe_in_journal */

	/*
	 * Partial parity of this stripe.  raid_km closes the write hole for
	 * arbitrary m by logging ALL m partial parities (raid5 PPL logs the
	 * single XOR parity); ppl_pages[0..m-1] hold them, one page each.
	 * ppl_pages[0] doubles as the raid5 single-page slot.
	 */
	struct page		*ppl_pages[RAIDKM_MAX_M];

#if PAGE_SIZE != DEFAULT_STRIPE_SIZE
	/* These pages will be used by bios in dev[i] */
	struct page	**pages;
	int	nr_pages;	/* page array size */
	int	stripes_per_page;
#endif
	struct r5dev {
		/* rreq and rvec are used for the replacement device when
		 * writing data to both devices.
		 */
		struct bio	req, rreq;
		struct bio_vec	vec, rvec;
		struct page	*page, *orig_page;
		unsigned int    offset;     /* offset of the page */
		struct bio	*toread, *read, *towrite, *written;
		sector_t	sector;			/* sector of this page */
		unsigned long	flags;
		u32		log_checksum;
		/* stash: xxh64 of each 4 KiB piece before the write
		 * (RK_SH_PIECES_MAX = RK_STRIPE_SIZE_MAX / 4 KiB) */
		u64		stash_old[RK_SH_PIECES_MAX];
		unsigned short	write_hint;
	} dev[]; /* allocated depending of RAID geometry ("disks" member) */
};

/* stripe_head_state - collects and tracks the dynamic state of a stripe_head
 *     for handle_stripe.
 */
struct stripe_head_state {
	/* 'syncing' means that we need to read all devices, either
	 * to check/correct parity, or to reconstruct a missing device.
	 * 'replacing' means we are replacing one or more drives and
	 * the source is valid at this point so we don't need to
	 * read all devices, just the replacement targets.
	 */
	int syncing, expanding, expanded, replacing;
	int locked, uptodate, to_read, to_write, failed, written;
	int to_fill, compute, req_compute, non_overwrite;
	int injournal, just_cached;
	int csum_pending;	/* native csum: R5_CsumPending blocks awaiting
				 * deferred verify (gates handle_stripe) */
	/* raidkm m > 2 can lose up to m disks and still reconstruct, so the
	 * failed-slot list must hold RAIDKM_MAX_M entries (>= the raid5/6 2). */
	int failed_num[RAIDKM_MAX_M];
	int p_failed, q_failed;
	int dec_preread_active;
	unsigned long ops_request;

	struct md_rdev *blocked_rdev;
	int handle_bad_blocks;
	int log_failed;
	int waiting_extra_page;
};

/* Flags for struct r5dev.flags */
enum r5dev_flags {
	R5_UPTODATE,	/* page contains current data */
	R5_LOCKED,	/* IO has been submitted on "req" */
	R5_DOUBLE_LOCKED,/* Cannot clear R5_LOCKED until 2 writes complete */
	R5_OVERWRITE,	/* towrite covers whole page */
/* and some that are internal to handle_stripe */
	R5_Insync,	/* rdev && rdev->in_sync at start */
	R5_Wantread,	/* want to schedule a read */
	R5_Wantwrite,
	R5_Overlap,	/* There is a pending overlapping request
			 * on this block */
	R5_ReadNoMerge, /* prevent bio from merging in block-layer */
	R5_ReadError,	/* seen a read error here recently */
	R5_ReWrite,	/* have tried to over-write the readerror */

	R5_Expanded,	/* This block now has post-expand data */
	R5_Wantcompute,	/* compute_block in progress treat as
			 * uptodate
			 */
	R5_Wantfill,	/* dev->toread contains a bio that needs
			 * filling
			 */
	R5_Wantdrain,	/* dev->towrite needs to be drained */
	R5_WantFUA,	/* Write should be FUA */
	R5_SyncIO,	/* The IO is sync */
	R5_WriteError,	/* got a write error - need to record it */
	R5_MadeGood,	/* A bad block has been fixed by writing to it */
	R5_ReadRepl,	/* Will/did read from replacement rather than orig */
	R5_MadeGoodRepl,/* A bad block on the replacement device has been
			 * fixed by writing to it */
	R5_NeedReplace,	/* This device has a replacement which is not
			 * up-to-date at this stripe. */
	R5_WantReplace, /* We need to update the replacement, we have read
			 * data in, and now is a good time to write it out.
			 */
	R5_Discard,	/* Discard the stripe */
	R5_SkipCopy,	/* Don't copy data from bio to stripe cache */
	R5_InJournal,	/* data being written is in the journal device.
			 * if R5_InJournal is set for parity pd_idx, all the
			 * data and parity being written are in the journal
			 * device
			 */
	R5_OrigPageUPTDODATE,	/* with write back cache, we read old data into
				 * dev->orig_page for prexor. When this flag is
				 * set, orig_page contains latest data in the
				 * raid disk.
				 */
	R5_IntegrityHeal,	/* raidkm: the integrity layer (dm-integrity /
				 * T10-PI) reported silent corruption on a live
				 * DATA disk.  Durable heal marker: it survives the
				 * read-error flag lifecycle (which clears
				 * R5_ReadError once the block is reconstructed and
				 * UPTODATE) so the on-disk block is still rewritten
				 * even when an m>2 parity repair holds the stripe
				 * across passes.  Cleared when the heal write is
				 * scheduled.  See handle_stripe(). */
	R5_CsumPending,		/* raidkm native csum: a block read from disk is
				 * UPTODATE but not yet verified.  Set in
				 * raid5_end_read_request; handle_stripe holds the
				 * stripe + queues the verify workqueue; the worker
				 * fetches the tag (may block), verifies, and clears
				 * this / sets R5_ReadError on mismatch. */
	R5_LostClear,		/* raidkm lost list: this write covers the
				 * block whole (R5_OVERWRITE, which a SkipCopy
				 * write clears); when it completes the block
				 * leaves the list (handle_stripe_clean_event) */
	R5_StashOld,		/* raidkm stash: dev->stash_old is the xxh64 of
				 * the block before this write (RMW read it) */
	R5_StashRec,		/* raidkm stash: in the stashed write's record,
				 * its write not yet complete */
	R5_StashOldPre,		/* raidkm stash: dev->stash_old was taken where
				 * the block's read completed; good until the
				 * page changes (raid_run_ops drops it) */
	R5_LostUnread,		/* raidkm lost list: could not be read by the check
				 * that found the rest consistent (STRIPE_LOST_OK) */
	R5_LostRetry,		/* raidkm lost list: read again after a read
				 * error in a torn stripe (rk_lost_reread), once;
				 * cleared by a read that works */
};

/*
 * Stripe state
 */
enum {
	STRIPE_ACTIVE,
	STRIPE_HANDLE,
	STRIPE_SYNC_REQUESTED,
	STRIPE_SYNCING,
	STRIPE_INSYNC,
	STRIPE_REPLACED,
	STRIPE_PREREAD_ACTIVE,
	STRIPE_DELAYED,
	STRIPE_DEGRADED,
	STRIPE_BIT_DELAY,
	STRIPE_EXPANDING,
	STRIPE_EXPAND_SOURCE,
	STRIPE_EXPAND_READY,
	STRIPE_IO_STARTED,	/* do not count towards 'bypass_count' */
	STRIPE_FULL_WRITE,	/* all blocks are set to be overwritten */
	STRIPE_BIOFILL_RUN,
	STRIPE_COMPUTE_RUN,
	STRIPE_ON_UNPLUG_LIST,
	STRIPE_DISCARD,
	STRIPE_ON_RELEASE_LIST,
	STRIPE_ON_INACTIVE_LIST,	/* sh->lru is on inactive_list[hash] —
					 * set under hash_locks[hash] in
					 * release_inactive_stripe_list() right
					 * before the splice; cleared by
					 * get_free_stripe / find_get_stripe
					 * fast-rescue when we pull off the
					 * inactive list */
	STRIPE_BATCH_READY,
	STRIPE_BATCH_ERR,
	STRIPE_BITMAP_PENDING,	/* Being added to bitmap, don't add
				 * to batch yet (only where raidkm counts
				 * the bitmap itself: raidkm_stripe_bitmap_start)
				 */
	STRIPE_LOG_TRAPPED,	/* trapped into log (see raid5-cache.c)
				 * this bit is used in two scenarios:
				 *
				 * 1. write-out phase
				 *  set in first entry of r5l_write_stripe
				 *  clear in second entry of r5l_write_stripe
				 *  used to bypass logic in handle_stripe
				 *
				 * 2. caching phase
				 *  set in r5c_try_caching_write()
				 *  clear when journal write is done
				 *  used to initiate r5c_cache_data()
				 *  also used to bypass logic in handle_stripe
				 */
	STRIPE_R5C_CACHING,	/* the stripe is in caching phase
				 * see more detail in the raid5-cache.c
				 */
	STRIPE_R5C_PARTIAL_STRIPE,	/* in r5c cache (to-be/being handled or
					 * in conf->r5c_partial_stripe_list)
					 */
	STRIPE_R5C_FULL_STRIPE,	/* in r5c cache (to-be/being handled or
				 * in conf->r5c_full_stripe_list)
				 */
	STRIPE_R5C_PREFLUSH,	/* need to flush journal device */
	STRIPE_ROW_GUARD,	/* row layer: this ops_run_io call holds a
				 * guard on the stripe's row write count */
	STRIPE_ROW_SYNC,	/* row layer: a row rebuild or a row
				 * resync/check owns this stripe's
				 * chunk — new writes bounce on R5_Overlap
				 * until it clears (raidkm_row_rebuild_chunk,
				 * raidkm_row_sync_chunk);
				 * with native csum on, reads bounce too, so
				 * no verify-driven heal can start under it */
	STRIPE_ROW_SYNC_RD,	/* row layer: the owner of STRIPE_ROW_SYNC is a
				 * resync/check (raidkm_row_sync_chunk), which
				 * may rewrite the parity under the cache: reads
				 * bounce too, whatever the checksum setting */
	STRIPE_STASHING,	/* stash mode: its stash is being written */
	STRIPE_STASHED,		/* stash mode: stash on disk, parity then data */
	STRIPE_STASH_WAIT,	/* stash mode: waits for ring room */
	STRIPE_STASH_PARKED,	/* stash mode: idle, its record still in flight (raidkm_stash_kick_dec) */
	STRIPE_STASH_GATED,	/* stash mode: this pass waits for its record: parks, HANDLE or not */
	STRIPE_STASH_INTENT_DUE, /* stash mode: its intent goes out after the batch's bios (raidkm_stash_batch_tail) */
	STRIPE_STASH_UNREC,	/* stash mode: its write goes out without a record (raidkm_stash_unrec_done) */
	STRIPE_STASH_B_DUE,	/* stash mode: its full record goes out after the batch's bios */
	STRIPE_IL_WAIT,		/* intent log: member writes held until its entry is durable (conf->il_list) */
	STRIPE_LOST_OK,		/* lost list: checked while held, all but the failed
				 * columns compared and consistent: those may be
				 * computed (raidkm_lost_stripe_untrusted) */
	STRIPE_LOST_PARK,	/* lost list: held until its row is checked
				 * (raidkm_lost_stripe_park) */
	STRIPE_LOST_NOSAVE,	/* lost list: the save its complete writes waited
				 * for failed: they return all the same
				 * (rk_lost_ack_fn) */
	STRIPE_ON_LANE,		/* sh->lru is on sh->lane's lists: set and
				 * cleared under the lane's lock (r5lane) */
	STRIPE_SUBIO,		/* stripe unit > page: this write cycle reads,
				 * encodes and writes only bytes sub_off ..
				 * sub_off + sub_len of each block (rk_subio_*);
				 * set and cleared under stripe_lock */
	STRIPE_SUBIO_OFF,	/* sub-unit mode ended early (rk_subio_maybe_end):
				 * not again until the stripe has no bio left */
};

#define STRIPE_EXPAND_SYNC_FLAGS \
	((1 << STRIPE_EXPAND_SOURCE) |\
	(1 << STRIPE_EXPAND_READY) |\
	(1 << STRIPE_EXPANDING) |\
	(1 << STRIPE_SYNC_REQUESTED))
/*
 * Operation request flags
 */
enum {
	STRIPE_OP_BIOFILL,
	STRIPE_OP_COMPUTE_BLK,
	STRIPE_OP_PREXOR,
	STRIPE_OP_BIODRAIN,
	STRIPE_OP_RECONSTRUCT,
	STRIPE_OP_CHECK,
	STRIPE_OP_PARTIAL_PARITY,
};

/*
 * RAID parity calculation preferences
 */
enum {
	PARITY_DISABLE_RMW = 0,
	PARITY_ENABLE_RMW,
	PARITY_PREFER_RMW,
};

/*
 * Pages requested from set_syndrome_sources()
 */
enum {
	SYNDROME_SRC_ALL,
	SYNDROME_SRC_WANT_DRAIN,
	SYNDROME_SRC_WRITTEN,
};
/*
 * Plugging:
 *
 * To improve write throughput, we need to delay the handling of some
 * stripes until there has been a chance that several write requests
 * for the one stripe have all been collected.
 * In particular, any write request that would require pre-reading
 * is put on a "delayed" queue until there are no stripes currently
 * in a pre-read phase.  Further, if the "delayed" queue is empty when
 * a stripe is put on it then we "plug" the queue and do not process it
 * until an unplug call is made. (the unplug_io_fn() is called).
 *
 * When preread is initiated on a stripe, we set PREREAD_ACTIVE and add
 * it to the count of prereading stripes.
 * When write is initiated, or the stripe refcnt == 0 (just in case) we
 * clear the PREREAD_ACTIVE flag and decrement the count
 * Whenever the 'handle' queue is empty and the device is not plugged, we
 * move any strips from delayed to handle and clear the DELAYED flag and set
 * PREREAD_ACTIVE.
 * In stripe_handle, if we find pre-reading is necessary, we do it if
 * PREREAD_ACTIVE is set, else we set DELAYED which will send it to the delayed queue.
 * HANDLE gets cleared if stripe_handle leaves nothing locked.
 */

/* Note: disk_info.rdev can be set to NULL asynchronously by raid5_remove_disk.
 * There are three safe ways to access disk_info.rdev.
 * 1/ when holding mddev->reconfig_mutex
 * 2/ when resync/recovery/reshape is known to be happening - i.e. in code that
 *    is called as part of performing resync/recovery/reshape.
 * 3/ while holding rcu_read_lock(), use rcu_dereference to get the pointer
 *    and if it is non-NULL, increment rdev->nr_pending before dropping the RCU
 *    lock.
 * When .rdev is set to NULL, the nr_pending count checked again and if
 * it has been incremented, the pointer is put back in .rdev.
 */

struct disk_info {
	struct md_rdev	*rdev;
	struct md_rdev	*replacement;
	struct page	*extra_page; /* extra page to use in prexor */
};

/*
 * Stripe cache
 */

#define NR_STRIPES		256
/* Maximum stripe cache size.  32768 (the old limit) caps at ~32GB on typical
 * arrays; raise to 262144 to support up to ~256GB on large-RAM systems.
 */
#define RAID5_MAX_NR_STRIPES	262144U

#if PAGE_SIZE == DEFAULT_STRIPE_SIZE
#define STRIPE_SIZE		PAGE_SIZE
#define STRIPE_SHIFT		(PAGE_SHIFT - 9)
#define STRIPE_SECTORS		(STRIPE_SIZE>>9)
#endif

#define	IO_THRESHOLD		1
#define BYPASS_THRESHOLD	1
/*
 * The stripe cache's hash: 32768 buckets (256 KiB), one per stripe head at
 * stripe_cache_size=32768.  Stock md's single page (512 buckets) left chains
 * of ~64 idle stripe heads at that size, and every full-row write looks up
 * each 4 KiB stripe of its row (raidkm_row_write_lock): __find_stripe took a
 * third of the CPU of a 4+2 array writing 27 GB/s on PCIe 5 (2026-12-08).
 */
#define NR_HASH			32768U
#define HASH_MASK		(NR_HASH - 1)
#define MAX_STRIPE_BATCH	8	/* stripes per handle_active_stripes pass;
					 * also the worker-spawn divisor.  Measured
					 * 2026-06-24: raising to 32 only helps deep
					 * queues (QD > 32*gtc) and is a ~2x loss on
					 * moderate queues -- keep coupled at 8. */
#define RAID5_SYNC_WINDOW	128	/* stripes to pre-submit per sync_request call */
#define RAID5_SYNC_HWMARK	2	/* rebuild uses at most 1/N of stripe cache */

/* NOTE NR_STRIPE_HASH_LOCKS must remain below 64.
 * This is because we sometimes take all the spinlocks
 * and creating that much locking depth can cause
 * problems.
 */
#define NR_STRIPE_HASH_LOCKS 32
#define STRIPE_HASH_LOCKS_MASK (NR_STRIPE_HASH_LOCKS - 1)

struct r5worker {
	struct work_struct work;
	struct r5worker_group *group;
	struct list_head temp_inactive_list[NR_STRIPE_HASH_LOCKS];
	bool working;
};

/*
 * A worker group's stripes waiting to be handled are split over lanes, each
 * with its own lock, so the group's workers do not all queue on one lock
 * (before 2026-12, conf->device_lock: on a 48-CPU host 24 workers spent half
 * of all cycles waiting for it under 16 KiB random writes).  A stripe goes to
 * lane rk_stripe_lane() (stripe number % nr_lanes) of its CPU's group;
 * worker j is woken for lane j and takes from lane (j % nr_lanes) first,
 * then from the others.
 *
 * lane->lock protects the lane's lists, its stripes_cnt, and sh->lane and
 * STRIPE_ON_LANE of the stripes on them.  It is a leaf: taken under
 * device_lock or a hash lock, never the other way round, interrupts off.
 */
struct r5lane {
	spinlock_t lock;
	struct list_head handle_list;
	struct list_head loprio_list;
	int stripes_cnt;
} ____cacheline_aligned_in_smp;

struct r5worker_group {
	struct r5conf *conf;
	struct r5worker *workers;
	struct r5lane *lanes;
	int nr_lanes;
	int index;		/* in its conf->worker_groups array */
};

/*
 * r5c journal modes of the array: write-back or write-through.
 * write-through mode has identical behavior as existing log only
 * implementation.
 */
enum r5c_journal_mode {
	R5C_JOURNAL_MODE_WRITE_THROUGH = 0,
	R5C_JOURNAL_MODE_WRITE_BACK = 1,
};

enum r5_cache_state {
	R5_INACTIVE_BLOCKED,	/* release of inactive stripes blocked,
				 * waiting for 25% to be free
				 */
	R5_ALLOC_MORE,		/* It might help to allocate another
				 * stripe.
				 */
	R5_DID_ALLOC,		/* A stripe was allocated, don't allocate
				 * more until at least one has been
				 * released.  This avoids flooding
				 * the cache.
				 */
	R5C_LOG_TIGHT,		/* log device space tight, need to
				 * prioritize stripes at last_checkpoint
				 */
	R5C_LOG_CRITICAL,	/* log device is running out of space,
				 * only process stripes that are already
				 * occupying the log
				 */
	R5C_EXTRA_PAGE_IN_USE,	/* a stripe is using disk_info.extra_page
				 * for prexor
				 */
};

#define RK_BIO_SORT_OFF		0	/* submit as each stripe is handled */
#define RK_BIO_SORT_WRITES	1	/* collect writes, submit in order */
#define RK_BIO_SORT_SYNC	2	/* ... resync/recovery stripes only */

#define PENDING_IO_MAX 512
#define PENDING_IO_ONE_FLUSH 128
struct r5pending_data {
	struct list_head sibling;
	sector_t sector; /* stripe sector */
	struct bio_list bios;
};

struct raid5_percpu {
	struct page	*spare_page; /* Used when checking P/Q in raid6 */
	void		*scribble;  /* space for constructing buffer
				     * lists and performing address
				     * conversions
				     */
	int             scribble_obj_size;
	void		*km_decode; /* raidkm: per-cpu scratch for the synchronous
				     * decode in ops_run_compute_km (b/inv/dtbls1/
				     * row1, ~3 KiB) — kept off the kernel stack.
				     * See struct raidkm_decode_scratch.
				     */
	local_lock_t    lock;
};

struct r5conf {
	struct hlist_head	*stripe_hashtbl;
	/* only protect corresponding hash list and inactive_list */
	spinlock_t		hash_locks[NR_STRIPE_HASH_LOCKS];
	struct mddev		*mddev;
	unsigned int		chunk_sectors;
	int			level, algorithm, rmw_level;
	/*
	 * raid_km redesign: effective_level is what internal
	 * "want raid6 math" checks should look at.  For stock
	 * raid4/5/6 it equals level.  For raid_km (level 71) it is
	 * 6, so the verbatim raid5.c logic that hardcodes "level ==
	 * 6" for Q-disk handling fires correctly without our having
	 * to mutate mddev->level (which md core treats as
	 * invariant after md_run).
	 */
	int			effective_level;
	/*
	 * raid_km redesign: parity count.  For raidkm (level 71) m is
	 * derived from mddev->layout at create time and must be >= 2.
	 * For stock raid4/5/6 m mirrors max_degraded (1, 1, 2).
	 *
	 * When m == 2, the verbatim raid5.c paths (raid6_call P+Q math)
	 * are reused as in the rest of the redesign.  When m > 2 the
	 * EC encode/decode runs through ISA-L's ec_encode_data_* via
	 * the encoding table built in setup_conf.  The I/O path for
	 * m > 2 lands in a follow-up commit; this commit only plumbs
	 * the configuration through.
	 */
	int			m;
	/*
	 * raid_km redesign: parity-placement layout.  false = fixed PARITY_N
	 * (data slots [0,k), parity at [k,k+m)); true = rotating parity
	 * (generalized left-symmetric: the m-slot parity block rotates one
	 * disk per stripe so parity — and reads — spread across all members).
	 * Derived from RAIDKM_LAYOUT_ROTATING in mddev->layout at create time.
	 * Both layouts share one slot-mapping (raidkm_data_slot/parity_slot);
	 * PARITY_N is the special case pd_idx == k.
	 */
	bool			rotating;
	/*
	 * ISA-L encoding state for m > 2.  ec_a_matrix is the full
	 * (k + m) x k generator matrix from gf_gen_rs_matrix; only the
	 * last m rows are encoding rows.  ec_g_tbls_gfni and
	 * ec_g_tbls_base are each m * k * 32 bytes.  GFNI-format tables
	 * feed ec_encode_data_*_gfni; base-format tables feed
	 * ec_encode_data_base on hosts without GFNI.  Both are built
	 * because the two formats are NOT interchangeable.  NULL for
	 * m == 2.
	 */
	unsigned char		*ec_a_matrix;
	unsigned char		*ec_g_tbls_gfni;
	unsigned char		*ec_g_tbls_base;
	/*
	 * During an online grow/shrink reshape the data-disk count k changes,
	 * so the EC matrix/tables above are rebuilt for the NEW k and the
	 * PREVIOUS-k set is kept here until the reshape finishes.  Both
	 * geometries are live concurrently (I/O to pre- vs post-reshape_position
	 * stripes), selected per call by k via raidkm_a_matrix()/raidkm_g_*().
	 * NULL when not reshaping.
	 */
	unsigned char		*prev_ec_a_matrix;
	unsigned char		*prev_ec_g_tbls_gfni;
	unsigned char		*prev_ec_g_tbls_base;
	/*
	 * Parity count of the previous (not-yet-reshaped) geometry.  Equals
	 * conf->m except during an add-parity reshape, when the before-region
	 * still uses prev_m parities and the after-region uses m.  Selected per
	 * stripe by raidkm_sh_m().  Kept == m at all other times.
	 */
	int			prev_m;
#ifdef RAIDKM_FAULT_INJECT
	/* Debug fault-injection state for the COW reshape (raidkm_reshape_inject
	 * sysfs knob; only present in RAIDKM_FAULT_INJECT=1 builds). */
	struct raidkm_reshape_inject	reshape_inject;
#endif
	int			max_degraded;
	int			raid_disks;
	unsigned int		max_nr_stripes;
	unsigned int		min_nr_stripes;
	/*
	 * Auto-sized cache only (0 once stripe_cache_size is written): the
	 * size, within the memory budget, up to which raid5d grows the cache
	 * in batches while requests wait for a stripe head.
	 */
	unsigned int		rk_grow_max;
	unsigned long		rk_grow_hold;	/* batch growth held until (jiffies) */
	unsigned long		rk_grow_one;	/* last one-head growth (jiffies) */
	/* the stripe unit: every arch (raidkm: 4 KiB pages may take up to
	 * RK_STRIPE_SIZE_MAX, one compound page per member, rk_stripe_order) */
	unsigned long	stripe_size;
	unsigned int	stripe_shift;
	unsigned long	stripe_sectors;
	/*
	 * The array's own stripe unit, kept across assembly in the
	 * superblocks (RAIDKM_SB_UNIT_TAG), set by a write of md/stripe_size.
	 * stripe_size is below it after a start until what keeps 4 KiB is
	 * done (rk_unit_start, rk_unit_work).
	 */
	unsigned long		rk_unit;
	bool			rk_unit_kept;	/* a superblock carries it */
	struct delayed_work	rk_unit_dw;
	const char		*rk_unit_said;	/* the last wait reported */

	/* reshape_progress is the leading edge of a 'reshape'
	 * It has value MaxSector when no reshape is happening
	 * If delta_disks < 0, it is the last sector we started work on,
	 * else is it the next sector to work on.
	 */
	sector_t		reshape_progress;
	/* reshape_safe is the trailing edge of a reshape.  We know that
	 * before (or after) this address, all reshape has completed.
	 */
	sector_t		reshape_safe;
	int			previous_raid_disks;
	unsigned int		prev_chunk_sectors;
	int			prev_algo;
	short			generation; /* increments with every reshape */
	seqcount_spinlock_t	gen_lock;	/* lock against generation changes */
	unsigned long		reshape_checkpoint; /* Time we last updated
						     * metadata */
	long long		min_offset_diff; /* minimum difference between
						  * data_offset and
						  * new_data_offset across all
						  * devices.  May be negative,
						  * but is closest to zero.
						  */

	struct list_head	handle_list; /* stripes needing handling */
	struct list_head	loprio_list; /* low priority stripes */
	struct list_head	hold_list; /* preread ready stripes */
	struct list_head	delayed_list; /* stripes that have plugged requests */
	struct list_head	bitmap_list; /* stripes delaying awaiting bitmap update */
	struct list_head	il_list;     /* stripes whose writes wait for their intent entry */
	struct bio		*retry_read_aligned; /* currently retrying aligned bios   */
	unsigned int		retry_read_offset; /* sector offset into retry_read_aligned */
	struct bio		*retry_read_aligned_list; /* aligned bios retry list  */
	atomic_t		preread_active_stripes; /* stripes with scheduled io */
	atomic_t		active_aligned_reads;
	/*
	 * Row layer (raid_km.c): per-row write counts for row operations that
	 * read several members outside the stripe cache, the degraded-read
	 * knob (sysfs rk_row_dread) and its counters (sysfs rk_row_stats).
	 */
	struct raidkm_row_bucket *row_buckets;
	int			row_dread;
	atomic64_t		row_dread_done;		/* served by decode */
	atomic64_t		row_dread_bypass;	/* member healthy: bypass */
	atomic64_t		row_dread_wide;		/* spans served by one row read */
	atomic64_t		row_dread_raced;	/* raced a write or failed: stripe cache */
	atomic64_t		row_dread_declined;	/* not eligible: stripe cache */
	atomic64_t		row_dread_csum_bad;	/* native csum rejected it: stripe cache */
	int			row_rebuild;		/* sysfs rk_row_rebuild */
	int			batch_mparity;		/* sysfs rk_batch_mparity:
							 * batch full-row writes
							 * at m > 2 */
	atomic64_t		row_rebuild_done;	/* rows rebuilt as one chunk */
	atomic64_t		row_rebuild_declined;	/* rows left to the stripe cache */
	atomic64_t		row_rebuild_csum_bad;	/* native csum rejected it: stripe cache */
	atomic64_t		row_rebuild_band_nomem;	/* a band could not set up its workers */
	atomic64_t		row_rebuild_unclaimed;	/* rebuilt past a declined row in its band:
							 * not claimed, rebuilt again */
	atomic64_t		row_rebuild_stripe_chunks; /* chunks md then rebuilt through the
							    * stripe cache: nothing claimed at a
							    * chunk boundary */
	/* row rebuild buffers, built on a recovery pass's first band and
	 * freed when the pass finishes (raid_km.c raidkm_row_rb_set_get) */
	struct raidkm_row_rb_set *row_rb;
	unsigned long		row_rb_retry;	/* jiffies: build failed, no set before then */
	int			row_rb_nwk;	/* workers in the last set built (rk_row_stats) */
	int			row_rb_page_bufs; /* of its buffers, built from order-0 pages */
	mempool_t		*ctx_pool;		/* raid5_make_request()'s contexts */
	int			ctx_size;
	/*
	 * Full-row writes (raid_km.c raidkm_row_write_bio): sysfs
	 * rk_row_write and rk_row_write_depth, the contexts they run in, and
	 * the fence that keeps a sync pass from starting under one.
	 */
	int			row_write;		/* sysfs rk_row_write */
	atomic64_t		*row_wlock;		/* rows being row-written: slot = row + 1 */
	int			row_write_depth;	/* rows in flight, at most */
	bool			row_write_depth_auto;	/* from the geometry: redone after a reshape */
	atomic_t		row_writes;		/* in flight now: the sync fence */
	wait_queue_head_t	row_write_wait;		/* ... reaching zero */
	spinlock_t		row_wctx_lock;
	struct list_head	row_wctx_free;		/* idle contexts */
	int			row_wctx_nr;		/* contexts built */
	int			row_wctx_used;		/* contexts promised: reserved or in use */
	struct list_head	row_wctx_waiters;	/* raidkm_row_wctx_reserve, in arrival order */
	atomic64_t		row_write_done;		/* rows written as one request per member */
	atomic64_t		row_write_busy;		/* a stripe of the row in use: stripe cache */
	atomic64_t		row_write_nobuf;	/* no context to spare: stripe cache */
	atomic64_t		row_write_waited;	/* waited for a context (row_write_wait_ms) */
	atomic64_t		row_write_wait_timeouts; /* ... and gave up: stripe cache */
	atomic64_t		row_write_declined;	/* bio not eligible: stripe cache */
	atomic64_t		row_write_errors;	/* member writes that failed */
	atomic64_t		row_write_degraded;	/* rows written with a member gone */
	atomic_t		pending_full_writes; /* full write backlog */
	int			bypass_count; /* bypassed prereads */
	int			bypass_threshold; /* preread nice */
	int			skip_copy; /* Don't copy data from bio to stripe cache */
	struct list_head	*last_hold; /* detect hold_list promotions */

	atomic_t		reshape_stripes; /* stripes with pending writes for reshape */
	/* unfortunately we need two cache names as we temporarily have
	 * two caches.
	 */
	int			active_name;
	char			cache_name[2][32];
	struct kmem_cache	*slab_cache; /* for allocating stripes */
	struct mutex		cache_size_mutex; /* Protect changes to cache size */

	int			seq_flush, seq_write;
	int			quiesce;

	int			fullsync;  /* set to 1 if a full sync is needed,
					    * (fresh device added).
					    * Cleared when a sync completes.
					    */
	int			recovery_disabled;
	/* per cpu variables */
	struct raid5_percpu __percpu *percpu;
	int scribble_disks;
	int scribble_sectors;
	struct hlist_node node;

	/*
	 * Free stripes pool
	 */
	atomic_t		active_stripes;
	struct list_head	inactive_list[NR_STRIPE_HASH_LOCKS];

	atomic_t		r5c_cached_full_stripes;
	struct list_head	r5c_full_stripe_list;
	atomic_t		r5c_cached_partial_stripes;
	struct list_head	r5c_partial_stripe_list;
	atomic_t		r5c_flushing_full_stripes;
	atomic_t		r5c_flushing_partial_stripes;

	atomic_t		empty_inactive_list_nr;

	/*
	 * raid_km self-healing telemetry: count of blocks that were
	 * located as corrupt/unreadable (e.g. an integrity layer flagged
	 * silent corruption -> read error) and repaired by reconstructing
	 * from parity and rewriting the corrected block.  Distinct from
	 * mddev->resync_mismatches (parity inconsistencies).  Exposed
	 * read-only via the "healed_blocks" sysfs attribute.
	 *
	 * Best-effort: bumped at the two R5_ReWrite heal sites -- handle_stripe's
	 * read-error rewrite (read-path heals, any m) and the m>2 parity heal in
	 * handle_parity_checks6.  A heal that instead lands via the stock raid6
	 * compute_result WRITE path (e.g. a data or m==2 parity block rebuilt
	 * during a scrub) is NOT counted, so this can under-count scrub heals.
	 * (A complete count would live at write issue in ops_run_io -- deferred.)
	 */
	atomic64_t		healed_blocks;

	/*
	 * Native checksum (see notes/native-checksum-p1-plan-2026-07-06.md).
	 * When non-NULL, `csum` maps (member, block) -> u32 CRC-32C, populated at
	 * write issue and checked at read completion.  Non-NULL means the feature
	 * is on: enabled either in-core-only (native_csum module param, P1a) or
	 * disk-backed (RAIDKM_LAYOUT_CSUM in the SB layout, P1b).  When csum_disk
	 * is set the map is loaded from / flushed to the reserved tail region so
	 * CRCs survive a remount.
	 */
	struct dcl_geom		*dcl;	/* declustered geometry + permutation
					 * tables, loaded from the rkdcl
					 * metadata block at setup_conf
					 * (raidkm_dcl_load); NULL unless
					 * RAIDKM_LAYOUT_DCL.  Freed with the
					 * conf. */
	/*
	 * Declustered online pool-expansion reshape (N -> N', g/m/s fixed;
	 * notes/declustered-reshape-design.md).  While a reshape is in flight
	 * TWO geometries are live: prev_dcl == the OLD (pre-widen) map, dcl ==
	 * the NEW (wider) map.  reshape_frontier_row is the per-disk device
	 * chunk row below which content has been migrated to the new geometry
	 * (row < frontier => new; row >= frontier => old).  prev_dcl is NULL
	 * and frontier is 0 whenever no reshape is running, which makes every
	 * geometry-select (raidkm_dcl_geom_for_{chunk,row}) collapse to dcl and
	 * the whole steady-state path bit-identical to the pre-reshape code.
	 * prev_dcl is freed at end_reshape and in raidkm_dcl_free.
	 */
	struct dcl_geom		*prev_dcl;
	/*
	 * The OLD map after a reshape finalizes.  raid5_finish_reshape runs in
	 * raid5d and therefore cannot quiesce (that deadlocks against the
	 * stripes only raid5d completes), so it unpublishes prev_dcl but keeps
	 * the allocation alive here: a lock-free reader that loaded the pointer
	 * just before the unpublish then touches valid, merely stale memory and
	 * still resolves to conf->dcl (see the retire comment in
	 * raid5_finish_reshape).  Freed by the next reshape's start, which
	 * quiesces from user context, and at array stop.
	 */
	struct dcl_geom		*dcl_retired;
	sector_t		reshape_frontier_row;
	/* back-off before md retries a band that failed (usually a source
	 * block that fails its CRC or its read; any band error): ms,
	 * doubling, 0 after a band migrates or a new reshape starts
	 * (raidkm_reshape_band_backoff) */
	unsigned int		reshape_retry_ms;
	u64			reshape_new_seed;	/* NEW-geometry permutation
							 * seed, staged by the
							 * reshape trigger, consumed
							 * by raidkm_dcl_start_reshape */
	/*
	 * Declustered spare-assignment / population state (Phase 3 + 3b,
	 * notes/declustered-population-design.md).  Loaded from the highest-
	 * generation rkdcl v2/v3 block; journaled back on state transitions
	 * and mark checkpoints.  reb[] holds up to dcl->s assignments
	 * {X_i -> spare col j_i} in ARMING ORDER (== on-disk table order);
	 * redirect resolution CHAINS through them (see raidkm_dcl_redirect).
	 * At most ONE entry is POPULATING at a time (reb_pop, -1 if none) —
	 * populations are strictly sequential — so the runtime prefix
	 * read-mark stays GLOBAL: X-slot reads whose chain hops through the
	 * POPULATING entry are served from the spare below reb_mark and
	 * decode on the fly at or above it.  POPULATED entries are covered
	 * unconditionally.  X-slot WRITES chain for ALL rows while the
	 * traversed assignments are active (the §1 ordering invariant,
	 * applied transitively).
	 */
	struct rkdcl_reb {
		int		disk;		/* X_i (physical)	*/
		int		spare;		/* spare column j_i	*/
		int		state;		/* POPULATING/POPULATED	*/
	}			*reb;		/* [dcl->s], kcalloc at
						 * raidkm_dcl_load	*/
	int			nreb;		/* live entries in reb[] */
	int			reb_pop;	/* POPULATING index, -1	*/
	atomic64_t		reb_mark;	/* runtime prefix read-mark
						 * of the POPULATING entry */
	u64			reb_journal_mark; /* last checkpointed mark	*/
	u64			reb_gen;	/* journal generation		*/
	spinlock_t		reb_win_lock;	/* prefix-completion window	*/
	u64			reb_win_base;	/* == atomic64_read(reb_mark)	*/
	unsigned long		*reb_win_bits;	/* reb_win_size bits		*/
	u32			reb_win_size;	/* granules, power of two, fixed
						 * at load (raidkm_dcl_load)	*/
	wait_queue_head_t	reb_win_wait;	/* population backpressure: woken
						 * when the prefix advances	*/
	atomic64_t		reb_win_waits;	/* admissions that had to wait,
						 * this population (sysfs)	*/
	atomic64_t		reb_copy_decoded; /* copy rows decoded because
						 * their source was gone, this
						 * copy (logged at COMPLETE)	*/
	u64			reb_fail_sector; /* last address population could not
						 * reconstruct (sysfs); U64_MAX: none */
	bool			reb_pop_stuck;	/* population paused by it: raid5d
						 * must not re-request; lifted by
						 * the next pass start or a clean
						 * pass end			*/
	u64			reb_next;	/* where md's next populate call
						 * lands within a pass; U64_MAX:
						 * the next call starts a pass	*/
	int			reb_want;	/* deferred auto-arm target
						 * (physical index, set by the
						 * error handler under
						 * device_lock, serviced by
						 * raid5d), -1 if none	*/
	struct work_struct	dcl_rescue_work; /* Phase-4 COPYING rescue:
						 * retire when the replacement
						 * is absent/Faulty or a
						 * completed copy's retire
						 * journal needs a retry —
						 * queued by raid5d, runs in
						 * process context (raid5d
						 * itself must never quiesce) */
	struct mutex		dcl_retire_mutex; /* serializes reb[] retires
						 * (retire_one/retire_all) and
						 * the copy band against each
						 * other: the sync thread holds
						 * no reconfig lock, the rescue
						 * worker only mddev_lock, and
						 * raid5_quiesce is a state
						 * machine — without this two
						 * retires can double-compact
						 * reb[] and a mid-band rescue
						 * would break the band's
						 * quiesce nesting.  Order:
						 * mutex BEFORE raid5_quiesce. */
	bool			dcl_auto;	/* arm population on member
						 * failure (sysfs rk_dcl_auto,
						 * default off, not persisted) */
	struct raidkm_rowmap	*rowmap;	/* RAIDKM_LAYOUT_ROWMAP, else NULL */
	struct raidkm_lost	*lost;		/* RAIDKM_LAYOUT_LOST, else NULL */
	struct raidkm_stash	*stash;		/* RAIDKM_LAYOUT_STASH, else NULL */
	struct rk_il		*il;		/* intent log (mdadm --intent-log), else NULL */
	struct raidkm_snap	*snap;		/* native snapshots (LAYOUT_SNAP) */
	struct raidkm_csum_cache *csum;	/* demand-paged region-page cache;
					 * non-NULL == native checksum on */
	bool			csum_disk;
	/* CRC write-back lag (csum-crash-lag-2026-11-05.md; plan A,
	 * csum-crash-lag-plan-a-2026-11-06.md): with csum_disk the region is
	 * written back lazily, so md must not shrink the next resync's scope
	 * past CRCs the cache alone holds.  csum_epoch = the write-back epochs
	 * run (raidkm_csum_epoch_note: a store opens an epoch, which holds one
	 * mddev->writes_pending reference until a pass has written its pages
	 * back); csum_fullsync = the array started unclean, so reads go
	 * unverified until a resync completes; csum_nobitmap = that resync
	 * also ignores the bitmap (raidkm_csum_epoch_run says when). */
	bool			csum_epoch;
	bool			csum_fullsync;
	bool			csum_nobitmap;
	bool			csum_sync_skipped;	/* this resync pass skipped
							 * rows: too degraded */
	u32			csum_gen;	/* region self-integrity: per-array
						 * csum-region generation, loaded as
						 * the max on disk and bumped once
						 * per flush */

	struct llist_head	released_stripes;
	wait_queue_head_t	wait_for_quiescent;
	/* R5_Overlap waits sleep on the array, not on the stripe they no longer
	 * hold (raidkm_overlap_woke): bumped by every clear of the bit */
	atomic_t		overlap_seq;
	wait_queue_head_t	wait_for_overlap;
	wait_queue_head_t	wait_for_stripe;
	wait_queue_head_t	wait_for_reshape;
	unsigned long		cache_state;
	struct shrinker		*shrinker;
	int			pool_size; /* number of disks in stripeheads in pool */
	spinlock_t		device_lock;
	struct disk_info	*disks;
	struct bio_set		bio_split;

	/* When taking over an array from a different personality, we store
	 * the new thread here until we fully activate the array.
	 */
	struct md_thread __rcu	*thread;
	struct list_head	temp_inactive_list[NR_STRIPE_HASH_LOCKS];
	struct r5worker_group	*worker_groups;
	int			group_cnt;
	int			worker_cnt_per_group;
	struct r5l_log		*log;
	void			*log_private;

	spinlock_t		pending_bios_lock;
	/* rk_bio_sort: RK_BIO_SORT_{OFF,WRITES,SYNC} — how member bios are
	 * submitted.  Named batch_bio_dispatch upstream, where it is a bool. */
	int			batch_bio_dispatch;
	/* rk_batch_flush: the md worker sends a batch's member bios once
	 * the batch is handled, not when its plug ends */
	bool			batch_flush;
	struct r5pending_data	*pending_data;
	struct list_head	free_list;
	struct list_head	pending_list;
	int			pending_data_cnt;
	struct r5pending_data	*next_pending_data;

	/*
	 * Row-rebuild balance knobs.  Two placement rules, both learned the
	 * expensive way, both measured:
	 *
	 *   - They live at the END of r5conf, because everything they would
	 *     otherwise push along -- pending_full_writes, bypass_count,
	 *     bypass_threshold, active_stripes, device_lock -- is touched per
	 *     stripe by every CPU.  Inserting them mid-struct moved those
	 *     across cacheline boundaries and cost 4-18% on healthy
	 *     small-I/O workloads.
	 *   - They get their OWN cacheline, because the sync thread writes
	 *     row_rb_pace_{due,fg} once per band while pacing is on.  Sharing
	 *     a line with the pending_data group (next_pending_data and
	 *     friends, written on the bio submission path) false-shares the
	 *     two: an unreachable pace ceiling, which should cost nothing,
	 *     cost 27% of the rebuild rate (409 -> 300 MiB/s) until this
	 *     alignment went in.  raidkm-test-row-rebuild-load.sh T9 is the
	 *     regression test for exactly that.
	 *
	 * Put new COLD fields after these; put nothing hot in this line.
	 */
	int			row_rb_workers ____cacheline_aligned_in_smp;
						/* sysfs rk_row_rebuild_workers: rows
						 * rebuilt concurrently (the budget
						 * still trims it) */
	int			row_rb_pace;	/* sysfs rk_row_rebuild_pace: KB/s
						 * ceiling while the array carries
						 * foreground I/O (0 = off) */
	/* pacing state, touched only by md's sync thread */
	unsigned long		row_rb_pace_due; /* jiffies: next band may start */
	u64			row_rb_pace_fg;	/* array sectors seen at the last band */
	bool			row_rb_pace_owed; /* a sleep the last step ran up,
						 * paid at the start of the next */
	/* the look-ahead window: a knob, and a counter only md's sync thread
	 * writes -- cold, like the rest of this line */
	int			row_rb_window;	/* sysfs rk_row_rebuild_window: chunks
						 * the row engine may rebuild ahead of
						 * md's cursor (0 = synchronous bands) */
	atomic64_t		row_rebuild_head_wait_ns; /* md's sync thread waiting
						 * for the window's head chunk */
	atomic64_t		row_rebuild_head_timeouts; /* the head wait ran out its
						 * timeout: nobody woke it */
	atomic64_t		row_rebuild_retries; /* attempts repeated on a busy row:
						 * by the worker that met it, and
						 * once more at md's cursor */
	int			dcl_row_rebuild; /* sysfs rk_dcl_row_rebuild: drive
						 * declustered population through the
						 * row engine (chunk-sized writes to
						 * the spare column) instead of the
						 * 4 KiB stripe path */
	int			dcl_row_rb_workers; /* sysfs rk_dcl_row_rebuild_workers:
						 * rows the population keeps in flight
						 * (rk_row_rebuild_workers is the
						 * classic rebuild's) */
	atomic64_t		dcl_row_pop_rows; /* rows populated by the row engine */
	atomic64_t		dcl_row_pop_declined; /* rows it left to the stripe
						 * path (busy, unmapped, or a
						 * source it could not verify) */
	/* delayed_list liveness (cold; see raid5_activate_delayed) */
	atomic64_t		delayed_parked;	/* stripes put on delayed_list */
	atomic64_t		delayed_aged;	/* ... activated by the age bound,
						 * not by the preread count */
	atomic64_t		sync_token_regrant; /* a stripe with a pending
						 * REQ_SYNC write given the
						 * preread token it had lost */
	atomic64_t		overlap_slow;	/* R5_Overlap waits past the
						 * diagnostic timeout */
	/*
	 * Row-layer resync and check (raid_km.c raidkm_row_sync_chunk): sysfs
	 * rk_row_sync and its counters in rk_row_stats.  Cold: read once per
	 * sync step, written once per chunk.
	 */
	int			row_sync;	/* sysfs rk_row_sync */
	atomic64_t		row_sync_done;	/* rows checked as one chunk per member */
	atomic64_t		row_sync_declined; /* rows left to the stripe cache */
	atomic64_t		row_sync_csum_bad; /* native csum rejected it: stripe cache */
	atomic64_t		row_sync_stripe_chunks; /* chunks md then synced through
						 * the stripe cache */
	atomic64_t		row_sync_mismatch_blocks; /* stripe-size blocks whose
						 * parity did not match */
	atomic64_t		row_sync_parity_writes; /* parity chunks rewritten */
	/* the bitmap look-ahead of a row pass (raidkm_row_bitmap_run_end);
	 * md's sync thread only */
	sector_t		row_bm_from;	/* [from, to) is dirty ... */
	sector_t		row_bm_to;
	bool			row_bm_clean;	/* ... and a clean region starts at to */
};

/*
 * raid_km redesign helpers (shared by raid_km.c and raid_km-ppl.c, hence
 * here rather than file-static).
 *
 * is_raidkm() — this conf is a raidkm array (level 71).
 *
 * Slot mapping.  raidkm supports two parity-placement layouts behind one
 * formula.  Per stripe the m parity slots occupy pd_idx, pd_idx+1, ...,
 * pd_idx+m-1 (mod N); the k data slots follow, pd_idx+m .. pd_idx+m+k-1
 * (mod N), carrying logical data indices 0..k-1 in order:
 *
 *   raidkm_parity_slot(sh, j) — physical slot of parity index j (0..m-1)
 *   raidkm_data_slot(sh, d)   — physical slot of data index d (0..k-1)
 *   raidkm_data_index(sh, i)  — logical data index of a physical data slot i
 *   raidkm_matrix_row(sh, i)  — ec_a_matrix row for slot i (data row d, or
 *                               parity row k+j) — used by the decode
 *
 * For PARITY_N pd_idx == k (constant), so raidkm_data_slot(sh,d) == d and
 * raidkm_parity_slot(sh,j) == k+j — i.e. these reduce to the identity the
 * pre-rotating code assumed.  For rotating pd_idx varies per stripe; the
 * only layout-specific code is how compute_sector picks pd_idx.
 */
static inline bool is_raidkm(struct r5conf *conf)
{
	return conf->level == RAID_KM_LEVEL;
}

/*
 * The native checksum region's size when the row map follows it (mdadm
 * super1.c computes the same): one 4-byte slot per 4 KiB block of the member
 * data, 1022 slots per 4 KiB page (RAIDKM_CSUM_PER_PAGE at 4 KiB pages),
 * rounded up to 64 KiB so a 64 KiB-page kernel's region (16382 slots per
 * page) fits too.  Without the row map the region runs to the device end.
 */
static inline sector_t raidkm_csum_reserve_sectors(sector_t dev_sectors)
{
	u64 pages = DIV_ROUND_UP_ULL((u64)dev_sectors >> 3, 1022);

	return round_up(pages * 8, 128);
}

/* Data chunks in one device row (one chunk of every member): k on the
 * classic layouts, every group's k on a declustered pool (its spare
 * columns hold none).  The capacity, the row map's row and the snapshot
 * row are this many chunks. */
static inline unsigned int raidkm_row_data_cols(struct r5conf *conf)
{
	if (conf->dcl)
		return conf->dcl->ngroups * conf->dcl->k;
	return conf->raid_disks - conf->m;
}

/* array sectors per device row */
static inline u64 raidkm_row_data_sectors(struct r5conf *conf)
{
	return (u64)conf->chunk_sectors * raidkm_row_data_cols(conf);
}

/*
 * raidkm_sh_m() — the parity count (m) for THIS stripe's geometry.  During an
 * add-parity reshape conf->prev_m != conf->m, and a before-region stripe (one
 * that still spans the previous disk count) uses the old m; the after-region
 * (and every non-reshape / fixed-m grow-data case, where prev_m == m) uses
 * conf->m.  sh->disks already carries the stripe's geometry, so it is the
 * region discriminator.  k for the stripe is always sh->disks - raidkm_sh_m().
 */
/*
 * Declustered dual-geometry stripe discriminator.  During a g-CHANGING dcl
 * reshape (add-parity / add-data — every supported group-geometry change
 * widens the group, g' == g+1) the un-migrated region is served by stripes
 * built at the OLD group width, so sh->disks identifies an old-geometry
 * stripe exactly — the dcl analogue of the classic sh->disks ==
 * previous_raid_disks key (which can never fire for dcl, where sh->disks
 * is the group width g, strictly < any raid_disks).  g-PRESERVING reshapes
 * (pool expansion, spare-count) keep m and k too, so no discrimination is
 * needed and this returns false; likewise outside any reshape (prev_dcl
 * NULL) and in the end_reshape..finish_reshape window (a fresh stripe is
 * built at the NEW width, which differs from prev_dcl->g).
 */
static inline bool raidkm_sh_dcl_prev(struct r5conf *conf,
				      struct stripe_head *sh)
{
	/* Single load — prev_dcl is unpublished lock-free at finalize. */
	struct dcl_geom *prev = READ_ONCE(conf->prev_dcl);

	return prev && prev->g != conf->dcl->g &&
	       sh->disks == (int)prev->g;
}

static inline int raidkm_sh_m(struct stripe_head *sh)
{
	struct r5conf *conf = sh->raid_conf;

	if (conf->dcl)
		return raidkm_sh_dcl_prev(conf, sh) ? conf->prev_m : conf->m;
	/*
	 * previous_raid_disks != raid_disks is the "two geometries live" guard:
	 * end_reshape() bumps previous_raid_disks up to raid_disks when the
	 * reshape finishes (before prev_m is reset), and without this guard a
	 * normal post-reshape stripe (sh->disks == raid_disks == prev) would be
	 * mis-read as the previous geometry and handed the stale m.
	 */
	if (conf->prev_m != conf->m &&
	    conf->previous_raid_disks != conf->raid_disks &&
	    sh->disks == conf->previous_raid_disks)
		return conf->prev_m;
	return conf->m;
}

static inline int raidkm_parity_slot(struct stripe_head *sh, int j)
{
	return (sh->pd_idx + j) % sh->disks;
}

static inline int raidkm_data_slot(struct stripe_head *sh, int d)
{
	return (sh->pd_idx + raidkm_sh_m(sh) + d) % sh->disks;
}

static inline int raidkm_data_index(struct stripe_head *sh, int slot)
{
	int rel = (slot - sh->pd_idx + sh->disks) % sh->disks;

	return rel - raidkm_sh_m(sh);	/* caller ensures slot is a data slot */
}

static inline int raidkm_matrix_row(struct stripe_head *sh, int slot)
{
	int rel = (slot - sh->pd_idx + sh->disks) % sh->disks;
	int m = raidkm_sh_m(sh);
	int k = sh->disks - m;

	if (rel < m)
		return k + rel;		/* parity index rel -> encode row k+rel */
	return rel - m;			/* data index -> identity row */
}

/*
 * is_parity_disk() — true for any parity disk in this stripe.  Stock
 * raid4/5/6 has parity at pd_idx (and qd_idx for raid6).  raidkm has m
 * parity slots starting at pd_idx and wrapping mod N; the modular test
 * below is correct for both PARITY_N (no wrap) and rotating (may wrap),
 * and degenerates to the stock raid6 pd_idx/qd_idx form at m == 2.
 */
static inline bool is_parity_disk(struct stripe_head *sh, int i)
{
	if (is_raidkm(sh->raid_conf)) {
		int rel = (i - sh->pd_idx + sh->disks) % sh->disks;

		return rel < raidkm_sh_m(sh);
	}
	return i == sh->pd_idx || i == sh->qd_idx;
}

/*
 * EC matrix/table selection for a given stripe.  Outside a reshape, prev_ec_*
 * are NULL and the current set is always returned.  During a reshape two
 * geometries are live concurrently; a stripe that still spans the previous
 * disk count (sh->disks == previous_raid_disks) is steered to the previous
 * tables, everything else to the current (new) tables.  Keying on the stripe's
 * region — not on k — is required for add-parity, where the data count k is
 * identical on both sides and only m (hence raid_disks) changes; it is equally
 * correct for grow-data, where the before-region's disk count differs anyway.
 *
 * The previous tables are only consulted while two distinct geometries are
 * actually live, i.e. previous_raid_disks != raid_disks.  end_reshape() bumps
 * previous_raid_disks up to raid_disks when the reshape finishes, BEFORE
 * raid5_finish_reshape() frees prev_ec_*; the reshape_live guard keeps a new
 * stripe in that window from being handed the stale previous tables.
 */
#define raidkm_reshape_live(conf) ((conf)->previous_raid_disks != (conf)->raid_disks)

static inline bool raidkm_sh_prev(struct stripe_head *sh)
{
	struct r5conf *conf = sh->raid_conf;

	/* Declustered: the group width, not the disk count, is the region
	 * discriminator (see raidkm_sh_dcl_prev).  An old-region stripe of a
	 * g-changing reshape decodes/encodes with the prev_ec_* tables the
	 * dcl start_reshape demoted. */
	if (conf->dcl)
		return raidkm_sh_dcl_prev(conf, sh);
	return raidkm_reshape_live(conf) &&
	       sh->disks == conf->previous_raid_disks;
}

static inline unsigned char *raidkm_a_matrix(struct stripe_head *sh)
{
	struct r5conf *conf = sh->raid_conf;

	if (conf->prev_ec_a_matrix && raidkm_sh_prev(sh))
		return conf->prev_ec_a_matrix;
	return conf->ec_a_matrix;
}
static inline unsigned char *raidkm_g_gfni(struct stripe_head *sh)
{
	struct r5conf *conf = sh->raid_conf;

	if (conf->prev_ec_g_tbls_gfni && raidkm_sh_prev(sh))
		return conf->prev_ec_g_tbls_gfni;
	return conf->ec_g_tbls_gfni;
}
static inline unsigned char *raidkm_g_base(struct stripe_head *sh)
{
	struct r5conf *conf = sh->raid_conf;

	if (conf->prev_ec_g_tbls_base && raidkm_sh_prev(sh))
		return conf->prev_ec_g_tbls_base;
	return conf->ec_g_tbls_base;
}

#define RAID5_STRIPE_SIZE(conf)	((conf)->stripe_size)
#define RAID5_STRIPE_SHIFT(conf)	((conf)->stripe_shift)
#define RAID5_STRIPE_SECTORS(conf)	((conf)->stripe_sectors)

/*
 * Largest stripe unit (raidkm, 4 KiB pages): a 16 KiB write is one stripe
 * head instead of four.  Above PAGE_SIZE each member's buffer is one
 * compound page of this order; at 4 KiB it is order 0, as before.
 */
#define RK_STRIPE_SIZE_MAX	16384
static inline bool rk_stripe_is_default(struct r5conf *conf)
{
	return RAID5_STRIPE_SIZE(conf) == DEFAULT_STRIPE_SIZE;
}
/* 4 KiB now and after the next start (conf->rk_unit): what keeps 4 KiB
 * per member on disk -- a reshape, a journal, PPL -- needs both */
static inline bool rk_unit_is_default(struct r5conf *conf)
{
	return rk_stripe_is_default(conf) &&
	       conf->rk_unit == DEFAULT_STRIPE_SIZE;
}
/* a stripe unit this kernel takes: a power of two from 4 KiB, at most
 * PAGE_SIZE on larger pages (they share pages between members), at most
 * RK_STRIPE_SIZE_MAX on 4 KiB pages (a compound page per member) */
static inline bool rk_stripe_size_ok(unsigned long size)
{
	return size >= DEFAULT_STRIPE_SIZE && is_power_of_2(size) &&
	       size <= (PAGE_SIZE == DEFAULT_STRIPE_SIZE ?
			RK_STRIPE_SIZE_MAX : PAGE_SIZE);
}
static inline unsigned int rk_stripe_order(struct r5conf *conf)
{
	return RAID5_STRIPE_SIZE(conf) > PAGE_SIZE ?
		get_order(RAID5_STRIPE_SIZE(conf)) : 0;
}

/*
 * The page holding byte @off of a stripe buffer.  A buffer above 4 KiB is
 * one compound page from alloc_pages(): a naturally aligned block of at most
 * 16 KiB, which never spans a memory section, so its struct pages are
 * consecutive (and 7.0 has no nth_page()).
 */
static inline struct page *rk_page_at(struct page *pg, unsigned int off)
{
	return pg + (off >> PAGE_SHIFT);
}

/*
 * Native checksums keep one CRC per 4 KiB block on disk at every stripe unit
 * (the region reads the same at any unit): a unit above 4 KiB holds
 * RK_CSUM_PIECES of them per member, stored and verified one by one.
 */
#define RK_CSUM_BLK		4096
#define RK_CSUM_SHIFT		3	/* sectors -> 4 KiB block index */
#define RK_CSUM_PIECES(conf)	(RAID5_STRIPE_SIZE(conf) / RK_CSUM_BLK)

/*
 * The 4 KiB pieces of @sh a write cycle writes: [*first, *first + *n), in
 * pieces of the unit.  The sub-unit range (STRIPE_SUBIO), else the whole
 * unit.  The stash records and hashes per piece: a unit above 4 KiB is
 * recorded as the 4 KiB stripes it covers (one record each), so the rings
 * and the recovery, which always runs at 4 KiB (before a start takes the
 * unit kept), keep their 4 KiB format.
 */
static inline void raidkm_sh_pieces(struct r5conf *conf, struct stripe_head *sh,
				    int *first, int *n)
{
	if (test_bit(STRIPE_SUBIO, &sh->state)) {
		*first = sh->sub_off >> 12;
		*n = sh->sub_len >> 12;
	} else {
		*first = 0;
		*n = RAID5_STRIPE_SIZE(conf) >> 12;
	}
}

/* bio's attached to a stripe+device for I/O are linked together in bi_sector
 * order without overlap.  There may be several bio's per stripe+device, and
 * a bio could span several devices.
 * When walking this list for a particular stripe+device, we must never proceed
 * beyond a bio that extends past this device, as the next bio might no longer
 * be valid.
 * This function is used to determine the 'next' bio in the list, given the
 * sector of the current stripe+device
 */
static inline struct bio *r5_next_bio(struct r5conf *conf, struct bio *bio, sector_t sector)
{
	if (bio_end_sector(bio) < sector + RAID5_STRIPE_SECTORS(conf))
		return bio->bi_next;
	else
		return NULL;
}

/*
 * Our supported algorithms
 */
#define ALGORITHM_LEFT_ASYMMETRIC	0 /* Rotating Parity N with Data Restart */
#define ALGORITHM_RIGHT_ASYMMETRIC	1 /* Rotating Parity 0 with Data Restart */
#define ALGORITHM_LEFT_SYMMETRIC	2 /* Rotating Parity N with Data Continuation */
#define ALGORITHM_RIGHT_SYMMETRIC	3 /* Rotating Parity 0 with Data Continuation */

/* Define non-rotating (raid4) algorithms.  These allow
 * conversion of raid4 to raid5.
 */
#define ALGORITHM_PARITY_0		4 /* P or P,Q are initial devices */
#define ALGORITHM_PARITY_N		5 /* P or P,Q are final devices. */

/* DDF RAID6 layouts differ from md/raid6 layouts in two ways.
 * Firstly, the exact positioning of the parity block is slightly
 * different between the 'LEFT_*' modes of md and the "_N_*" modes
 * of DDF.
 * Secondly, or order of datablocks over which the Q syndrome is computed
 * is different.
 * Consequently we have different layouts for DDF/raid6 than md/raid6.
 * These layouts are from the DDFv1.2 spec.
 * Interestingly DDFv1.2-Errata-A does not specify N_CONTINUE but
 * leaves RLQ=3 as 'Vendor Specific'
 */

#define ALGORITHM_ROTATING_ZERO_RESTART	8 /* DDF PRL=6 RLQ=1 */
#define ALGORITHM_ROTATING_N_RESTART	9 /* DDF PRL=6 RLQ=2 */
#define ALGORITHM_ROTATING_N_CONTINUE	10 /*DDF PRL=6 RLQ=3 */

/* For every RAID5 algorithm we define a RAID6 algorithm
 * with exactly the same layout for data and parity, and
 * with the Q block always on the last device (N-1).
 * This allows trivial conversion from RAID5 to RAID6
 */
#define ALGORITHM_LEFT_ASYMMETRIC_6	16
#define ALGORITHM_RIGHT_ASYMMETRIC_6	17
#define ALGORITHM_LEFT_SYMMETRIC_6	18
#define ALGORITHM_RIGHT_SYMMETRIC_6	19
#define ALGORITHM_PARITY_0_6		20
#define ALGORITHM_PARITY_N_6		ALGORITHM_PARITY_N

static inline int algorithm_valid_raid5(int layout)
{
	return (layout >= 0) &&
		(layout <= 5);
}
static inline int algorithm_valid_raid6(int layout)
{
	return (layout >= 0 && layout <= 5)
		||
		(layout >= 8 && layout <= 10)
		||
		(layout >= 16 && layout <= 20);
}

static inline int algorithm_is_DDF(int layout)
{
	return layout >= 8 && layout <= 10;
}

#if PAGE_SIZE != DEFAULT_STRIPE_SIZE
/*
 * Return offset of the corresponding page for r5dev.
 */
static inline int raid5_get_page_offset(struct stripe_head *sh, int disk_idx)
{
	return (disk_idx % sh->stripes_per_page) * RAID5_STRIPE_SIZE(sh->raid_conf);
}

/*
 * Return corresponding page address for r5dev.
 */
static inline struct page *
raid5_get_dev_page(struct stripe_head *sh, int disk_idx)
{
	return sh->pages[disk_idx / sh->stripes_per_page];
}
#endif

void md_raid5_kick_device(struct r5conf *conf);
int raid_km_set_cache_size(struct mddev *mddev, int size);
sector_t raid5_compute_blocknr(struct stripe_head *sh, int i, int previous);
void raid5_release_stripe(struct stripe_head *sh);
sector_t raid5_compute_sector(struct r5conf *conf, sector_t r_sector,
		int previous, int *dd_idx, struct stripe_head *sh);

struct stripe_request_ctx;
/* get stripe from previous generation (when reshaping) */
#define R5_GAS_PREVIOUS		(1 << 0)
/* do not block waiting for a free stripe */
#define R5_GAS_NOBLOCK		(1 << 1)
/* do not block waiting for quiesce to be released */
#define R5_GAS_NOQUIESCE	(1 << 2)
/* background sync: its lookups and waits never make the stripe cache
 * grow (no R5_ALLOC_MORE, no R5_INACTIVE_BLOCKED): only requests count */
#define R5_GAS_NOGROW		(1 << 3)
struct stripe_head *raid5_get_active_stripe(struct r5conf *conf,
		struct stripe_request_ctx *ctx, sector_t sector,
		int dcl_group, unsigned int flags);

int raid5_calc_degraded(struct r5conf *conf);
int raid_km_c_journal_mode_set(struct mddev *mddev, int journal_mode);
/* PPL: compute all m partial parities into sh->ppl_pages[] (raid_km.c) */
void raidkm_compute_partial_parity(struct stripe_head *sh);
/* PPL recovery: encode modified data into m parity pages (raid_km.c) */
void raidkm_ppl_encode_modified(struct r5conf *conf, void **src,
				void **cod, size_t bytes);
/* Declustered: load + verify the rkdcl metadata block, build the
 * permutation tables into conf->dcl (raid_km-dcl.c) */
int raidkm_dcl_load(struct r5conf *conf, struct mddev *mddev);
void raidkm_dcl_free(struct r5conf *conf);
/* Declustered reshape: build/destroy a standalone dcl_geom (with its own
 * permutation tables) from the scalar geometry — used for conf->prev_dcl
 * during a pool-expansion reshape (raid_km-dcl.c;
 * notes/declustered-reshape-design.md).  Returns NULL on allocation
 * failure. */
struct dcl_geom *raidkm_dcl_geom_new(u32 N, u32 g, u32 m, u32 s,
				     u32 nbase, u64 seed);
void raidkm_dcl_geom_destroy(struct dcl_geom *ge);
/* Declustered Phase 3: spare-assignment journal + population prefix mark
 * (raid_km-dcl.c; notes/declustered-population-design.md) */
/* Default declustered-population completion window, in stripe-address
 * granules (64 MiB at 4 KiB).  Its size is a throughput knob, NOT a
 * correctness bound: the sync thread never issues or skips an address at or
 * past reb_mark + window (raidkm_dcl_pop_admit), so a completion can never
 * land outside it.  Module parameter raidkm_dcl_pop_window overrides it when
 * an array is loaded. */
#define RKDCL_REB_WINDOW	16384
extern unsigned int raidkm_dcl_pop_window;
int raidkm_dcl_journal_write(struct r5conf *conf, bool strict);
void raidkm_dcl_pop_done(struct r5conf *conf, sector_t sector);
/* dcl_selftest hooks: the RUNTIME chain walks on a synthetic conf
 * (raid_km.c; asserted equivalent to the KERNEL-CORE reference walks by
 * the chain-equivalence sweep in dcl_selftest) */
int raidkm_dcl_test_redirect(struct r5conf *conf, int disk, sector_t row,
			     bool for_write);
int raidkm_dcl_test_chain_root(struct r5conf *conf, sector_t row, int X);
/* P0 reshape geometry-select consistency sweep over the OLD address space
 * (raid_km.c; notes/declustered-reshape-design.md §8 Phase P0) */
int raidkm_dcl_test_reshape(struct r5conf *conf, u64 old_rows, u64 *bad);
/*
 * rdev_has_badblock() with the member's bad-block writers held off.
 *
 * badblocks_check() walks the list without a lock and redoes the walk when
 * read_seqretry() says a writer changed it.  Since 7e76336e14de (6.15, and
 * RHEL 10's 6.12) a walk over a list that is being changed can trip
 * WARN_ON(sectors < len) in _badblocks_check() before it gets to the retry:
 * the answer after the retry is right, but the WARN taints the kernel and
 * panics a panic_on_warn host.  check and repair produce exactly that case,
 * a "read error corrected" clearing a range while other stripes of the same
 * member look it up.  Holding the seqlock's spinlock keeps badblocks_set()
 * and badblocks_clear() out for the walk; they take it with interrupts off
 * and take nothing under it, so any context may hold it here.  Only members
 * with a recorded bad block pay for the lock.
 */
static inline int rk_has_badblock(struct md_rdev *rdev, sector_t s,
				  int sectors)
{
	unsigned long flags;
	int rv;

	if (likely(!READ_ONCE(rdev->badblocks.count)))
		return 0;
	read_seqlock_excl_irqsave(&rdev->badblocks.lock, flags);
	rv = rdev_has_badblock(rdev, s, sectors);
	read_sequnlock_excl_irqrestore(&rdev->badblocks.lock, flags);
	return rv;
}

/*
 * rdev_set_badblocks() that cannot stall a read-only array.
 *
 * md core records a new bad block unacknowledged and sets
 * MD_SB_CHANGE_PENDING; md_update_sb() acknowledges and writes it.  While
 * the array is read-only (or read-auto) md_update_sb() never runs, and
 * md_check_recovery() does not even look at the array unless
 * MD_RECOVERY_NEEDED is set: the flag stays, handle_stripe() holds every
 * stripe and raid5d() stops handling them -- all I/O hangs.  A read the
 * parity cannot repair on a read-only array gets there: a native CRC
 * mismatch on more members than the parity count (handle_failed_stripe),
 * or a read error on a degraded one (raid5_end_read_request).
 * On a read-only array raid5d() clears the flag (rk_ro_ack_pending()), as
 * md_check_recovery()'s read-only branch does unconditionally (it is only
 * reached when MD_RECOVERY_NEEDED is set, and not at all while a queued
 * sync_work holds MD_RECOVERY_RUNNING), and wakes sb_wait, which
 * raid5_do_work() sleeps on.  Not here: this runs from bio completion,
 * where the read-only test cannot be made atomic with the clear, and a
 * read-auto array's first write (md_write_start() stores MD_RDWR, then
 * sets its own MD_SB_CHANGE_PENDING) could lose its flag and land before
 * md records the array dirty.  Nothing is held back by the clear: a
 * read-only array takes no writes, and a write after it goes read-write
 * waits on the unacknowledged bad block (BlockedBadBlocks) instead.
 * MD_RECOVERY_NEEDED is set and raid5d() woken whatever the mode, as
 * md_error() does: an array switched to read-only after the test still
 * gets its flag cleared.  The bad block stays recorded in memory,
 * unacknowledged: the read fails with EIO, and md_update_sb() writes it if
 * the array goes read-write.
 */
static inline bool rk_set_badblocks(struct md_rdev *rdev, sector_t s,
				    int sectors, int is_new)
{
	struct mddev *mddev = rdev->mddev;

	if (!rdev_set_badblocks(rdev, s, sectors, is_new))
		return false;
	set_bit(MD_RECOVERY_NEEDED, &mddev->recovery);
	md_wakeup_thread(mddev->thread);
	return true;
}

/*
 * raid5d(), on every wakeup: the read-only half of rk_set_badblocks().
 * md_write_start() switches a read-auto array with a plain store of
 * MD_RDWR and then, under mddev->lock, sets MD_SB_CHANGE_PENDING and
 * waits for md_update_sb() to record the array dirty before its write
 * goes out.  Under mddev->lock, an array still seen read-only has had no
 * such section yet (it would have published MD_RDWR before taking the
 * lock), so the flag is not a writer's and clearing it cannot let a
 * write overtake the superblock.  mddev->lock is only ever taken in
 * process context.
 */
static inline void rk_ro_ack_pending(struct mddev *mddev)
{
	if (md_is_rdwr(mddev) ||
	    !test_bit(MD_SB_CHANGE_PENDING, &mddev->sb_flags))
		return;
	spin_lock(&mddev->lock);
	if (!md_is_rdwr(mddev))
		clear_bit(MD_SB_CHANGE_PENDING, &mddev->sb_flags);
	spin_unlock(&mddev->lock);
	wake_up(&mddev->sb_wait);
}
/* every lookup, in every object that includes this after md.h, goes
 * through the lock above; every new bad block through rk_set_badblocks */
#pragma GCC poison rdev_has_badblock is_badblock rdev_set_badblocks

/* after a clear of R5_Overlap that found it set (raid_km.c) */
void raidkm_overlap_woke(struct r5conf *conf);

#endif
