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
	__le32	pad;
	struct rk_stash_ent e[];
};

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
	atomic_t		unreleased;	/* records not yet released */
	bool			submitted, done, released;
	bool			failed;		/* the write failed: its floor is not on disk */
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
	struct list_head	order;		/* st->unreleased, by rseq */
	struct list_head	flush;		/* st->to_flush */
	struct rk_stash_io	*io[];
};

struct rk_stash_ring {
	u64			head;		/* next free position */
	struct list_head	ios;		/* not yet released, by pos */
	struct rk_stash_io	*cur;		/* open, not yet submitted */
	bool			wc;		/* volatile write cache */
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
	spinlock_t		slock;		/* completion side */
	u64			next_rseq;
	u64			floor_disk;	/* floor on disk on m members:
						 * what recovery is sure to see */
	u64			mfloor[RK_STASH_MAXDISKS]; /* per member, on disk */
	struct list_head	unreleased;	/* sst by rseq */
	struct list_head	to_flush;	/* finished, data not yet flushed */
	int			nflush;
	bool			flushing;
	struct list_head	no_space;	/* stripes waiting for ring room */
	struct rk_stash_ring	ring[RK_STASH_MAXDISKS];
	/* member row -> highest rseq of a record that may be live on disk */
	struct xarray		live;
	/* stripe (member sector >> 3) -> the same, per 4 KiB stripe */
	struct xarray		live_sh;
	unsigned long		live_prune;
	wait_queue_head_t	wait;
	struct work_struct	flush_work;
	ktime_t			last_flush;
	struct delayed_work	lazy;
	struct workqueue_struct	*wq;
	bool			pending;	/* recovery + reset not done yet */
	bool			stopping;	/* raidkm_stash_free: no more work queued */
	atomic_t		inflight;	/* ring writes not yet through endio */
	bool			meta;		/* RAIDKM_LAYOUT_STASH_META */
	struct mutex		start_mutex;

	atomic64_t		stripes;	/* stripe writes stashed */
	atomic64_t		forced;		/* full writes stashed (live row) */
	atomic64_t		ios;
	atomic64_t		no_space_waits;
	atomic64_t		flushes;
	atomic64_t		rec_found;
	atomic64_t		rec_applied_new;
	atomic64_t		rec_applied_old;
	atomic64_t		rec_unsolved;
	atomic64_t		rec_ignored;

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
	struct work_struct	map_work;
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
};

sector_t raidkm_stash_reserve_sectors(int layout);
int raidkm_stash_init(struct r5conf *conf);
void raidkm_stash_free(struct r5conf *conf);
int raidkm_stash_start(struct r5conf *conf);
int raidkm_stash_start_wait(struct r5conf *conf);
int raidkm_stash_write_stripe(struct r5conf *conf, struct stripe_head *sh);
void raidkm_stash_run(struct r5conf *conf);
void raidkm_stash_stripe_check_done(struct stripe_head *sh);
void raidkm_stash_quiesce(struct r5conf *conf, int quiesce);
bool raidkm_stash_row_live(struct r5conf *conf, u64 row);
bool raidkm_stash_stripe_live(struct r5conf *conf, sector_t sector);
bool raidkm_stash_hold_data(struct stripe_head *sh);
ssize_t raidkm_stash_show(struct r5conf *conf, char *page);
int raidkm_stash_map_defer(struct r5conf *conf, struct bio *bi);
int raidkm_stash_map_seed(struct r5conf *conf, const char *page, size_t len);
void raidkm_stash_note_member_added(struct r5conf *conf);

/* raid_km.c: crc32c through the arch driver when there is one (headers) */
u32 raidkm_crc32c_buf(const void *buf, unsigned int len);

/* a block's version (rk_stash_ent): xxh64, never a CRC */
#include <linux/xxhash.h>
#define RK_STASH_HSEED	0x9e3779b97f4a7c15ULL
static inline u64 raidkm_stash_hash(const void *buf, size_t len)
{
	return xxh64(buf, len, RK_STASH_HSEED);
}

/* raid_km.c: solve and write one stripe from its record; 1 = new version,
 * 2 = old version, 0 = not solvable, -errno */
int raidkm_stash_apply(struct r5conf *conf, struct rk_stash_fix *fx);

#endif
