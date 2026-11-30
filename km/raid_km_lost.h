/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * raidkm lost list (RAIDKM_LAYOUT_LOST): the 4 KiB blocks of the array that
 * cannot be read correctly, so that a dirty + degraded start serves read
 * errors instead of wrong data.
 *
 * A dirty array may hold half-written stripes.  With a member missing, the
 * missing member's block of such a stripe is rebuilt from parity that may
 * not match the data, and comes back wrong.  With the lost list, a row is
 * checked against every surviving parity before its first use after such a
 * start (raidkm_lost_verify_row() in raid_km.c): the missing data is rebuilt
 * from k survivors and every other surviving parity is re-encoded and
 * compared.  A block where they disagree goes on the list; a read of a
 * listed block fails, a write that covers it whole takes it off.
 *
 * Entry key: the member sector of the 4 KiB block (data_offset relative)
 * and the member (raid disk) that holds it -- the member whose block is
 * lost, usually the missing one.  Value: RK_LOST_RESTORABLE while the
 * member's own copy of the block is still the right data (nothing wrote the
 * block since), RK_LOST_FINAL once a write touched it.  When the member comes
 * back with its data (an md re-add), a restorable block's parity is rewritten
 * from that copy and the entry goes (raidkm_lost_restore_row in raid_km.c).
 *
 * On disk: RK_LOST_SECTORS at the start of the tail reserve (before the CRC
 * region, the row map and the snapshot metadata), on every member: two
 * copies of RK_LOST_COPY_PAGES pages, a header page then the entries.  A
 * save writes the copy the previous save did not, entries first, header
 * last; the copy with the highest generation whose header and entries
 * check wins at load.  Design: notes/md-kmec/dirty-degraded-design-2026-11-19
 * and the Claude Doc "Surviving Dirty + Degraded Starts in raidkm".
 */
#ifndef _RAID_KM_LOST_H
#define _RAID_KM_LOST_H

#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/xarray.h>
#include <linux/workqueue.h>

struct r5conf;

#define RK_LOST_PAGE		4096
#define RK_LOST_COPY_PAGES	128
#define RK_LOST_SECTORS		(2 * RK_LOST_COPY_PAGES * (RK_LOST_PAGE >> 9))
#define RK_LOST_ENTRY		16
#define RK_LOST_PER_PAGE	(RK_LOST_PAGE / RK_LOST_ENTRY)
#define RK_LOST_MAX		((RK_LOST_COPY_PAGES - 1) * RK_LOST_PER_PAGE)
#define RK_LOST_MAGIC		0x534c4b52U	/* "RKLS" */
#define RK_LOST_VLOCKS		1024	/* row locks, hashed: power of 2 */
#define RK_LOST_RESTORABLE	1
#define RK_LOST_FINAL		2
#define RK_LOST_F_FINAL		1	/* on-disk entry flag */
#define RK_LOST_MAXDISKS	256

struct raidkm_lost {
	struct r5conf		*conf;
	struct xarray		map;		/* key -> xa_mk_value(1) */
	atomic_long_t		count;
	sector_t		region;		/* data_offset relative */
	u32			id;		/* from the array UUID */
	u64			gen;		/* of the last copy written/loaded */
	bool			dirty;		/* removals not yet saved */
	bool			ro_pending;	/* entries kept in memory (read-only) */
	struct mutex		save_mutex;
	struct delayed_work	lazy;
	struct workqueue_struct	*wq;		/* row checks */
	struct workqueue_struct	*dwq;		/* bios waiting for a check */
	/* per unchecked row: the 4 KiB stripes a small bio already checked
	 * (struct rk_lost_spans), freed once the whole row is checked */
	struct xarray		spans;
	struct page		*bounce;
	/* rows checked against every parity since the array started --
	 * with the members present at the check: a member failing makes
	 * them unchecked again (vepoch; raidkm_lost_note_failure) */
	unsigned long		*verified;
	atomic_t		vepoch;		/* member failures */
	/* every row consistent (raidkm_lost_verified_all: the intent log
	 * or the write records listed or settled every stripe the crash may
	 * have torn): a member failing or a resync given up changes nothing.
	 * Stripes are torn on disk only by a host crash -- on the running
	 * array a member failing mid-write goes through md's degraded write
	 * with the stripe in memory -- and the next start reads the log
	 * again, so this holds for the life of the conf. */
	bool			consistent;
	int			vclean;		/* vepoch the marks were cleared at */
	struct rw_semaphore	vsem;		/* marks set (read) vs cleared */
	struct work_struct	vclear;
	u64			nrows;
	struct mutex		vlock[RK_LOST_VLOCKS];
	unsigned char		*gen_matrix;	/* (k + m) x k generator */
	/* members back with their own data (re-added), whose restorable
	 * blocks are restored from them */
	DECLARE_BITMAP(returning, RK_LOST_MAXDISKS);
	DECLARE_BITMAP(returning_scratch, RK_LOST_MAXDISKS); /* save's own */
	/* per member: the array's event count at the dirty start where it
	 * was missing but still active in the survivors' superblocks -- it
	 * dropped out with the crash, so its copy of a restorable block is
	 * current (0 = not so: nothing is restored from it).  Saved. */
	u64			cur_events[RK_LOST_MAXDISKS];
	bool			final_pending;	/* FINAL marks not yet on disk */
	/* rows past this member sector are still unchecked although md
	 * holds the resync done: it gave the resync up with m members
	 * missing (raid5_sync_request).  MaxSector = none.  Saved; a start
	 * takes it back as its resync point. */
	sector_t		dirty_cp;
	u32			il_nonce, il_mask;	/* raidkm_lost_il_set */
	sector_t		pass_start;	/* first sector of this sync pass */

	atomic64_t		rows_verified;
	atomic64_t		rows_unverifiable;
	atomic64_t		torn_blocks;
	atomic64_t		eio_reads;
	atomic64_t		cleared;
	atomic64_t		saves;
	atomic64_t		save_errors;
	atomic64_t		restored;
	atomic64_t		restore_skipped;
	atomic64_t		parked;		/* stripes held for a row check */
};

struct rk_lost_spans {
	struct rcu_head		rcu;
	unsigned long		bits[];
};

static inline unsigned long rk_lost_key(sector_t msect, int member)
{
	return ((unsigned long)(msect >> 3) << 8) | (member & 0xff);
}

sector_t raidkm_lost_reserve_sectors(int layout);
int raidkm_lost_init(struct r5conf *conf);
void raidkm_lost_free(struct r5conf *conf);
bool raidkm_lost_has(struct r5conf *conf, sector_t msect, int member);
int raidkm_lost_add(struct r5conf *conf, sector_t msect, int member);
void raidkm_lost_clear(struct r5conf *conf, sector_t msect,
		       unsigned int sectors, int member);
bool raidkm_lost_row_has(struct r5conf *conf, u64 row);
bool raidkm_lost_restoring(struct r5conf *conf);
bool raidkm_lost_row_restorable(struct r5conf *conf, u64 row);
int raidkm_lost_get(struct r5conf *conf, sector_t msect, int member);
bool raidkm_lost_make_final(struct r5conf *conf, sector_t msect, int member);
void raidkm_lost_note_returning(struct r5conf *conf, int member, bool back);
bool raidkm_lost_member_current(struct r5conf *conf, struct md_rdev *rdev,
				int slot);
void raidkm_lost_note_missing(struct r5conf *conf, int slot);
int raidkm_lost_save(struct r5conf *conf);
void raidkm_lost_verified_all(struct r5conf *conf);
void raidkm_lost_note_member_added(struct r5conf *conf);
ssize_t raidkm_lost_show(struct r5conf *conf, char *page);
int raidkm_lost_sync_skip(struct r5conf *conf, sector_t sector_nr);
void raidkm_lost_note_failure(struct r5conf *conf);
void raidkm_lost_il_get(struct r5conf *conf, u32 *nonce, u32 *mask);
int raidkm_lost_il_set(struct r5conf *conf, u32 nonce, u32 mask, bool lazy);

/* the row and stripe check marks are from before a member failed */
/* Call before reading a mark: the epoch first, then the clear's release
 * -- equal means the clear for every failure seen so far is visible. */
static inline bool raidkm_lost_marks_stale(struct raidkm_lost *lo)
{
	int e = atomic_read(&lo->vepoch);

	return smp_load_acquire(&lo->vclean) != e;
}
void raidkm_lost_sync_end(struct r5conf *conf, bool whole);
ssize_t raidkm_lost_list_show(struct r5conf *conf, char *page);

#endif
