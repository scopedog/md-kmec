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
#define RK_LOST_NEW	XA_MARK_0	/* listed since this start (raidkm_lost_unlist_new) */
#define RK_LOST_FINAL		2
/* ... from here on: not listed any more, a write put the block right, but the
 * list on disk still names it.  RK_LOST_GONE * the save begun last then */
#define RK_LOST_GONE		4
/* cur_events: the slot's member was behind (being recovered), not current */
#define RK_LOST_BEHIND		(~0ULL)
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
	bool			save_failed;	/* the last save, or it could not begin */
	struct mutex		save_mutex;
	struct delayed_work	lazy;
	/* entries of the map that are off the list, but not on disk
	 * (RK_LOST_GONE); saves begun so far, under the map's lock */
	atomic_long_t		ngone;
	unsigned long		save_seq;
	/* entries of the map, both kinds, at most RK_LOST_MAX: any save has
	 * room for all of them */
	atomic_long_t		used;
	/* stripes with complete writes to such blocks: they return once the
	 * list without them is on disk (raidkm_lost_ack_wait) */
	spinlock_t		ack_lock;
	struct list_head	ack_list;
	struct work_struct	ack_work;
	struct workqueue_struct	*awq;
	/* raid5_error() at work: a member is Faulty, and the superblock write
	 * that says so may not have been asked for yet */
	atomic_t		failing;
	/* a save's own (save_mutex): it must get through without memory */
	u8			*ents;
	struct rk_lost_mio	*mio;		/* [nmio]: one per member slot */
	int			nmio;
	struct bio_vec		*bvec;		/* shared by the bios of @mio */
	struct workqueue_struct	*wq;		/* row checks */
	struct workqueue_struct	*dwq;		/* bios waiting for a check */
	/* per row: the 4 KiB stripes a small bio already checked and the ones
	 * found whole (struct rk_lost_spans), freed once the whole row is
	 * checked, unless some of it was found whole and some not */
	struct xarray		spans;
	struct page		*bounce;
	/* rows checked against every parity since the array started --
	 * with the members present at the check: a member failing makes
	 * them unchecked again (vepoch; raidkm_lost_note_failure) */
	unsigned long		*verified;
	/* rows found whole, every column read agreeing and enough of them
	 * (raidkm_lost_verify_span): only a crash tears a stripe, so a
	 * member failing later changes nothing there.  Rows whole in part
	 * have it per stripe (spans). */
	unsigned long		*whole;
	unsigned int		span_longs;	/* per map in rk_lost_spans */
	atomic_t		vepoch;		/* member failures */
	/* every row consistent (raidkm_lost_verified_all: the intent log
	 * or the write records listed or settled every stripe the crash may
	 * have torn): a member failing or a resync given up changes nothing.
	 * Stripes are torn on disk only by a host crash -- on the running
	 * array a member failing mid-write goes through md's degraded write
	 * with the stripe in memory -- and the next start reads the log
	 * again, so this holds for the life of the conf. */
	bool			consistent;
	/* raidkm_il_list listed, at vepoch log_epoch, the blocks of these
	 * members (log_miss) in every stripe the crash may have torn: the
	 * row check need not tell them, so it may go on with fewer columns
	 * to compare than blocks to rebuild (raidkm_lost_verify_span) */
	bool			log_listed;
	int			log_epoch;
	DECLARE_BITMAP(log_miss, RK_LOST_MAXDISKS);
	/* members whose blocks a read-only start's pass of the log listed:
	 * the first write's pass must not list them again, the stash has
	 * put some right in between */
	DECLARE_BITMAP(il_ro_miss, RK_LOST_MAXDISKS);
	int			vclean;		/* vepoch the marks were cleared at */
	struct rw_semaphore	vsem;		/* marks set (read) vs cleared */
	struct work_struct	vclear;
	u64			nrows;
	u64			rows_unwritten;	/* at the start, by the row map: not checked */
	struct mutex		vlock[RK_LOST_VLOCKS];
	unsigned char		*gen_matrix;	/* (k + m) x k generator */
	/* members back with their own data (re-added), whose restorable
	 * blocks are restored from them */
	DECLARE_BITMAP(returning, RK_LOST_MAXDISKS);
	DECLARE_BITMAP(returning_scratch, RK_LOST_MAXDISKS); /* save's own */
	/* of those, the ones that dropped out with this start's crash
	 * (fresh when they came back): no write since in a row not yet
	 * checked, so a block listed for them there is restorable.  The bitmap
	 * is in memory only: blocks listed after a restart are FINAL (fresh is
	 * no longer set); blocks listed restorable before it stay restorable
	 * (saved without RK_LOST_F_FINAL). */
	DECLARE_BITMAP(fresh_back, RK_LOST_MAXDISKS);
	/* dropped out with this start's crash, as fresh, but not cleared when
	 * the member is added (fresh is, at its first add): during a full-list
	 * give-up it may come back again after leaving again mid-recovery
	 * (raidkm_lost_member_may_return).  Admission only: what is restored
	 * still follows fresh / fresh_back.  In memory only. */
	DECLARE_BITMAP(crash_member, RK_LOST_MAXDISKS);
	/* a resync was given up because the list was full: a new disk is
	 * refused, and that resync is not re-armed with a member missing,
	 * until a whole resync drops dirty_cp (not when the list merely has
	 * a little room again: the next torn row fills it).  Saved with the
	 * kept point (RK_LOST_HF_ROOM_GAVEUP), so a restart keeps refusing. */
	bool			room_gaveup;
	/* room_gaveup came from disk: fresh is empty after a restart, so the
	 * member that dropped out with the crash cannot be told from one of
	 * an earlier crash -- any current member may come back (its blocks
	 * listed from now on are FINAL: never wrong data, at worst its
	 * recovery fills the list and stops) */
	bool			gaveup_loaded;
	/* per member: the array's event count at the dirty start where it
	 * was missing but still active in the survivors' superblocks -- it
	 * dropped out with the crash, so its copy of a restorable block is
	 * current (0 = not so: nothing is restored from it).  Saved. */
	u64			cur_events[RK_LOST_MAXDISKS];
	bool			final_pending;	/* FINAL marks not yet on disk */
	/* members that dropped out with the crash this start is after */
	DECLARE_BITMAP(fresh, RK_LOST_MAXDISKS);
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

/* per 4 KiB stripe of a row: checked, then (as many longs again) found whole */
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
/* @v, a value of lo->map: is its block listed? */
static inline bool rk_lost_listed(void *v)
{
	return v && xa_to_value(v) < RK_LOST_GONE;
}

/* the list on disk names blocks that a write has put right */
static inline bool raidkm_lost_unsaved_any(struct raidkm_lost *lo)
{
	return atomic_long_read(&lo->ngone);
}

/* writes have to look at the list */
static inline bool raidkm_lost_busy(struct raidkm_lost *lo)
{
	if (atomic_long_read(&lo->count))
		return true;
	smp_rmb();		/* rk_lost_put_gone: first there, then gone here */
	return raidkm_lost_unsaved_any(lo);
}

bool raidkm_lost_has(struct r5conf *conf, sector_t msect, int member);
enum rk_lost_when {
	RK_LOST_AT_START,	/* listed by the start itself, before any I/O */
	RK_LOST_FIRST,		/* by the first check of the stripe */
	RK_LOST_LATER,		/* a write may have got to it */
	RK_LOST_CARRIED,	/* a snapshot COW's copy of a listed block */
};
int raidkm_lost_add(struct r5conf *conf, sector_t msect, int member,
		    enum rk_lost_when when);
void raidkm_lost_slot_insync(struct r5conf *conf, int slot);
int raidkm_lost_slot_added(struct r5conf *conf, int slot, bool back);
void raidkm_lost_clear(struct r5conf *conf, sector_t msect,
		       unsigned int sectors, int member);
bool raidkm_lost_unsaved(struct r5conf *conf, sector_t msect,
			 unsigned int sectors, int member);
struct stripe_head;
int raidkm_sh_member(struct r5conf *conf, struct stripe_head *sh, int i);
bool raidkm_lost_ack_wait(struct r5conf *conf, struct stripe_head *head_sh,
			  bool nosave);
void raidkm_lost_failing(struct r5conf *conf, bool begin);
void raidkm_lost_unlist_new(struct r5conf *conf, sector_t msect,
			    unsigned int sectors, int member);
bool raidkm_lost_row_has(struct r5conf *conf, u64 row);
unsigned int raidkm_lost_blocks(struct r5conf *conf, sector_t s,
				unsigned int nblk, unsigned long *map);
int raidkm_lost_add_wait(struct r5conf *conf, sector_t msect, int member,
			 enum rk_lost_when when);
int raidkm_lost_carry(struct r5conf *conf, sector_t s, unsigned int nblk,
		      const unsigned long *map);
bool raidkm_lost_row_freed(struct r5conf *conf, u64 row);
void raidkm_lost_snap_gone(struct r5conf *conf, bool unsettled);
bool raidkm_lost_restoring(struct r5conf *conf);
bool raidkm_lost_row_restorable(struct r5conf *conf, u64 row);
int raidkm_lost_get(struct r5conf *conf, sector_t msect, int member);
bool raidkm_lost_make_final(struct r5conf *conf, sector_t msect, int member);
void raidkm_lost_note_returning(struct r5conf *conf, int member, bool back);
bool raidkm_lost_member_may_return(struct r5conf *conf, struct md_rdev *rdev,
				   int slot);
bool raidkm_lost_member_current(struct r5conf *conf, struct md_rdev *rdev,
				int slot);
void raidkm_lost_note_missing(struct r5conf *conf, int slot);
int raidkm_lost_save(struct r5conf *conf);
int raidkm_lost_save_gone(struct r5conf *conf, long wait);
/* how long, where somebody may wait for us with the array's mutex held */
#define RK_LOST_SB_WAIT	(10 * HZ)
void raidkm_lost_verified_all(struct r5conf *conf);
void raidkm_lost_note_member_added(struct r5conf *conf);
ssize_t raidkm_lost_show(struct r5conf *conf, char *page);
int raidkm_lost_sync_skip(struct r5conf *conf, sector_t sector_nr, bool full);
void raidkm_lost_note_failure(struct r5conf *conf);
void raidkm_lost_log_listed(struct r5conf *conf, int epoch,
			    const unsigned long *miss);
bool raidkm_lost_log_has(struct r5conf *conf, int member);
bool raidkm_lost_too_few(struct r5conf *conf);
bool raidkm_lost_full(struct r5conf *conf);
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
