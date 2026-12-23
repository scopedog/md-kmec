/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * raidkm stash mode (RAIDKM_LAYOUT_STASH, mdadm --lost-list=stash): the
 * lost list's second mode.  A partial-stripe write first puts its new data
 * and a version record in a ring on the members it touches, and only then
 * updates the stripe in place: parity first, data last.  After a crash with
 * a member missing, a half-written stripe is put right from the stash and
 * the records instead of going on the lost list.
 *
 * Per stripe write (one 4 KiB stripe_head):
 *   1. stash: every written data member gets the new data + the record; every
 *      parity member gets the record.  The record holds, per written column
 *      and per parity, the xxh64 of the old block (RMW only: the old block
 *      was read) and of the new block.  FUA.
 *   2. parity, FUA.
 *   3. data.  The write is acknowledged after this, as md always does.
 * Recovery tells each block's version by its hash, solves the stripe at the
 * new version (stash data, new parity) or else at the old one, and writes
 * every present member's block.  A stripe it cannot solve is left to the
 * lost list's row check (a read error, as without the stash).
 *
 * Stale records: a ring keeps records after their write is done.  Every
 * header carries a floor -- every record below it is done and its data on
 * disk -- and recovery takes only records at or above the highest floor
 * it finds, and only the newest record of a stripe.  A row that may still
 * hold a live record on disk sends every write through the stash (the
 * live-row map), so the newest record of a stripe is always its last write.
 *
 * The metadata-row map (stash-meta, RAIDKM_LAYOUT_STASH_META): with the
 * stash for metadata writes only, a torn file-data write would still leave
 * metadata AT REST in its stripe unsolvable (a directory or extent block
 * beside file data).  So a persistent bit per row (rk_smap_*, after the
 * rings) marks the rows that took a REQ_META write, and a partial write into
 * a marked row goes through the stash too.  A bit is on every member
 * before the metadata write that set it goes in place (a worker writes the
 * map block and resubmits the bio); a start takes the union of every
 * member's map and writes it back; bits are never cleared; md/rk_stash_seed
 * marks rows by hand (mkfs's metadata: user space never sets REQ_META).
 *
 * Design: notes/md-kmec/stash-2026-11-20/DESIGN.md, the crash model in
 * notes/md-kmec/dirty-degraded-design-2026-11-19/ddmodel.py ("Mode 2").
 */
#ifndef _RAID_KM_STASH_H
#define _RAID_KM_STASH_H

#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/xarray.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/bio.h>
#include <linux/ktime.h>

struct r5conf;
struct stripe_head;
struct md_rdev;

#define RK_STASH_BLK		4096
#define RK_STASH_SECTORS	65536		/* 32 MiB per member */
#define RK_STASH_NBLK		(RK_STASH_SECTORS / (RK_STASH_BLK >> 9))
#define RK_STASH_IO_DATA	32		/* data blocks per io unit */
#define RK_STASH_IO_BLKS	(1 + RK_STASH_IO_DATA)
#define RK_STASH_IO_REC		96		/* records per io unit */
#define RK_STASH_MAGIC		0x48545352U	/* "RSTH" */
#define RK_STASH_MAXDISKS	256
#define RK_STASH_MAXEXT		8	/* stash devices (prototype) */

/* the metadata-row map: two copies (ping-pong by seq) of RK_SMAP_NBLK
 * blocks, after the rings; rows per bit fixed at create (no resize) */
#define RK_SMAP_SECTORS		16384		/* 8 MiB per member */
#define RK_SMAP_COPY_SECTORS	(RK_SMAP_SECTORS / 2)
#define RK_SMAP_NBLK		(RK_SMAP_COPY_SECTORS / (RK_STASH_BLK >> 9))
#define RK_SMAP_MAGIC		0x504d5352U	/* "RSMP" */

struct rk_smap_hdr {
	__le32	magic;
	__le32	id;		/* crc32c of the array uuid */
	__le64	seq;		/* newer copy wins; slot = seq & 1 */
	__le32	idx;		/* block index in the copy */
	__le32	rpb;		/* rows per bit */
	__le32	crc;		/* crc32c of the block, this field 0 */
	__le32	pad;
};
#define RK_SMAP_BITS		((RK_STASH_BLK - sizeof(struct rk_smap_hdr)) * 8)
#define RK_SMAP_READ_BYTES	(512 * 1024)	/* a start reads the map in these */

/* on disk, little endian */
struct rk_stash_hdr {
	__le32	magic;
	__le32	id;		/* crc32c of the array uuid */
	__le64	floor;		/* every record with rseq < floor is done */
	__le64	max_rseq;	/* highest rseq in this unit (0: none) */
	__le32	member;		/* raid disk this ring belongs to */
	__le16	nrec;
	__le16	ndata;		/* data blocks after the header */
	__le32	bytes;		/* header + records, in this block */
	__le32	hcrc;		/* crc32c of the block, this field 0 */
	__le64	pad;
};

#define RK_STASH_E_OLD		1	/* old version (xxh64) known (RMW) */
#define RK_STASH_E_DATA		2	/* the new data is in this unit */

/*
 * A block's version is told by xxh64 of its 4 KiB, NOT crc32c: a CRC is
 * linear, and a filesystem block that ends in its own crc32c (ext4/jbd2
 * metadata_csum, XFS, btrfs) has the same crc32c whatever its content --
 * the CRC residue.  Two versions of such a block looked identical, and
 * recovery solved stripes from the wrong one (found with ext4 extent
 * blocks and their journal copies).
 */
struct rk_stash_ent {
	u8	gidx;		/* generator column: data 0..k-1, parity k+j */
	u8	member;
	u8	flags;
	u8	pad[5];
	__le64	old_h;		/* xxh64 of the block before the write */
	__le64	new_h;		/* and after */
};

struct rk_stash_rec {
	__le64	sector;		/* member sector of the 4 KiB stripe */
	__le64	rseq;
	__le16	pd_idx;
	u8	nent;		/* written data columns + parities */
	u8	k;
	__le32	rflags;		/* RK_STASH_R_* (0 before write records) */
	struct rk_stash_ent e[];
};

/*
 * Write records (RAIDKM_LAYOUT_STASH_REC, prototype: stash_test_rec): every
 * write that changes a stripe in place leaves a record first, data or not,
 * so that a dirty start with m members missing knows every stripe that may
 * be torn.  A row record stands for a direct full-row write: @sector is the
 * member sector of the row, one entry per generator column, new_h the xxh64
 * of the whole column (chunk) as written.
 */
#define RK_STASH_R_ROW		1
/*
 * Two-phase records (stash_two_phase): an INTENT record (the stripe only,
 * no entries) goes out with the RMW/RCW reads, and the member writes wait
 * only for it; the full record (entries, hashes, stash data) goes out with
 * the member writes, same rseq, and the write is acknowledged once it is on
 * disk too.  A stripe whose newest record is an intent alone was torn
 * (unacknowledged): listed and settled.
 */
#define RK_STASH_R_INTENT	2

/* one io unit: a header block and its data blocks, on one member's ring */
struct rk_stash_io {
	struct raidkm_stash	*st;
	struct md_rdev		*rdev;		/* while the write is out */
	int			member;
	u64			pos;		/* ring position (blocks) */
	int			nblk;		/* 1 + ndata */
	int			resv;		/* blocks held while open */
	int			nrec;
	int			ndata;
	unsigned int		bytes;		/* header page used */
	u64			max_rseq;
	u64			floor;
	struct page		*hdr;
	struct page		*dpage[RK_STASH_IO_DATA];
	unsigned int		doff[RK_STASH_IO_DATA];
	int			nsh;
	struct rk_stash_sst	*sst[RK_STASH_IO_REC];
	u8			sphase[RK_STASH_IO_REC];	/* 1: a full record
						 * after an intent (bpending) */
	atomic_t		unreleased;	/* records not yet released */
	bool			submitted, done, released;
	bool			only_full;	/* holds only data-less full records (may wait) */
	ktime_t			t_open;
	bool			failed;		/* the write failed: its floor is not on disk */
	bool			ext;		/* on a stash device, not a member */
	struct list_head	ring;		/* the member's ios, by pos; or
						 * st->pool while free */
	struct list_head	sub;		/* closed, to be issued */
	struct bio		bio;
	struct bio_vec		bvec[RK_STASH_IO_BLKS];
};

/* per stripe write the stash covers (sh->stash_st) */
struct rk_stash_sst {
	struct stripe_head	*sh;
	u64			rseq;
	atomic_t		io_pending;	/* io units not yet on disk */
	atomic_t		wpending;	/* the record's block writes not
						 * yet complete (R5_StashRec) */
	int			nio;
	bool			finished;
	bool			intent;		/* its intent went out first */
	bool			noref;		/* holds no stripe reference: the stripe parks (raidkm_stash_kick) */
	bool			b_issued;	/* and then its full record */
	bool			with_data;	/* the full record carries data */
	bool			par_now;	/* parity and data together
						 * (stash_rmw1) */
	bool			fua;		/* a FUA bio in the write */
	atomic_t		bpending;	/* full-record units not yet on
						 * disk: the write's ack waits */
	struct completion	*done;		/* row record: sh is NULL, the
						 * writer waits for its units */
	struct rk_stash_rec	*brec;		/* late full record (B_DUE):
						 * built before the writes, its
						 * new hashes and units after */
	unsigned int		brbytes;
	struct list_head	bretry;		/* st->b_retry: no ring room
						 * after the writes went out */
	bool			bhashed;	/* brec has its new hashes */
	bool			acked_early;	/* its write was acked before
						 * its full record was on disk:
						 * a flush waits for it */
	struct rk_stash_sst	*bnext;		/* the batch's next late record
						 * (stash_b_offload) */
	struct work_struct	bwork;		/* the first one's: builds them */
	struct list_head	order;		/* st->unreleased, by rseq */
	struct list_head	flush;		/* st->to_flush */
	struct rk_stash_io	*io[];
};

struct rk_stash_ring {
	u64			head;		/* next free position */
	struct list_head	ios;		/* not yet released, by pos */
	struct rk_stash_io	*cur;		/* open, not yet submitted */
	bool			wc;		/* volatile write cache */
	/* row records, group commit: units closed and not yet done, and
	 * row records waiting in cur for them */
	atomic_t		busy;
	bool			rec_waiting;
};

struct raidkm_stash {
	struct r5conf		*conf;
	sector_t		region;		/* data_offset relative */
	u32			id;
	spinlock_t		lock;		/* building and closing units:
						 * never sleeps under it */
	struct list_head	pool;		/* free io units (slock) */
	int			npool;
	atomic_t		nopen;		/* rings with an open unit */
	atomic_t		rec_turn;	/* stash_rec_rotate: records sent */
	u64			cut_hold_rseq;	/* stash_copies_m: m + 1 copies until
						 * floor_disk reaches this (a slot's
						 * disk changed) */
	spinlock_t		slock;		/* completion side */
	u64			next_rseq;
	u64			floor_disk;	/* floor on disk on m members:
						 * what recovery is sure to see */
	u64			mfloor[RK_STASH_MAXDISKS]; /* per member, on disk */
	struct list_head	unreleased;	/* sst by rseq */
	struct list_head	park;		/* idle stripes, records in flight (device_lock) */
	struct list_head	to_flush;	/* finished, data not yet flushed */
	int			nflush;
	bool			flushing;
	/*
	 * Writes with no record (direct row writes, full-stripe writes; with
	 * stash-meta also file data) that a volatile cache may still lose.
	 * Recovery takes a column the newest record does not name as it is on
	 * disk, so before a stashed write goes on over one of these the
	 * members are flushed (rk_stash_uf_wait).  Rounds of flushes are
	 * numbered; per row and per 4 KiB stripe, hashed, the first round
	 * that makes its last such write durable.  NULL: write records.
	 */
	u64			*uf_row, *uf_sh;
	u64			uf_gen;		/* rounds begun (slock) */
	u64			uf_done;	/* last round finished */
	u64			uf_want;	/* round somebody waits for (slock) */
	struct list_head	no_space;	/* stripes waiting for ring room */
	struct rk_stash_ring	ring[RK_STASH_MAXDISKS];
	/* member row -> highest rseq of a record that may be live on disk */
	struct xarray		live;
	/* stripe (member sector >> 3) -> the same, per 4 KiB stripe */
	struct xarray		live_sh;
	/*
	 * write records: member row -> rseq of its newest direct row write's
	 * record.  A stripe write into the row waits until the floor on
	 * disk is past it (the row write durable): recovery checks a row
	 * record by whole-chunk hashes, which a later stripe write in the
	 * row would change.
	 */
	struct xarray		live_rrow;
	unsigned long		live_prune;
	wait_queue_head_t	wait;
	struct work_struct	flush_work;
	struct work_struct	rec_work;	/* issues waiting row records */
	struct work_struct	run_work;	/* a flush barrier: sends every open unit */
	struct work_struct	bretry_work;	/* places st->b_retry's records */
	struct workqueue_struct	*bwq;		/* late full records off the md
						 * workers (unbound) */
	struct list_head	b_retry;	/* late full records with no room
						 * yet (slock); each holds its
						 * stripe */
	struct delayed_work	full_dw;	/* sends units held for stash_full_lazy_us */
	ktime_t			last_flush;
	wait_queue_head_t	flush_wait;	/* cuts the flush throttle short */
	bool			atomic4k;	/* every member writes 4 KiB whole (physical block size) */
	struct delayed_work	lazy;
	struct workqueue_struct	*wq;
	bool			floor_push;	/* a slot's disk changed: write the floor to every ring */
	bool			pending;	/* recovery + reset not done yet */
	bool			stopping;	/* raidkm_stash_free: no more work queued */
	atomic_t		inflight;	/* ring writes not yet through endio */
	bool			meta;		/* RAIDKM_LAYOUT_STASH_META */
	bool			rec;		/* write records (STASH_REC) */
	bool			start_dirty;	/* dirty when assembled: a
						 * read-only start's recovery runs
						 * later, after md may have called a
						 * no-op resync done */
	struct mutex		start_mutex;

	atomic64_t		stripes;	/* stripe writes stashed */
	atomic64_t		forced;		/* full writes stashed (live row) */
	atomic64_t		ios;
	atomic64_t		no_space_waits;
	atomic64_t		flushes;
	atomic64_t		preflushes;	/* stashed writes that waited for one (uf) */
	atomic64_t		copies_m;	/* records sent to m rings, not m + 1 */
	atomic64_t		nodata1;	/* 1-block records without data (stash_rmw1_nodata) */
	atomic64_t		rec_found;
	atomic64_t		rec_applied_new;
	atomic64_t		rec_applied_old;
	atomic64_t		rec_applied_mixed;	/* v 3: parities at both versions */
	atomic64_t		rec_unsolved;
	atomic64_t		rec_ignored;
	atomic64_t		rec_only;	/* stripe records without data */
	atomic64_t		intents;	/* two-phase: intent records */
	atomic64_t		late_b;		/* full records placed after the writes */
	atomic64_t		old_pre;	/* old hashes taken at read completion, used */
	atomic64_t		old_pre_bad;	/* TEST verify: such a hash was stale */
	atomic64_t		old_skip;	/* RMW blocks not hashed: the write goes with no record */
	atomic_t		n_acked_early;	/* acked early, not yet released */
	atomic64_t		rrow_waits;	/* stripe writes that waited for a row record's floor */
	atomic64_t		rescued;	/* idle stripes with bios given one more pass
						 * (do_release_stripe; 0 expected) */
	atomic64_t		b_retries;	/* ... that found no room then */
	atomic64_t		rec_intent_torn;	/* recovery: an intent alone */
	atomic64_t		row_recs;	/* row records */
	atomic64_t		rec_torn;	/* recovery: torn stripes settled */
	atomic64_t		rec_rows_whole;	/* recovery: row records, row whole */
	atomic64_t		rec_rows_torn;	/* recovery: row records, settled */

	/*
	 * Stash devices (prototype, stash_test_ext): every record and its
	 * stash data go to each of these instead of the members' rings.
	 * Their rings are st->ring[ext0 + e]; write side only, recovery
	 * does not read them yet.
	 */
	int			next;
	int			ext0;
	struct file		*ext_file[RK_STASH_MAXEXT];
	bool			ext_failed[RK_STASH_MAXEXT];

	/* the metadata-row map (stash-meta) */
	bool			map_on;
	u32			map_rpb;	/* rows per bit */
	u32			map_nblk;	/* blocks in use per copy */
	u64			map_nbits;
	sector_t		map_region;	/* data_offset relative */
	unsigned long		*map;		/* map_nblk * RK_SMAP_BITS bits */
	u64			*map_seq;	/* per block */
	unsigned long		*map_dirty;	/* blocks to write */
	struct mutex		map_mutex;	/* bits set + blocks written */
	spinlock_t		map_lock;
	struct bio_list		map_bios;	/* waiting for their bits */
	struct bio_list		map_go;		/* their bits are on disk */
	struct work_struct	map_work;
	struct work_struct	map_go_work;	/* resubmits them */
	struct workqueue_struct	*map_go_wq;	/* (not map_wq: it waits out a suspend) */
	struct workqueue_struct	*map_wq;
	void			*map_buf;	/* one block, for writes */
	struct md_rdev		**map_rdevs;	/* rk_smap_rdevs() scratch */
	atomic64_t		map_bits;
	atomic64_t		map_writes;	/* map block writes (all members) */
	atomic64_t		map_stashed;	/* stashed for a marked row only */
};

/* what recovery hands raid_km.c for one stripe */
struct rk_stash_fix {
	sector_t		sector;
	int			pd_idx;
	int			nent;
	struct rk_stash_ent	e[RK_STASH_MAXDISKS];
	/* the new data of a written column, by gidx; NULL: not available */
	void			*stash[RK_STASH_MAXDISKS];
	/*
	 * Columns the record does not name, by gidx (rk_stash_expect):
	 * xmode 0 = untouched since every live record (disk is right),
	 * 1 = an older live record wrote it: disk must hash to xh, else
	 * xstash (that record's stash data) if there, else unknown,
	 * 2 = unknown (a live row write's chunk is not on disk).
	 */
	u8			xmode[RK_STASH_MAXDISKS];
	u64			xh[RK_STASH_MAXDISKS];
	void			*xstash[RK_STASH_MAXDISKS];
	/* a written column without an old hash (RCW): its old version from
	 * the live record before */
	bool			xold_on[RK_STASH_MAXDISKS];
	u64			xold[RK_STASH_MAXDISKS];
	/* an intent alone (no entries): the present parities are taken as
	 * they are on disk, so a spare one checks the stripe */
	bool			intent;
};

sector_t raidkm_stash_reserve_sectors(int layout);
int raidkm_stash_init(struct r5conf *conf);
void raidkm_stash_free(struct r5conf *conf);
int raidkm_stash_start(struct r5conf *conf);
int raidkm_stash_prelist(struct r5conf *conf);
bool raidkm_stash_rec_start_ok(struct r5conf *conf);
int raidkm_stash_start_wait(struct r5conf *conf);
int raidkm_stash_write_stripe(struct r5conf *conf, struct stripe_head *sh);
void raidkm_stash_batch_tail(struct r5conf *conf, struct stripe_head **batch,
			     int n);
void raidkm_stash_run(struct r5conf *conf);
void raidkm_stash_stripe_check_done(struct stripe_head *sh);
bool raidkm_stash_ack_wait(struct stripe_head *sh);
bool raidkm_stash_issue_md(void);
bool raidkm_stash_old_at_read(void);
bool raidkm_stash_test_pre_verify(void);
bool raidkm_stash_park_busy(struct stripe_head *sh);
bool raidkm_stash_park_idle_done(struct stripe_head *sh);
struct list_head *raidkm_stash_park_list(struct r5conf *conf);
/* raid_km.c: a unit of a no-reference record is on disk */
bool raidkm_stash_kick_dec(struct stripe_head *sh, atomic_t *ctr,
			   bool stashed);
int raidkm_stash_flush_barrier(struct r5conf *conf, struct bio *bi);
void raidkm_stash_quiesce(struct r5conf *conf, int quiesce);
bool raidkm_stash_parked(struct r5conf *conf);
void raidkm_stash_quiesce_kick(struct r5conf *conf);
bool raidkm_stash_row_live(struct r5conf *conf, u64 row);
bool raidkm_stash_stripe_live(struct r5conf *conf, sector_t sector);
bool raidkm_stash_sh_live(struct r5conf *conf, struct stripe_head *sh);
const char *raidkm_stash_big_blocker(struct r5conf *conf, unsigned long size,
				     bool *transient);
bool raidkm_stash_wants_old(struct r5conf *conf, struct stripe_head *sh,
			    bool bios);
bool raidkm_stash_hold_data(struct stripe_head *sh);
bool raidkm_stash_rec_on(struct r5conf *conf);
struct rk_stash_sst *raidkm_stash_row_record(struct r5conf *conf,
					     sector_t msect, int k, int m,
					     const int *member, const u64 *hash);
void raidkm_stash_row_record_done(struct r5conf *conf,
				  struct rk_stash_sst *sst);
ssize_t raidkm_stash_show(struct r5conf *conf, char *page);
int raidkm_stash_map_defer(struct r5conf *conf, struct bio *bi);
void raidkm_stash_map_copy(struct r5conf *conf, u64 from, u64 to, bool meta);
int raidkm_stash_map_seed(struct r5conf *conf, const char *page, size_t len);
void raidkm_stash_note_member_added(struct r5conf *conf, int slot);
void raidkm_stash_slot_changed(struct r5conf *conf, int slot);
void raidkm_stash_unrec_done(struct r5conf *conf, sector_t sector, bool row);
void raidkm_stash_sh_unrec_done(struct r5conf *conf, struct stripe_head *sh);

/* raid_km.c: crc32c through the arch driver when there is one (headers) */
u32 raidkm_crc32c_buf(const void *buf, unsigned int len);

/* a block's version (rk_stash_ent): xxh64, never a CRC */
#include <linux/xxhash.h>
#define RK_STASH_HSEED	0x9e3779b97f4a7c15ULL
extern bool raidkm_stash_test_nohash;	/* TEST ONLY: measures the hash cost */
static inline u64 raidkm_stash_hash(const void *buf, size_t len)
{
	if (unlikely(READ_ONCE(raidkm_stash_test_nohash)))
		return 0;
	return xxh64(buf, len, RK_STASH_HSEED);
}

/* raid_km.c: solve and write one stripe from its record; 1 = new version,
 * 2 = old version, 3 = mixed (an old parity moved to the new version by
 * the write's delta), 0 = not solvable, -errno */
bool raidkm_stash_mixed_ok(void);
int raidkm_stash_apply(struct r5conf *conf, struct rk_stash_fix *fx);
/* raid_km.c: write records, a torn stripe or row made consistent again:
 * 0, 1 = fewer than k columns readable, -errno */
int raidkm_stash_settle(struct r5conf *conf, sector_t s, unsigned int sectors,
			const int *member);

#endif
